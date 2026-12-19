# vsfg 流水重叠与上传/回读优化研究（2026-12-16）

## 0. 结论

- 两个引擎的 CPU 播放路径（模板 `Resident=0`）都是"一次 VS 调用 = 一次 GPU 等待"的串行结构，但瓶颈不同。
- **vdlssg 4K6×**：稳态每生成帧 `wall 3.3–3.9 ms = GPU 1.95 (eval 1.37 + YUV 转换/回读拷贝 0.57) + CPU 回读解包 ~1.0 + 提交/NGX CPU 调用/同步 ~0.4–0.9`。把每 pass 的 `endAndWait` 拆成"提交 + 按 fence 等待"、回读与上传 staging 多槽化后，稳态理论值 ≈ `max(GPU 1.95, CPU 回读 1.0 + 提交 ~0.4) ≈ 2.3–2.5 ms/帧`；对首帧（upload 3.76 ms）与 pass1 GPU 重叠后 ≈ 8–9 ms。整对估算 `8.5 + 5×2.4 ≈ 20.5 ms`，低于 33.3 ms 预算（4K30fps×6=180fps → 5.56 ms/输出帧），预计可从 160–164 fps 拉到 ~180 fps 以上。
- **vvfg 4K6×**：batch 路径已经把 GPU 完全藏在 unpack 后面（`sync≈0`），关键路径就是 CPU unpack 5.9–6.6 ms/帧，其中 `YuvRowWriter::writeBlock` 是全标量循环。AVX2 化 writeBlock 后预计 unpack 降到 ~1.5–2 ms/帧；此时瓶颈转回 GPU run（当前被 6 ms unpack 掩盖，需 SIMD 后重测，估 2–4 ms/帧）。对首 `bindPair 3.16 ms` 与 `sync 5.10 ms` 是第二瓶颈。
- **优先级**：P0 = vvfg `writeBlock` AVX2（纯 CPU 内核、收益最大、可单测）；P0 = vdlssg 异步 pass + 多槽回读/上传（收益 ~1.5×，需先验证 NGX 多 pass 在飞行）；P1 = 两边共享的 `yuvRowToRgb` 色度 gather 与 `packRgba4` 向量化、vdlssg 回读色度 SIMD 去交错；P2 = vvfg 对首空档、`readDisable` 在 multi>1 时跳过。
- 相关方向（待办）：ffmpeg 零拷贝解码可让上传 CPU 打包整体消失，或退化为一次软解上传；上传耗时通过本流水线隐藏。

## 1. 现状与计时口径

4K6× 分项数据来自 `docs/vsfg-4k-6x-perf-2026-12-16.md`（`perf_ab.py ... --w 3840 --h 2160 --multi 6`，CPU 路径，`--log 1` / `VFG_TIMING=1`）。

### 1.1 vdlssg（`vs-fg/src/ngx_generate.cpp` `NgxSession::generate` 47-272）

每次 VS 调用（对 P、槽 i）：

1. `!samePair` 时：
   - 非 `nextPair`：`stageUpscale(prev, fromPlanes=true)` → `uploadColor(prev)`（CPU 打包 + staging 写入，~1.9 ms/帧 4K）；有 prevMv 时 `uploadMotion(prev)`（`ngx_generate.cpp:185-203`）。
   - `runPass(reset=true, captureOutput=false, ...)`（`ngx_generate.cpp:204`）：`begin()` → record → `NGX_D3D12_EVALUATE_DLSSG` → `endAndWait()`（等 GPU）。
   - `stageUpscale(cur, true)` → `uploadColor(cur)`（~1.9 ms/帧）。
2. `runPass(reset=false, captureOutput=true, ...)`（`ngx_generate.cpp:235`）：`begin()` → 可选 `recordUploadColor`（staging→color 纹理）→ record → `NGX_D3D12_EVALUATE_DLSSG` → `recordPostEvaluate()`（GPU YUV420 转换 + 拷贝到 `yuvReadback_`）→ `endAndWait()`。
3. `readbackColor()`（`ngx_generate.cpp:266-268`）：`Map yuvReadback_` → CPU 解包到调用方平面（~1.0 ms）→ `Unmap`。

`samePair`（同对槽 2..5）跳过第 1 步，只做 pass2 + readback，但仍是"提交即等待"。

### 1.2 vvfg（`vs-fg/src/vfg_session.cpp` `tween` 869-941）

batch 路径（`count > 1`，`vfg_session.cpp:880-913`）：

