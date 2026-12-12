# playkit-pre 2026.12.12（互操作版前的稳定版）

本版是「互操作（GPU 帧直通）分支正式发布之前」的稳定 pre：把 vk-interop 侧 12-11/12-12 的
GPU 驻留链路收敛到**可以连续播放、可以反复切镜/seek 不崩**的状态，并关掉两处会给用户带来
不稳定或误导的功能（DLSS 超分、HDR 直通）。互操作分支（`vf_vapoursynth_gpu` 原生 GPU 帧）
仍不进入本版。

- 版本号：`mpv-playkit` VERSION `2026.12.12-pre` 标签 / `2026.12.12` 目录名
- mpv：v0.41.0-946-g6b89b839a-dirty（interop 分支 + `vf_vapoursynth` 的 VSScript 卸载补丁）
- VapourSynth：R82 官方 cp312-abi3 wheel + 自编 `libvapoursynth.dll`（`[vsnode]` trace）
- Python：3.14.7 embeddable（从 3.15.2 迁回；旧件保留在 `_bak-python315/`）
- 插件：vvfg 0.1（GPU 驻留 + 切镜/节奏）、vdlssg（NGX）、vxessfg、vfsr4、vsgpucopy、vsxexport

## 本次更新

### 1. 修复：VFG（vvfg）插帧播放数分钟后崩溃 / 滤镜被禁用

**现象**：日志里 `[vvfg] DOUBLE FREE detected ptr=… count=2..9`，随后
`cuMemcpy2DAsync → CUDA_ERROR_ILLEGAL_ADDRESS`、`cuStreamSynchronize failed`、
`the GPU device was reset`，最后 `Disabling filter vapoursynth.00 because it has failed`。
用户报告「播 5 分钟崩」的 cdb 栈（`ucrtbase!abort` ← `libvapoursynth!getVapourSynthAPI`
← `vvfg!VapourSynthPluginInit`）是同一族的清理路径：重复释放/访问导致的堆损坏。

**根因**（`vs-dlssg/src/vsgpu_cu.cpp` `Imports`）：

- 12-11 曾把 CUDA 外部内存导入按 `(memoryId, offset, size)` **跨帧缓存**，而 GPU 路径的
  调用方用**不完整的键**（只 memoryId）去归还，条目永远删不掉；
- VS 的池块在最后一个区域归还时会立即 `vkFreeMemory`，`memoryId` 是块级 id，可能被下一次
  分配复用 —— 缓存的 `devPtr` 于是指向另一块内存；
- 下一帧按旧键再 `cuMemFree` 同一 `devPtr` → DOUBLE FREE；核读已失效映射 →
  `ILLEGAL_ADDRESS`；随后错误处理路径再拆一次，堆被写坏，数秒到数分钟后进程 abort。

**修复**：导入改为严格的「借用」模型，不跨帧缓存。

- `Imports` 增加借用计数；`get()` 成功记一笔，`releaseOne()` 最后一个借用者归还时立即
  `cuMemFree(mapped)` + `cuDestroyExternalMemory`；
- `ImportedFrame` 携带 `release[]` 键表，`finishImports()` 先排空这条流再逐键归还；
- `vfg_gpu.cpp` / `vfg_gpu_filter.cpp` / `dlssg_gpu.cpp` / `dlssg_gpu_filter.cpp` 的**每个出口**
  （成功、hold、cut、失败、异常）都归还借用；原来按 `memoryId` 的「用完即拆」全部替换；
- 回调约定：`Imports::get` 自己关闭 NT 句柄，调用方**不得**再 `CloseHandle`（原来二次关闭
  会放掉一个可能已被系统复用的句柄值）。

**验证**（本机）：

| 测试 | 结果 |
|---|---|
| 修前 `MEMC_VFG_NV.vpy`（Resident=2） | 1 秒内数十行 DOUBLE FREE → ILLEGAL_ADDRESS → Disabling |
| 修后同脚本 45 s、含起始 seek | **0** DOUBLE FREE / ILLEGAL / Disabling |
| 修后 3 s 内相邻输出帧哈希 | 逐帧不同（插帧真的改变画面） |
| `_probe_diff.vpy` 565 帧连续出帧 | 0 错误 |

### 2. 修复：DLSS-G 常驻链报「different GPUs」

`dc2c3a0` 未提交的 GPU 路径里 `dlssg_gpu.cpp` 缺 `#include "profiles.h"`，`FilterData::session`
被当成不透明 `Session*`，`->device()` 取不到 D3D12 adapter，LUID 匹配失败 → 误报
「the clip's Vulkan device and the frame generator's D3D12 device are different GPUs」。
已补 include 并用 `static_cast<vdlssg::NgxSession*>` 显式转换。

