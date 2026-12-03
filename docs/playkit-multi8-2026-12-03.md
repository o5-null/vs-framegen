# playkit 原生滤镜扩展到 8× 与桥接拷贝实测（2026-12-03）

## 1. 范围

用户请求（本会话）：

1. 把原生滤镜（`playkit` + `vvfg.dll`）的插帧倍率从 6× 扩展到 8×。
2. 解释桥接为什么有拷贝开销，和“零拷贝”说法是否矛盾。

## 2. 倍率扩展

8× 需要同时放宽四个上限：

| 位置 | 原值 | 新值 |
| --- | --- | --- |
| `mpv-src/video/filter/pk_device.h:23` `PK_MAX_OUT` | 5（multi≤6） | 7（multi≤8） |
| `mpv-src/video/filter/vf_playkit.c:519-520` multi 夹取 | 6 | 8 |
| `vs-dlssg/src/vfg_bridge.cpp:34` `kMaxMulti` | 6 | 8 |
| `vs-dlssg/src/vfg_bridge_gpu.cpp:68-69` `kOutMax` | 5 | 7 |

引擎侧本来就支持 count≤7（`vfg_session.cpp:758-806`，`FrameMultiplier=count+1`，`dst[8]`），无需改引擎。

## 3. 为什么“零拷贝”仍有拷贝

“零拷贝”指**不经过 CPU/系统内存**：mpv 的 NV12/P010 纹理以共享句柄交给滤镜，滤镜再以共享纹理交给桥，全程在 VRAM 内。

但 VFG 引擎只接受**线性 CUDA RGBA**，mpv 解码输出是 **NV12/P010**，格式和布局都不同，所以每对帧必须做：

- 2 次 VideoProcessor blit：NV12/P010 → RGB（输入）；
- 2 次 `cuMemcpy2D`：CUarray → 线性缓冲（`cuGraphicsMapResources` + `cuMemcpy2DAsync` + `streamSynchronize`）；
- count 次 `cuMemcpy2D`：线性缓冲 → CUarray（输出）；
- count 次 blit：RGB → NV12/P010。

这些纹理是 `D3D11_USAGE_DEFAULT`，不能开 shared（CUDA 拒绝注册 shared resource），因此只能注册后逐张映射拷贝。严格意义上的零拷贝需要引擎直接吃 D3D11 纹理/CUDA array，当前 NVOF/VFG 绑定只接受线性指针，做不到。

## 4. 分段计时

`vfg_bridge_gpu.cpp` 的 execute 增加了 `blit_in / copy_in / gen / copy_out / blit_out` 计时，debug 日志：

```text
[vvfg] bridge pair=2 multi=8 count=7 63.67 ms (blit_in=16.2 copy_in=1.4 gen=41.3 copy_out=3.0 blit_out=1.4)
```

## 5. 实测（RTX 3080 10GB，`PLAKIT_DEBUG=0x40` + `VFG_TIMING=1`）

| 素材 | multi | 每对总耗时 | 其中引擎 | 拷贝合计 |
| --- | --- | --- | --- | --- |
| 720p HEVC | 8 | 32–54 ms | 26–32 ms | ~2–4 ms |
| 1080x816 HEVC | 8 | 36–57 ms | 33–34 ms | ~2–4 ms |
| 4K VP9 3840x1632 | 8 | 42–64 ms | 35–44 ms | ~4–6 ms |
| 4K VP9 3840x1632 | 6 | 30–54 ms | 22–32 ms | ~4–6 ms |

首对的 `blit_in≈16 ms` 是一次性 VideoProcessor 状态建立，后续 <1 ms；拷贝不是瓶颈，引擎 `generateDevice` 才是。

之前观察到的 4K 每对 300–455 ms 是 GPU 争用（失败后残留的 `mpv.exe` 等）导致的引擎时间膨胀，不是拷贝开销；清掉残留进程后复测即回到 30–44 ms。

## 6. 结论与遗留

- 8× 在 720p/1080p 可实时；4K 8× 每对 42–64 ms，30 fps 源（33 ms 预算）仍不够，6× 在 4K 约 30–54 ms，处于临界。
- 4K 8× 显存可用：加载后仍余 7491 MiB（10 GB 卡）。
- 已改：`pk_ring.c` 的等待改用 `PK_WAIT_MS`（`pk_device.h`，默认 10 s）；超时与设备丢失在 `pk_pair_failed()` 里分开提示，超时打印 `playkit: bridge timed out after 10000 ms; dropping pair N`（`MP_WARN`，控制台可见）。
  （2026-12-03 更新：超时不再永久旁路，详见 `docs/playkit-async-pipeline-2026-12-03.md`；设备丢失仍是原来的 `device removed`。）