- 对首（`batchPair != pair`）：`reserveHost(count)` + `bindPair()`（`source(prev)` 通常命中缓存，`source(cur)` 打包 + HtoD，实测整段 3.16 ms）+ `issue(0)`（`nvf.run` + `memcpyDtoHAsync` + `eventRecord(done[0])`）。
- 每槽：`eventSynchronize(done[i-1])`（实测槽 1 为 5.10 ms，槽 2..5 ≈ 0）→ `issue(i)`（~0.25 ms，run + D2H 异步）→ `unpack(batchHost[i-1])`（5.9–6.6 ms）。

即 GPU run/D2H 已经与上一帧 unpack 重叠，关键路径是 CPU unpack。

## 2. vdlssg：流水重叠设计

### 2.1 当前串行点（`vs-fg/src/d3d12_ctx.cpp` 等）

| 资源 | 位置 | 问题 |
|---|---|---|
| `Gpu::endAndWait` | `d3d12_ctx.cpp:689-719` | Close → ExecuteCommandLists → Signal → `SetEventOnCompletion` + `WaitForSingleObject`，每 pass 必阻塞 |
| `allocator_` / `list_` / `queryHeap_` / `queryReadback_` | `Gpu::begin` `d3d12_ctx.cpp:543-562`；`resolveTimings` 722-750 | 单实例。`CommandAllocator::Reset` 要求其 list 已执行完，不能两个 pass 同时在飞行；时间戳读回也单缓冲 |
| `colorUpload_` / `depthUpload_` / `motionUpload_` | `mapColor`/`unmapColor` 501-512，`mapDepth`/`mapMotion` 515-540 | 单 staging。CPU 打包下一帧前必须等上一 pass 的 GPU copy 读完（目前由 `endAndWait` 隐式保证） |
| `readback_` / `yuvReadback_` / `yuv_` | `recordPostEvaluate` `d3d12_ctx_resident.cpp:221-238`；`d3d12_ctx_yuv.cpp:556`、`mapYuvReadback` 560-568 | 单缓冲。GPU 写完到 CPU `Map` 必须等待；下一 pass 也不能提前覆盖 |
| `readbackColor` | `ngx_generate.cpp:266-268` | 在 `runPass` 返回后同步执行，与 GPU 无重叠 |

### 2.2 目标结构：pass 环 + 异步提交

1. **2–3 槽 pass 环**：每槽独立持有 `{ID3D12CommandAllocator, ID3D12GraphicsCommandList, queryHeap, queryReadback, color/depth/motion upload staging, readback buffer（yuvReadback_ 与 yuv_ 转换缓冲）, fenceValue}`。`Gpu` 的 `colorState_`/`motionState_`/`outputState_` 等跟踪状态仍在同一队列上按提交顺序推进，可保留单份。
2. **拆 `endAndWait`**：
   - `bool Gpu::submit(uint64_t& fenceOut, std::string& error)`：`ResolveQueryData`（profiling 时）→ `Close` → `ExecuteCommandLists` → `Signal(fence_, ++fenceValue_)` → 返回 value，不等待。
   - `bool Gpu::waitFence(uint64_t value, std::string& error)`：`GetCompletedValue() < value` 时 `SetEventOnCompletion` + `WaitForSingleObject`，然后 `resolveTimings()`（读取该槽 queryReadback）。
   - 复用某槽前（`begin(slot)`）先 `waitFence(slot.fenceValue)`，再 `allocator_->Reset()`；这样任何时刻最多 2–3 个 pass 在飞行。
3. **`generate()` 的提交/等待顺序**（对 P、槽 i，multi=6）：
   - 槽 i 的 pass 由上一次调用预提交（同对 `i-1` 调用时提交 `i`）；对首则本调用内提交 pass1(reset) 和 pass2(slot1) 两条 list，**中间不等待**（同一 queue 按序执行；pass1 不写 output/readback，pass2 写 `output_` 并拷到自己的 `readback[slot]`）。
   - `waitFence(pass_i)` → `readbackColor` 解包 → 返回。解包前/后预提交槽 `i+1`（若 `i < count`）：`begin(nextSlot)` → 填 opt/eval（`multiFrameIndex = i+1`，`captureOutput=true`）→ `recordPostEvaluate` 拷到 `readback[nextSlot]` → `submit()`。
   - 对首 `nextPair`（prev 已在 color 纹理）：先提交 pass1(reset, 不拷 color)，**同时** CPU 打包 cur（~1.9 ms）→ 提交 pass2（`recordUploadColor` 把 cur staging 拷进 color 纹理，再 evaluate）。这样 cur 打包与 pass1 的 GPU 推理重叠。
   - 非同对首帧：prev/cur 两帧打包无法完全隐藏（prev 帧在调用前不可见），但 `uploadColor(prev)` 提交 pass1 后，`uploadColor(cur)` 与 pass1 GPU 重叠，可省 ~1.9 ms。
