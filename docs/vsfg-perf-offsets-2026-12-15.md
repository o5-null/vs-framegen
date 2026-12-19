# vsfg 性能分析：引擎耗时与其他开销（2026-12-15）

## 结论

1080p（1920×816）、multi=2、CPU 路径（`Resident=0`）下，vdlssg 与 vvfg 单生成帧
约 10–17 ms。拆开看，**真正的引擎 evaluate 只占一小部分**，其余是 vdlssg 的色彩上传
`up_ms` 2.4–9.3 ms、vvfg 的 `bind`（pair 上传/打包）5–12 ms 以及回读+unpack 8–13 ms。
不同版本（0.4.0/0.4.1/0.4.2）在 1080p 下的差异被本机 GPU 噪声淹没，没有稳定回退证据；
真正值得关注的是 CPU 路径的固定上传/回读开销，以及 GPU 驻留（Resident=2）下的行为。

## 测量条件

- 环境：RTX 3080 10GB；测试时 GPU 有其他桌面负载（`nvidia-smi` 46–69%）。
- 脚本：`vk-interop/test/perf_ab.py`（新增 `--log N` 选项），20–40 源帧，multi=2。
- 素材：`测试数据/media/codec/1080p_h264_yuv420p_8bit_sdr_6s_mtx_h264_1080p.mkv`（1920×816）。
- 版本包：`vs-fg/dist/vs-framegen-0.4.{0,1,2}.zip` 解到 `work/rel-ab/`。

## 引擎耗时 vs 其他开销（0.4.2 / vs-fg\bin 当前构建，1080p，multi=2）

### vdlssg CPU（`--log 1`，每帧日志）

| 分项 | 典型值 | 说明 |
|---|---|---|
| `eval_ms`（引擎 evaluate） | 1.4–2.3 ms（偶发 5 ms） | 约占 15–20% |
| `up_ms`（两帧上传到 GPU） | 2.4–9.3 ms | 最大项 |
| `rb_ms`（回读） | 0.2–0.4 ms | |
| `gpu_ms` | 1.5–3.9 ms | |
| `cp_ms` | 0.1–0.2 ms | |
| `wall_ms`（整帧） | 6.5–21 ms | 分项之和以外的部分来自取帧、检测、属性等 |

整体生成帧 `ms_per_frame` ≈ 9.7 ms（均值）/ 10.1 ms（中位）。

### vvfg CPU（`VFG_TIMING=1`，tween 分解）

| 分项 | 典型值 | 说明 |
|---|---|---|
| `bind`（bindPair：源帧上传/打包） | 5–12 ms | 最大项 |
| `run`（NVVFX evaluate） | 0.46–0.78 ms | 引擎本身很快 |
| download + unpack（由 gen_ms 反推） | 8–13 ms | 回读与解包 |
| `gen_ms` 总计 | 15–26 ms | |

整体生成帧 ≈ 13–18 ms（均值）/ 15–21 ms（中位）。

### 检测开关（scene / duplicate / cadence）影响

0.4.2 下 1080p：vdlssg default 14.19 / off 14.65 ms；vvfg default 11.56 / off 11.43 ms
——**检测已不是主要开销**（与 12-14 文档里 0.4.0 的 Dup 结论不同，环境与版本都已变化）。

## 版本对比（1080p，40 源帧，multi=2，2 轮交替）

生成帧中位 ms：

| 引擎 | 0.4.0 | 0.4.1 | 0.4.2 |
|---|---|---|---|
| vdlssg | 10.7–11.3 | 13.4–13.6 | 13.0–14.3 |
| vvfg | 14.8–20.1 | 14.1–21.9 | 15.3–20.3 |

- `v0.4.1` 相对 `v0.4.0` 仅改文档（`git diff v0.4.0 v0.4.1` 只有 `release-notes-0.4.1.md`），
  但两个 zip 的 DLL 并非同一构建（0.4.0 zip 的 DLL 构建时间早于 tag 提交 `7cd3465`），
  所以 vdlssg 的 0.4.0→0.4.1 差异与源码无关，是构建产物差异或噪声。
- vvfg 三版波动很大（GPU 有外部负载），看不出稳定回退。

## GPU 驻留（Resident=2）实测

- `vdlssg gpu`（vs-fg\bin 当前构建）：`resident frame ... 1.3–2.6 ms (gpu ~same cp 0 wall 5.2–6.5)`，
  生成帧中位 6.96 ms / 均值 6.20 ms。**wall 5–6.5 ms 中引擎 gpu 1.3–2.6 ms**，
  其他开销（import/导出/等待）约占 3–4 ms。
- `vvfg gpu`：当前环境 **0xC0000005（访问冲突）**，日志显示已加载模型
  （`one context, 1920x816, 10-bit RGBA, loaded in 1713 ms`）后在首帧崩溃。
  `vs-fg\bin` 的 vvfg.dll 在 256×128 小图 `resident=2` 同样崩溃；`resident=1` CPU 路径正常。
- 从 zip 解出的 `work/rel-ab/0.4.2/vs-plugins` 跑 `resident=2` 时报
  `cuModuleLoad(dlssg_kernels.cubin) failed` 并随后访问冲突（cubin 路径解析/错误路径问题）。

## 未覆盖 / 待确认

- vvfg `resident=2` 崩溃是当前 DLL 的回归还是本机 R82 环境问题，需在干净 GPU 下复核；
  崩溃点在 vvfg resident 首帧（模型加载之后、返回输出之前）。
- `work/rel-ab/0.4.x` 解包目录的 cubin 加载失败是独立于性能的问题（包内 cubin 相对路径）。
- 4K 未重测；现有 4K 数据见 `docs/vsfg-0.4.0-4k-perf-2026-12-14.md`。

## 复现

```powershell
cd E:\code\dlssg-vfi\vk-interop\test
$py='C:\msys64\clang64\bin\python.exe'
# CPU 路径分项
& $py perf_ab.py vdlssg cpu 20 'E:\code\dlssg-vfi\vs-fg\bin' --log 1
$env:VFG_TIMING='1'; & $py perf_ab.py vvfg cpu 20 'E:\code\dlssg-vfi\vs-fg\bin'
# GPU 驻留
& $py perf_ab.py vdlssg gpu 20 'E:\code\dlssg-vfi\vs-fg\bin' --log 1
```
