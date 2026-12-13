# 2026-12-11 深夜诊断轮：scene_measure 回读链路与「引擎被禁用」现象

## 结论速览

1. **你看到的「每 3 秒重建引擎 / force clean」不是泄漏本身，是诊断节点（SCENE/CADENCE）把链路打挂后 mpv 自动禁用滤镜**。
   - 证据（rt77/rt80/rt82/rt83/rt84，VFG 链，long720p.mkv）：
     `[vf] Disabling filter vapoursynth.00 because it has failed.` 只出现 **1 次**，
     但 seek 计数是 12 → 之后 12 次 seek 全是**无滤镜**播放，自然「不卡、也不重建」。
   - `cached graph` 警告在 rt77/rt104 中为 **0**，说明 `clearCoreCaches` 修复本身有效。

2. **真正的失败点已定位到 `measureScenePair`（vsgpu_pilot.cpp）**，错误三连：
   - `cuExternalMemoryGetMappedBuffer: CUDA_ERROR_UNKNOWN`（rt92，原始实现）
   - `cuImportExternalMemory: CUDA_ERROR_OPERATING_SYSTEM`（rt90/rt94/rt98）
   - `cuMemcpy2DAsync(measure) failed` / `CUDA_ERROR_ILLEGAL_ADDRESS`（历史 WARN）
   三种都是**同一根因的不同表象**：导出映射被拆得太早 / 导入顺序与 VS ready 时序不匹配。

3. **崩溃地址已用 dumpbin 对齐**：
   `vsgpucopy.dll+0x7a97` = `movzx eax, byte ptr [r14+r8*4]`（measure 内核里读 luma）。
   Windows 事件日志 17:48:52 / 17:49:33 / 17:51:28 三次 `0xC0000005` 全部是该偏移 ——
   即「把 CUdeviceptr 当主机指针解引用」的宿主侧实现（我曾试过的纯 CPU 测量）必然崩。

4. **GPU 内核算 + 回读是正确方向，rt98 已跑通 24 次 measure 无一次失败**，
   但 Vulkan 侧随后报 `cuImportExternalMemory: CUDA_ERROR_OPERATING_SYSTEM`，
   说明问题从「测量」转移到了「导入时序」，仍是映射生命周期，不是算法。

## 已确认可用 / 已清理的改动

- 保留（未提交）：
  - `vs-dlssg/src/vfg_gpu.cpp`：`measurePair` 改为复用同一套主机侧算术（`measurePairHost`），
    去掉 `cuMemcpy2DAsync(measure)` 回读。
  - `vs-dlssg/src/vfg_gpu_filter.cpp`：`decide()` 增加 `premeasured` 参数，优先用主机侧预测量。
- 已回滚：`vsgpu_pilot.cpp` 全部实验改动（git checkout），当前与 HEAD 一致，
  `build.ps1 -Target engines` exit=0，11 个文件同步到 pack。
- 环境恢复：`_vfg_nodiag.vpy` 已删除；`k7f_vpypar.json` 已复位为
  `{"__stack":{"framegen":"off","upscale":"0","tfix":"0","stages":""}}`。
  **注意：该文件会被 k7f_vpypar.lua 在播放时改写**（脚本会保存状态），这不是泄漏。

## 待办（下一轮）

- 在 `planeRef`/`Imports::get` 里核对「导入句柄必须在 VS ready 之后、且映射存活到
  streamSynchronize 之后」的全部调用点（含 `copyPlanes`、`launchConvert`、`fromSessionSlot`）。
- 复测顺序建议：先 cadence-only（关 SCENE）跑 12 seek，确认无 `Disabling`；
  再开 SCENE，确认 `measureScenePair` 在长片连续 seek 下不触发 IMP/映射错误。
- 验收指标（与用户原始诉求一致）：
  adapter dedicated 在 12 次 seek 全程波动 < ±150 MiB；日志无 `cached graph`、
  无 `Disabling filter vapoursynth`、无 `memFree failed`。