### 3. 变更：DLSS 超分暂时禁用

稳定 pre 关闭 DLSS 超分（`sr` 会话与 NGX 插帧同进程仍不稳，且用户报告超分改动不生效）：

- `k7f_multi.lua`：新增 `sr_enabled = false`，`sr` 消息在解析前直接拒绝并提示；
  `with_multi()` 不再注入 `sr` / `sr_order`；
- `menu.conf`：「DLSS 超分」三项标注「稳定版不可用」；
- `MEMC_DLSSG_NV.vpy` / `MEMC_VFG_NV.vpy` 的 `Sr = ""`（字面量保持不超分）。

恢复时把 `sr_enabled` 改 `true` 即可，无需改 vpy。

### 4. 变更：HDR 直通固定关闭（`target-colorspace-hint = no`）

`gpu-next + vulkan` 下 `target-colorspace-hint=auto` 在本包 VO 组合里会把 SDR 也按 PQ 输出
（画面发灰/偏色）。稳定 pre 固定 `no`，HDR 源仍由 profile `[hdr-peak]` 按 1000 nit 目标
峰值在 gpu-next 内部 tone map；原 profile 注释行保留在 `mpv.conf` 便于复测。

### 5. 变更：VFG 调试叠加改为可选（`Debug`）

`MEMC_VFG_NV.vpy` 的 `VPY_DEBUG_OVERLAY` 原来是常开（每帧 +0.1~10 ms，且会盖住画面右上
角），现在和其它模块一致由 `Debug = False` 控制。

### 6. 变更：切镜 / 节奏（GPU_SCENE / GPU_CADENCE）同步

`MEMC_VFG_NV.vpy` 与 k7sfunc 官方模板一致：链头 `GPU_SCENE(scene_threshold=Scene)` →
`GPU_CADENCE(cadence_threshold=Dup)` → `FRAMEGEN_VPY(duplicate=0, cadence=Dup)`；vvfg 读
`_SceneChangeNext` / `_Cadence*` 属性，不再自己做 CPU 侧判重。本地包与
`k7sfunc/mpv/portable_config/vs/` 只差 `Resident`（本地包 2 = interop 宿主）。

### 7. 构建

- `vs-dlssg/src/build.bat`：给 CPU-only 单元补 `VS_R82_INC_ARG`（`vsgpu_cu.h` 无条件包含
  `VSVulkan4.h`，`vanr` 也编译它；缺 4.3 头时 CPU 构建才会走到既有分支而不是 C1083）；
- `vsgpu_cu.cpp`：`toUtf8` 在 `/std:c++20` 下 `out.data()` 是 `const char8_t*`，先转
  `const char*` 再交给 Win32；
- 新 `vsgpu_kernels.cubin`（sm_86）随 vvfg 一起分发。

## 已知问题

1. **HDR 直通未复测**：用户已开启 HDR，但本地 `target-colorspace-hint=auto` 的 HDR 冒烟
   未通过 VO 验证（本列 HDR 10bit 输出与 gpu-next 组合待单独处理），故本版仍固定 `no`。
2. **DLSS 超分不可用**：见更新 3。
3. **NGX 冲突（upstream issue #10）**：本版尚未包含「清空滤镜时显式销毁全部引擎」的改动，
   仍建议不要在同一个进程里来回切换 DLSS-G / XeSS-FG / VFG 预设；切换请整个退出 mpv。
4. **VSScript 卸载**：`mpv-src/video/filter/vf_vapoursynth.c` 的 `setMaxCacheSize(0)` +
   `clearCoreCaches` 补丁已在工作树但**尚未重新编译进 `libmpv-2.dll`**；本版 DLL 为
   12-12 13:28 构建。重新编译并复验「反复 seek 后 created==deleted」后再并入下一版。
5. 插帧「显示已启用但画面没变」的另一个诱因是 `drifting`：部分 VO 下滤镜 init 失败后 mpv
   只在日志里写 `Disabling filter`，OSD 仍显示预设名。本版未改变该 UI 行为，可用
   `Debug=True` 确认 SRC/GEN/HOLD/DUP 叠加是否在走。

## 验证命令

```
cd vk-interop
powershell -File test/probe-vpy.ps1 -Tag vfg-check -Out vfg-check.txt -Length 45 -Start 3
# 期望：0 个 DOUBLE FREE / ILLEGAL_ADDRESS / Disabling
```

## 关联

- docs/seek-leak-diag-2026-12-11-night.md（跨帧缓存的历史）
- docs/hdr-gpu-frame-color-metadata-2026-12-10.md（GPU 帧颜色元数据）
- docs/todo-playkit-2026-12-12.md（清单）