4. **预期收益（4K6×）**：
   - 稳态槽 2..5：`3.3–3.9 ms → max(GPU 1.95, 回读 1.0 + 提交 ~0.4) ≈ 2.3–2.5 ms`（~1.5×）。
   - 对首：`12.34 ms → ~8–9 ms`（upload 3.76 中一半被 pass1 隐藏 + pass1/pass2 不等待）。
   - 整对：`~26–28 ms → ~20–22 ms`；输出帧 `6.11–6.24 ms → ~4.5 ms` → fps 160–164 → ~180+，满足 4K6× 预算（5.56 ms/帧）。

### 2.3 风险与验证点

1. **NGX 多 pass 在飞行**：`NGX_D3D12_EVALUATE_DLSSG` 只向传入的 command list 录制命令；同一 queue 按提交顺序执行，理论上前一 pass 未完成时可以录制/提交下一 pass。但 `ngx_generate.cpp:580-581` 记录过"把多 pass 合进同一 list 是错的：转换 dispatch 读到被下一个 evaluate 覆盖的 `output_`"。本方案每 pass 独立 list + 独立 readback 槽规避了覆盖；仍需确认代理 `dlssg_for_sm86` / 真实 NGX 不要求 pass 间 CPU fence（内部历史缓冲、feature 状态）。
   - 验证：写 probe（`work/`），同 pair 连续提交 slot 1..5 不等待，再逐个 `waitFence` + 回读，与当前串行结果逐帧比较（bit-exact；或复用 `VDLSSG_HASH_OUT` / md5）。
2. **`CommandAllocator::Reset` 在 GPU 执行中会失败** → 每槽独立 allocator，复用前必须 `waitFence`。
3. **profiling 时间戳**：`queryHeap_`/`queryReadback_` 每槽独立；`resolveTimings` 在 `waitFence` 后调用（`timings_` 按槽暂存，回读后合并到 `GenerateResult`）。
4. **持久 Map 的 staging 复写**：upload heap 持久 Map 后 CPU 可随时写，但 GPU copy 未完成时覆盖会撕裂；由槽 fence 保证（槽的 copy 位于该槽 list 开头，通常在 evaluate 结束前已完成）。
5. **YUV420 转换的 `yuv_` 中间缓冲**：`recordYuv420Convert` 写 `yuv_` 再 `CopyBufferRegion` 到 `yuvReadback_`（`d3d12_ctx_yuv.cpp:550-556`），多槽时 `yuv_` 也要每槽独立或保证同槽串行。
6. **非 YUV 回读路径**（`readback_`，RGBA half/10bit）同样要按槽多缓冲（`mapReadback`/`recordPostEvaluate` 227-238）。
7. 共享纹理/驻留路径（`generateTextures*`）不走 CPU 上传/回读，先不改。

### 2.4 上传 CPU 优化（`yuv.h` / `color_pack.h`）

4K8bit 4:2:0 SDR 上传 1.88 ms/帧（对首 2 帧 3.76 ms），构成：

- `yuvRowToRgb8Bit420Avx2`（`yuv.h:127-209`）：每 8 像素一批，但色度垂直插值用标量 `vert()` 取 8 个 chroma 值（16 次调用 + 8 次 `std::min`）再用 `_mm256_setr_ps` 拼 8 lane；Y 用 `_mm256_cvtepu8_epi32` 每批 8 像素。
  - 改法：`_mm_loadl_epi64` 一次读 4–5 个 chroma 字节 → `_mm256_cvtepu8_epi32` → 垂直插值 `_mm256_mul_ps/add_ps` → 用 shuffle/blend 生成偶/奇 lane（偶 = u[k]，奇 = 0.5·(u[k]+u[k+1])）。预计该函数降 40–60%。
- `packRgba4`（`color_pack.h:44-62`）：每 4 像素标量写 `float t[16]` 再 2 次 `_mm256_cvtps_ph`。
  - 改法：8 像素一批，3 个 `__m256` 载入 r/g/b，用 unpack/shuffle（或 `_mm256_permutevar8x32_ps` 两组）交错成 RGBA，4 次 `cvtps_ph` + 2 次 store，去掉 `t[]` 中转。
- 预计上传 `1.88 → ~1.0–1.2 ms/帧`。

### 2.5 回读 CPU 优化（`ngx_color_io.cpp:161-279`）

