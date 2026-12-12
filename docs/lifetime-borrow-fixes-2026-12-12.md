# vfg / dlssg 生命周期与借用修复（2026-12-12）

日期：2026-12-12
源码：`vs-dlssg/src/`

## 背景

用户报告「vfg 播放 5-10 分钟后崩溃，12.03 之后全部版本，无关原生/VS 调用」。前一天已把
`vfg_session.cpp` 的源面从 managed 内存改回 `cuMemAlloc`（见
`docs/vvfg-managed-memory-freeze-2026-12-12.md`）。这次是把两套引擎（vfg、dlssg）的
导入借用模型逐处对齐，并顺手清掉生命周期缺口。

## dlssg 侧（P0）

1. **输出帧导入借用从不归还**（`dlssg_gpu.cpp` `fromOutputBuffer`）
   `importOutput()` 对输出帧 `exportGPUPlane` 后 `addBorrow`，但滤镜的 `releaseImports()`
   只归还 prev/cur/prevField/curField，输出的那一份借用计数永不归零 → 导入表到
   `kMaxImports=256` 时整批 `cuMemFree`，上一帧 devPtr 被 VS 池复用 → DOUBLE FREE /
   `CUDA_ERROR_ILLEGAL_ADDRESS`。现在成功与失败出口都 `finishImports(stage, planes)`
   （`streamSynchronize` 一并排空读回内核）。
2. **平面基址漏加 `e.offset`**（`importFrame` / `importField` / `importOutput` 三处）
   `Imports::get` 映射整块分配（`bd.offset = 0`），同一块分配里的 y/u/v 各有自己的 offset，
   基址必须是 `imported.ptr + e.offset`。vfg 一直如此，dlssg 三处都是裸 `ptr`。
3. **`copyFrame`** 所有出口都 `finishImports`。
4. **`dlssg_gpu_filter.cpp`** 两处重复的 `releaseImports()` 调用删掉。
5. **`enableResident` 失败泄漏**（`d3d12_ctx.cpp`）
   循环内失败直接 `return false`，已建的常驻资源与 NT 句柄不回收，下次再建会在已占用句柄上
   再 `CreateSharedHandle`。新增 `Gpu::releaseResident(bool cudaImports)` + RAII 回滚；
   `~Gpu` 改用它。拆句柄前用 fence 排空队列（`ID3D12CommandQueue` 没有
   `SetEventOnCompletion`，要走 `ID3D12Fence`）。
6. **SR 失败后引擎包 ini 停在 INT8**（`sr_session.cpp` `Impl::shutdown()`）
   `srRaiseIniMode` 写的 `Mode=M-INT8` 只在首次评估成功时恢复；SR 建链失败或用户不再跑 SR
   时文件被永久改写。`shutdown()` 里补 `srRestoreIniMode`。

## vfg 侧

1. `vfg_bridge.cpp` attach / dispatch 两处失败回滚顺序：`release(session)` 在
   `vfgb::destroy(gpu)` 之前会让 `Gpu::~Gpu` push 已销毁的 context（UAF）。
2. `vfg_bridge_gpu.cpp` `mapCopy`：`graphicsMap` 失败仍无条件 `graphicsUnmap`；顺带删掉
   unmap 前多余的 `streamSynchronize`。
3. 新增 `reset_caches()`：`reset()`（每次 seek）不清 `opened`/`fences`/`fenceMax`，每次 seek
   泄漏整张共享纹理。
4. `vfg_bridge.cpp` 删掉只写不读的 `pair` 字段（跨线程非原子写）。
5. `vfg_session.cpp` `~Impl` 在 `streamDestroy` 前补 `streamSynchronize`；`createLane` 失败
   路径用 `failPop` 收回 current context push。

## 矢量场改动

- `NvOfMotion::init` 增加 `lumaSource` 参数：SR 与插帧在同一进程各有一套 NVOF 时，后建的那套
  可以借用前一套的 `luma_[0..1]` 纹理，不再每套各占一份 R8 显存。
- `executeRawFenced`：输入栅栏值可传，SR 的 luma 由它自己的队列写、用它的 fence 收尾，不再假定
  luma 已就位。
- `executeRaw` 里没用的 `[diag]` stderr 打印删掉；每次 Map 读回前先 `Unmap`。
- `VectorField::reset()` 也清 `lumaReady`（CUDA 路径的参考帧不能跨流）。
- `buildLuma` 按 `colorBits()` 分 8/10/16 位换算（R16F 的首字节是半个指数位，不是亮度）。

## 验证

- `cmd /c "cd /d E:\code\dlssg-vfi\vs-dlssg\src && build.bat"` 全部目标编译通过（只剩
  `dlssg_gpu_filter.cpp(86)` 的历史 C4267）。
- 720p GPU 帧生成 smoke（vvg）EXIT=0。
- 待办：SR 复用插帧矢量这条链路尚未端到端跑过（需要一次带 `sr=` 的播放验证）。
