# vlsfg GPU 驻留路径 seek 后 `cuImportExternalMemory ... CUDA_ERROR_OPERATING_SYSTEM` 修复记录（2026-12-28）

## 现象

`dev/mpv` 用 `VSFG_LSFG.vpy` + `:gpu-in` 播放，首次播放正常（日志 `gpu-in: N frames imported, 0 failed`）；seek 后滤镜销毁重建，报：

```
Python exception: vlsfg: resident: cuImportExternalMemory(lsfg buffer): CUDA_ERROR_OPERATING_SYSTEM
[vf] Disabling filter vapoursynth.00 because it has failed.
```

## 根因

- `vlsfg` 的 LSFG session 跨滤镜保留（`keepSessionAcrossFilters()`，`VSFG_KEEP=0` 可关闭），而 Stage 是每个滤镜实例一份，seek 时销毁并重建。
- 修复前 Stage 在 `createStage` 里导出 session 的 upload/readback 显存并 `cuImportExternalMemory`，在 `destroyStage` 里 `cuMemFree` + `cuDestroyExternalMemory`，下次重建再对同一块 Vulkan 显存导入一次。
- 实测：第二次对同一 Vulkan 分配 `cuImportExternalMemory` 返回 304（`CUDA_ERROR_OPERATING_SYSTEM`），即使第一次销毁全部返回 `CUDA_SUCCESS`、主上下文保持存活、重新 `vkGetMemoryWin32HandleKHR` 成功也一样。最小复现（纯 Python，创建/取帧/删除/再创建同一个 FrameGen）：第二次即失败；`lsfg_gpu.cpp` 的 `BufferImport` 改为整个 session 只导入一次后，连续多次重建均正常。
- 结论：驱动不允许对同一块导出的 Vulkan 显存销毁旧导入后再次导入；CUDA 导入及它所在的主上下文必须跟 session 同寿命。

## 修改

- `vs-fg/src/engines/lsfg/lsfg_gpu.cpp`
  - 新增 session 级导入创建/释放逻辑：按 session 的 Vulkan deviceUUID 匹配 CUDA 设备，`cuDevicePrimaryCtxRetain` 一次，导出并导入 upload/readback 一次（`createBufferImport`），释放时 `cuMemFree` + `cuDestroyExternalMemory` 后 `cuDevicePrimaryCtxRelease`（`releaseImport`）。
  - `createStage` 改为 `ensureImport()` 借用 session 的导入指针与上下文；Stage 不再拥有导入与主上下文。
  - `destroyStage` 不再释放导入/上下文，只拆 Stage 自己的 stream、timeline semaphore、kernels、measure、reservation。
- `vs-fg/src/engines/lsfg/lsfg_gpu_stage.h`
  - 新增 `BufferImport`（session 持有：主上下文、两个导入指针、external memory、frameBytes），Stage 只保留借用的 `uploadPtr/uploadPrevPtr/readbackPtr/frameBytes`。
- `vs-fg/src/engines/lsfg/lsfg_session.h` / `lsfg_session.cpp`
  - `Impl` 持有 `gpu::BufferImport*`，`shutdown()` 中在 `pipeline.shutdown()` / `ctx.destroy()` 之前调用 `destroyBufferImport()` 释放 CUDA 导入，保证先于 Vulkan 显存销毁。

## 验证（均为本机 RTX 3080，`dev/mpv/python.exe`，vlsfg 本次重新构建）

- `dev/mpv` 真实窗口 mpv（`--geometry=4000:3000 --focus-on=never`）+ IPC seek：`VSFG_LSFG.vpy:gpu-in` 连续 3 次 seek，日志为 `12 frames imported, 0 failed` 后再 `66/67/66 frames imported, 0 failed`，无报错，mpv 退出码 0。
- `VSFG_LSFG_4.0.vpy:gpu-in` 1 次 seek：`6 frames` → `59 frames imported, 0 failed`，退出码 0。
- 纯 Python 循环重建 FrameGen 3 次：3.1 与 4.0 均 `OK 1/2/3`，退出码 0；`VSFG_KEEP=0` 下 3 次均重建 session（每次都有 `session: ...` 日志）且正常退出。
- `_scratch/lsfg-perf-20261227/gpu_resident_test.py <model> 2`：3.1 与 4.0 的 CPU(resident=1) 与 GPU(resident=2) raw 输出逐字节一致（diffbytes 0, maxdiff 0），退出码 0。

## 备注

- `vs-fg/src/engines/ngx/dlssg_gpu.cpp` 仍是每个 Stage 导入/销毁 session 驻留 buffer 的模式（358 行 `primaryCtxRelease`、298 行导入），如果 dlssg 路径也在 seek 重建时出现同样 304，可参照本修复把导入提升到 session 作用域（本次未改动）。
