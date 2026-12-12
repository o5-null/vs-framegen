# vvfg 播放 5–10 分钟冻结 / 系统宕机：根因与修复（2026-12-12）

## 现象

- 播放约 5–10 分钟后整机画面冻结（用户确认：**画面冻结**，非黑屏重启、非 TDR）。
- 事件日志：Kernel-Power 41，**无 bugcheck、无 minidump、无 nvlddmkm 记录**，无 Display/4101（TDR 恢复）。
- mpv 侧崩溃签名：`vvfg.dll+0xda76`（读 AV）、`ucrtbase+0xee44d`（在 `memcpy` 内读 AV）。
- 12.03 及以后所有版本，原生与 VS 调用都复现 → 插件本身问题。

## 根因

`vs-dlssg/src/vfg_session.cpp` `createLane()`：

```cpp
const int alloc = cuda.memAllocManaged(&shared[i], frameBytes, 1 /* CU_MEM_ATTACH_GLOBAL */);
```

两条源面（`shared[0]/shared[1]`，每对帧都被写入、每帧都被模型读取）被分配为 **Unified / managed
内存**。CUDA 文档要求对该指针的每一次访问都遵循 Unified Memory 模型；而它在 Windows 上只有在
`CU_DEVICE_ATTRIBUTE_CONCURRENT_MANAGED_ACCESS`（属性号 89）为 1 时才会走页迁移、保持驻留。

本机（WDDM，双 3080）该属性不满足时，GPU 写入这对 managed 内存会触发 UVM 对显示驱动内存管理器的
缺页处理，与显示合成交错，最终**整机冻结**：拿不到 CUDA 错误，没有 TDR，也写不出转储，只剩
Kernel-Power 41。这也解释了为什么 5–10 分钟才发作（缺页逐帧累积）。

崩溃点的两个签名同源：managed 页失效/迁移中途，桥接侧 `cuMemcpy2DAsync` 与像素转换内核拿到不合法的
源地址。

## 修复

两条源面**只被 GPU 工作写入**（CPU 路径用 `cuMemcpyHtoDAsync`，桥接路径用 `cuMemcpy2DAsync`），
CPU 从不读取，因此改为普通设备内存 `cuMemAlloc`：

- 默认路径：`cuMemAlloc`（无 UVM，无缺页）。
- 兜底开关：`VFG_MANAGED=1` 保留旧的 managed 分配，用于 A/B 对比；启用前用
  `cuDeviceGetAttribute(&v, 89, device)` 检查并发 managed 访问，不满足直接报错而不是继续跑。
- 释放路径不变：`cuMemFree` 对两种分配都正确。

## 验证

- `vs-dlssg/src/build.bat` 全量重编译通过（rc=0），`bin/vvfg.dll` 已复制到
  `vk-interop/dev/mpv-playkit-resident/vs-plugins/vvfg.dll`。
- 720p 720 GPU-resident 帧生成，连续 20 秒：`EXIT=0`，帧号连续到 1344，per-frame 耗时稳定
  （`gpu-resident 3–16 ms`），无 `Disabling filter`、无 `memcpy` AV。
- 复现用测试脚本：`vk-interop/results/_smoke.py`（按用户要求不再跑长时 GPU 播放，本轮只做短 smoke）。

## 注意

- test harness 里的 `_probe_colorspace.vpy` 带一个 `print(..., flush=True)` 的 ModifyFrame
  probe；在 VS 工作线程里 `print` 到已关闭的管道会抛 `OSError: [Errno 22]`，看起来像 vvfg 失败。
  这是 probe 自身的问题，不属于插件缺陷。
- 同机跑的 mpv 测试会在退出阶段偶发挂住（`smoke-A` 在 video EOF 后停住，日志显示是 libplacebo
  的 slab 分配阶段）；与本次修复无关，但跑长测试时要注意，必要时手动结束 `mpv.exe`。
