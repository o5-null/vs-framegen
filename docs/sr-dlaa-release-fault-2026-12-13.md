# SR 目标分辨率语义 + DLAA 释放期崩溃（2026-12-13）

## 用户需求（本次实现）

1. **修掉硬拒绝**：目标不产生增益时不再报错失败。
2. **目标 = 输入的上限**：`1080` 即 `h:1080`；也可写 `(h:1080,w:1920)`、`(w1920)`；缩放直到任一轴到上限即停；
   **不拉伸**，保持源宽高比。
3. **目标为空 → DLAA**；此时只有锐化参数有意义。
4. **锐化**：`sr_sharpness`（-1..1，clamp）在 DLAA 与超分两种情况下都生效。

## 已落地的代码

| 文件 | 改动 |
|---|---|
| `vs-fg/src/fg_create.cpp` | `readSuperResolution()` 上限语义；无增益判定改为「结果框两轴都不大于源才丢弃」（原来单轴判定会误砍 `1080`）；`sr_preset` 读取与 `sr_order` 校验提前 |
| `vs-fg/src/fg_types.h` | `Config` 增加 `char srPreset = 'K'`、`float sharpness` |
| `vs-fg/src/fg_filter.h` | `FilterData` 增加 `bool srUnavailable` |
| `vs-fg/src/fg_filter.cpp` | `srUnavailable` 时直通（不再每帧报错）；preset 变化通过 `SrSession::reset()` 触发重建 |
| `vs-fg/src/sr_session.cpp/.h` | `srSetPreset()` → `srLoadProxy()` 前置；preset 加入 acquire 键；`srSharpness` 经 `acquireDlaa()` 传入；`release()` 引用计数修正 |
| `vs-fg/src/sr_ini.cpp/.h` | `srSetPreset()` + 优先级（env > `VDLSSG_SR_PRESET` > preset 设置值 > `Mode=K-INT8`） |
| `vs-fg/src/sr_preset.h` | 新增 `vdlssg::srPresetLetter()` |
| `vs-fg/src/d3d12_ctx_sr.cpp` | 目标==源时跳过 resample（避免越界） |
| `vk-interop/dev/mpv-playkit-resident/portable_config/vs/MEMC_DLSSG_NV.vpy` | `Sr_Preset` 选项 |

实测（源 640×360，`_dlaa_cases.py`）：`1080`→1920×1080，`w:1920`→1920×1080，`h:720,w:2560`→720×404，
`2x`→1280×720，`h:360` 无增益被丢弃（不报错）。

## DLAA 与帧生成同开的释放期崩溃

**现象**：`multi > 1` 且 SR 目标为空（DLAA）时，出帧正常，但**进程退出**时堆损坏
`0xC0000374`（VapourSynth 错误码 3221226356），偶发 `0xC0000005`。

**定位边界**：
- `multi=1`（仅 SR/DLAA）→ 干净。
- `multi>1` + 普通超分目标 → 干净。
- `multi>1` + DLAA → 崩。
- 换成 SR 自建 D3D12 设备（不复用 FG 设备）→ **仍崩**。说明不是「设备共享」单一原因。
- 探针 `test/probe/srprobe.exe`（不经过 VapourSynth）：create + evaluate 通过，退出阶段崩溃 →
  崩点在 NGX 释放/进程收尾。

**已采取的保护（当前方案）**：
- `fg_create.cpp`：`multi > 1` 且 SR 目标为空时，**禁用 DLAA**，只打一条 warning：
  > `dlaa is not available with frame generation in this build (multi=N): the DLSS SR pass at the
  > source size is disabled. Name a target resolution to use SR, or use multi=1 for DLAA alone.`
  普通插帧照常工作。
- `fg_filter.cpp`：`srUnavailable` 分支直通，不再把兜底路径送进 `upscaleFrame` 报错。

## 重要教训（别再踩）

1. **`os._exit()` 会掩盖退出期崩溃**。`vs-fg/test/new_sr.py` 默认 `os._exit`，`0xC0000374`
   变成了「成功」。看释放期问题必须 `SLOWEXIT=1`（走 `SystemExit` 正常收尾）。
2. **退出期崩溃是概率性的**（约 1/3～2/3），单跑一次不能作结论，`RUNS=6` 才有意义。
   而且改完一处后另一个位置的地址/时序变化，会让「哪个配置崩」的结果漂移——不要用单次结果下结论。
3. **在 `vs-fg\test` 放 `vcruntime140.dll` / `msvcp140.dll` 会污染 Python 进程**：这些 DLL 位于
   加载顺序首位，Python 用错版本 CRuntime 会直接 `0xC0000005`，看起来像插件崩了。已清理，
   不要再往该目录拷运行库。
4. 注入器路线（`interpose.cpp` / `_interpose_run.py`）本次**未走通**：DLL 能加载，但远程调用
   `InterposeEnable` 在目标进程里无法拿到返回值，最后放弃；改为用「配置矩阵 + 多次运行」定位。

## 待办

- [ ] 真正修掉 DLAA/同尺寸 SR 在 `multi>1` 下的释放期崩溃（目前只是禁用 + warning）。
- [ ] `k7s_multi.lua` 面板：`srpreset` 选项、状态持久化、SR 目标分辨率输入框。
- [ ] 文档与本地 commit。