- `rb_ms ≈ 1.0 ms`（8bit 输出）：`ngx_color_io.cpp:182-229`，luma 走 `parallelRows`+`memcpy`（快）；chroma 逐 `uint32` 取 4 字节写 U/V 行（`uvWords=960 × 1080 ≈ 1M` 次循环，含 `bytes==1` 分支）。
  - AVX2 `pshufb` 去交错：16 字节（4 个 `U0 V0 U1 V1`）→ 8 字节 U、8 字节 V，两个 mask + `packus`；每 32 字节处理 8 个 chroma 对。预计 chroma ~0.5 → ~0.1 ms，总回读 ~0.6 ms。
  - 10bit 路径（`bytes==2`/`lut8` 查表）同理可做 16 位 shuffle 优化（次要）。
- Map/Unmap 整个 footprint 一次不可避免；Map 必须在该槽 fence 之后。

### 2.6 其他小项

- `multiFrameCount > 1` 时 `result.suppressed` 恒为 false（`ngx_generate.cpp:250-253`），`recordDisableReset`（`d3d12_ctx.cpp:473-477`）与 `recordDisableReadback`（480-484）每 pass 的两次小 copy + transition 可跳过（收益小）。
- `s.gpu->setYuvColor(format)` 每调用一次（`ngx_generate.cpp:101`），可只在 format 变化时调用。
- `readDisable` 只是 Map 4 字节回读（`d3d12_ctx.cpp:487-498`），无额外同步；异步化后需在该 pass fence 之后调用。

## 3. vvfg：unpack 向量化与对首空档

### 3.1 当前状态

- batch 已重叠（`vfg_session.cpp:880-913`）：`eventSynchronize(done[i-1])` → `issue(i)` → `unpack(batchHost[i-1])`。4K 实测槽 2..5 `sync≈0, issue≈0.25, unpack 5.87–6.55 ms`，GPU 被 unpack 掩盖。
- 瓶颈 = `unpack`（`vfg_session.cpp:951-992`）：`parallelRows(chromaRows)` 每 chroma 行 `unpackRow`（AVX2，`vfg_row_pack.cpp:54-76`，快）+ `YuvRowWriter::writeBlock`（`yuv.h:298-351`，全标量）：
  - luma 每像素：`hdr_` 判断 + 3 乘 2 加 + `yuvWriteClamp`（`yuv.h:100-104`）+ `yuvStoreSample`（`yuv.h:106-115`，含 `bytes` 分支、`float→int`、逐字节写）。
  - chroma 每输出样本：嵌套 `dy/dx` 2×2 循环，每样本 `hdr_` 判断 + 累加 + 边界判断，然后 Y/Cb/Cr + 2 次 `yuvStoreSample`。
  - 16 线程、每线程 ~68 chroma 行（136 luma 行 × 3840 ≈ 52 万像素）+ 13 万色度样本，标量 ~6 ms。

### 3.2 `writeBlock` AVX2 快速路径（P0）

条件：`bytes_ == 1 && format_.subW == 2 && format_.subH == 2 && !hdr_`（8bit 4:2:0 SDR，常见片源）；其余保持现有标量路径作为参考实现。

- **luma**：一次 8 像素载入 r/g/b `__m256` → `Y = kr*r + kg*g + kb*b` → `*lumaOutScale + lumaOutOffset` → clamp `[0, maxValue]` → `+0.5` → `cvttps_epi32` → `packus_epi32` / `packus_epi16` → 存 8 字节。4K 每行 480 次迭代。
- **chroma**：一次处理 8 luma 像素 = 4 chroma 样本；对 row0/row1 的 r/g/b 各 8 lane，相邻对求和（`hadd_ps` 两次或 shuffle+add）×0.25 → 4 样本 R/G/B（可用 8 lane 一次处理 16 像素）→ Y/Cb/Cr → clamp/量化 → 存 4 字节 U、V；`subH==2` 展开，去掉嵌套循环与逐样本边界判断（尾部单独处理）。
- 保持与标量路径一致的取整语义（`value + 0.5f` 截断、clamp 顺序），要求逐像素 bit-exact 或 ≤1（按现有 `yuvRowToRgb` AVX2 的"末位可能不同"标准记录）。
- 预期：writeBlock ~5.5 → ~1.0–1.5 ms（参照 `packRow` AVX2 8 像素/步实测 <1 ms），unpack 总 ~1.5–2 ms/帧。
- 附带收益：`YuvRowWriter` 也被 `fsr4_gpu.cpp:265`、`fg_io.cpp` 使用；HDR 的 `fromLinear` 标量 pow 是大头，可另做向量化（低优先级）。

### 3.3 unpack 变快后的下一瓶颈（P1）

