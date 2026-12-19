# vsfg 上传/下载流水线化 — 阶段进展（2026-12-15）

## 背景
1080p multi=2（1920x816，RTX 3080 10GB）分项实测（详见 `vsfg-perf-offsets-2026-12-15.md`）：
- vvfg CPU：bind 5–12 ms（源帧打包 + HtoD + 同步），run 0.5 ms，download+unpack 8–13 ms；生成帧 13–18 ms
- vdlssg CPU：up_ms 2.4–9.3 ms（UploadColorImpl 打包），eval_ms 1.4–2.3 ms，rb_ms 0.3 ms；生成帧 10–14 ms

## 已做改动 1：vvfg `upload()` 异步化（`vs-fg/src/vfg_session.cpp`）
问题：`upload()` 在 `memcpyHtoDAsync` 之后立刻 `streamSynchronize`（原行 726–729），
`bindPair()` 调 `source()` 两次（prev/cur），即两次串行主机同步，落在 bind 5–12 ms 里。

改动：
- `upload()` 不再在 HtoD 后 `streamSynchronize`：HtoD 留在 lane 的 stream 上；读该共享源表面的 run 排在同一 stream 上，天然有序。
- 新增 `Impl::packedDone[2]` / `packedDoneKnown[2]` 事件（createLane 创建、~Impl 销毁）：每个 packed 主机缓冲一份，记录读它的 HtoD 完成点。
- 复用 `packed[ps]` 前（`upload()` 重新打包分支）`eventSynchronize(packedDone[ps])`；打包后 `eventRecord(packedDone[ps], stream)`。
- `upload()` 签名加 `int& packedSlot`；`source()` 传递。

效果（vvfg cpu 40 源帧 multi=2，2 轮交替，对比改前 vs-fg\bin）：
- 生成帧中位 10.64/10.85 → 10.35/10.70 ms（约 -2~3%）
- VFG_TIMING 分项：bind 5–12 → 2.8–6.1 ms；gen_ms 15–26 → 8.6–12.4 ms；wait 3.3–3.6 ms，unpack 2.2–2.6 ms，run 0.24–0.34 ms
- 编译：`vs-fg\src\build.bat` 通过（vvfg.dll 286720 字节，22:49）

## 已做改动 2：`yuvRowToRgb` AVX2 快速路径（`vs-fg/src/yuv.h`）
问题：`yuvRowToRgb` 的逐行 YUV→RGB 是标量循环，`fg::measureScene` 和 vvfg bind 里
解码时都要用；每像素重算双线性权重与色彩矩阵，是剩余 CPU 大头。

改动：
- 新增 `yuvRowToRgb8Bit420Avx2()`（仅 `_M_AVX2`/`__AVX2__` 下编入）：8 像素/步，
  8 位、4:2:0、非 HDR transfer、chroma left-sited（`shiftX==0`）、`width>=8` 时启用。
- chroma 按对处理（偶 x 取 v[k]，奇 x 取 v[k] 与 v[k+1] 中点），与标量路径浮点序一致；
  垂直插值按行预计算；尾部仍走标量循环。
- 条件见 `yuv.h:230`；Windows 的 `min` 宏把 `std::min` 破坏成语法错，统一写成 `(std::min)(...)`。

验证与效果：
- 单元测试 `work/yuv_avx2_test.cpp`（1920×816 随机 8bit 4:2:0，标量 vs AVX2 逐像素比）：
  `maxDiff=1.1920929e-07 bad=0`，即 float 舍入级别。
- vvfg cpu 40 源帧 multi=2 交替 A/B：新 `vs-fg\bin` 中位 8.29 / 8.36 / 10.00 ms，
  改前基线目录（285696，21:22）10.46 / 10.43 / 12.27 ms（受本机 GPU/CPU 外部负载影响，
  量级 -15~20%，方向一致）；vdlssg 同期 7.46/8.90 vs 基线 8.67/11.10 ms。
- 仍 wait 3.3–4.5 ms / unpack 2.2–3.1 ms（vvfg cpu）：download 的
  `memcpyDtoHAsync + streamSynchronize` 是下一步大头。

## 待做/评估
- vdlssg CPU：`runPass` 每 pass `gpu->endAndWait()`（`ngx_session.cpp:415`）；`UploadColorImpl` 已 `parallelRows`；可考虑 upload 与上一 pass fence 解耦、readback 与下一 pair upload 重叠。
- vvfg CPU 检测：`[vfg] measure: ms=1.0–1.4`（`fg_pair.cpp` 子代理计时），`sample_ms≈0.3`、`reduce_ms≈0.9` 是其中大头；`--scene 0` 关闭后仍 gen_ms≈9.7–14.7。
- `YuvRowWriter::writeBlock`（`yuv.h:298`）的 YUV 写出/色度盒化仍是标量，可同样 AVX2 化（unpack 里的剩下部分）。
- 检测并行化：子代理已完成，采纳 `row_pool.h:31` 并行门槛 band<16→4（`fg::measureScene` 1.386→0.368 ms，1080p，结果逐帧一致）与 `vsgpu_pilot.cpp` 去重复 stream sync（收益在噪声内）；其余方向否决。结论见 `docs/vsfg-detection-parallel-2026-12-15.md`。
- vvfg GPU 驻留（resident=2）0xC0000005 崩溃仍待干净 GPU 复核。

## A/B 命令
```
Set-Location E:\code\dlssg-vfi
$py='C:\msys64\clang64\bin\python.exe'
& $py vk-interop\test\perf_ab.py vvfg cpu 40 <plugin-dir>
```
基线（改前）：`vk-interop\dev\mpv-playkit-resident\vs-plugins`（vvfg.dll 285696，21:22）
新构建：`vs-fg\bin`（vvfg.dll 286720，22:49）