- 当前 GPU run 被 6 ms unpack 掩盖；unpack 降到 ~1.5 ms 后，每槽 wall ≈ `max(GPU run+D2H, 1.5 + 0.25)`。对首实测 `sync 5.10`（HtoD 25 MB + run0 + D2H 25 MB），稳态 run 需复测（估算 2–3 ms/帧）。若 GPU run ~2.5–3 ms → 每对 `3.16 + 5.10 + 5×3 ≈ 23 ms`，低于 33.3 ms 预算。
- 对首 `batch pair start 3.16 ms`：`source(cur)` 打包 1 帧（~1.6 ms，`vfg_session.cpp:703-760` 与 vdlssg 共用 `yuvRowToRgb`）+ `nvf.setU32/setImage` 调用开销。`yuvRowToRgb` 优化（§2.4）同样受益；`nvf.set*` 的开销可用 `VFG_TIMING` 细分。
- 跨对预取受 VS 回调模型限制（`docs/vsfg-vs-prefetch-research-2026-12-16.md`：VS 无内置 Prefetch、`fmParallelRequests` 无收益、依赖宿主并发窗口），本阶段不做。
- 可选：`reserveHost` 只在 count 变化时执行（已如此）；`issue()` 内 `ctxPushCurrent/Pop` 每槽一次，可测其开销。

### 3.4 vvfg 上传

- `upload()`（`vfg_session.cpp:703-760`）：`parallelRows(h)` 每行 `yuvRowToRgb` + `packRow`（`vfg_row_pack.cpp:17-51`，AVX2 8 像素/步，10bit 简单移位）。4K8bit 上传 ~1.6 ms/帧，大头是 `yuvRowToRgb` 的色度 gather → §2.4 优化直接受益。

## 4. 验证计划（顺序）

1. **内核单测**（`work/bench_kernels.cpp`，clang++ 编译）：`writeBlock` AVX2 vs 标量、`yuvRowToRgb` 优化前后、`packRgba4` 优化前后；1080p/4K，校验 bit-exact 或 ≤1，记录耗时。
2. **vdlssg 异步 pass probe**：给 `d3d12_ctx` 加 2 槽环（allocator/list/query/readback/staging），`submit()`/`waitFence()`；先不改 `generate()` 流程，只验证"连续提交不等 → 逐个 wait"结果与串行一致（md5/逐帧比较），再接入预提交流水。
3. **vvfg SIMD 后复测**：`VFG_TIMING=1 --log 1`，4K multi=6，确认 unpack 与 GPU run 新分项，再决定对首优化。
4. **整机复测**：`python vk-interop/test/perf_ab.py <engine> cpu 16 vs-fg\bin --w 3840 --h 2160 --clip <4K> --start 10 --multi 6`，对比 `docs/vsfg-4k-6x-perf-2026-12-16.md` 基线。
5. **实际播放 A-V**：`work/play_avsync.js` 4K multi=6，确认 `avsync` 不再漂移（对照 `docs/vsfg-4k-6x-avsync-test-2026-12-16.md`）。

## 5. 文件索引

- `vs-fg/src/ngx_generate.cpp:47-272`（CPU 路径 generate）、`:274-630`（共享纹理路径）
- `vs-fg/src/ngx_session.cpp:351-426`（runPass / endAndWait 计时）
- `vs-fg/src/d3d12_ctx.cpp:501-540`（map/unmap staging）、`:543-562`（begin）、`:583-601`（copyUploadToTexture）、`:689-719`（endAndWait）、`:722-750`（resolveTimings）、`:753-768`（map/unmapReadback）
- `vs-fg/src/d3d12_ctx_resident.cpp:221-238`（recordPostEvaluate）、`d3d12_ctx_yuv.cpp:273-...`（recordConvertOutput）、`:550-574`（YUV 回读拷贝/Map）
- `vs-fg/src/ngx_color_io.cpp:71-150`（UploadColorImpl）、`:161-279`（ReadbackColorImpl）
- `vs-fg/src/yuv.h:127-209`（yuvRowToRgb8Bit420Avx2）、`:282-364`（YuvRowWriter）
- `vs-fg/src/color_pack.h:17-62`（unpackRgba4/packRgba4）
- `vs-fg/src/vfg_session.cpp:303-320`（Lane）、`:703-866`（upload/source/reserveHost/issue/bindPair）、`:869-941`（tween）、`:951-1019`（unpack/download）
- `vs-fg/src/vfg_row_pack.cpp:17-76`（packRow/unpackRow AVX2）
- `vs-fg/src/row_pool.h:18-139`（RowPool：16 线程，band<4 串行）
