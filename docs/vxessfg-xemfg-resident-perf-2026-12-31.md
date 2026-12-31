# vxessfg（XeMfg provider）GPU 驻留路径性能修复与正确性修复

日期：2026-12-31

## 问题

`vxessfg` 使用 `VXESSFG_PROVIDER=xemfg`（xess_mod XeSS-FG → MFG-Unlocker 的 D3D12
provider）时，GPU 驻留路径（`resident=2`）性能远低于其它引擎：

- 1080p（1920x816，multi=5）：mean 37.5 ms/生成帧（27 fps），首段存在秒级停顿
  （max 3092 ms）。
- 4K（3840x2160，multi=5）：首个真实生成对 ~1.16 s/帧，mean 95 ms。

## 根因

`repos/MFG-Unlocker/source/native/xess/d3d12_provider.cpp` 的 XeMfg provider 采用批模型：

- `GenerateBatch`：`previous = havePrevious && !reset && sameAreas && sameKinds ? prior : slot`，
  `reset=true` 时 previous 与 current 是同一个槽（退化为 (A,A) 对）；`NewBatch(index, lastIndex,
  count, batchCount, batches) = index==1 || index<=lastIndex || count!=batchCount || batches==0`。
- `ExecuteRange`（`ngx_provider_policy.h:314`）：`first=0` 的调用执行该对的全部共享工作
  （完整 batch），`first>0` 的调用只是同一批的单输出提取。

修复前 `vs-fg/src/engines/ngx/dlssg_gpu_filter.cpp` 对**每个生成帧**都执行：
pass1（`reset=true`、`multiFrameCount=mult-1=4`、`multiFrameIndex=0` 被 `ngx_resident.cpp`
钳成 1，且 `index==1` 必触发 `NewBatch`）+ pass2（`multiFrameIndex=slot`）。这导致：

1. 每对（multi=5，4 个生成帧）执行 5 次完整 batch（4 次 pass1 退化 batch + 1 次 pass2 slot=1
   的正确 batch），再叠加 3 次单输出提取；3.5x 以上的 GPU 工作浪费。
2. slot 2/3/4 的 pass2 不是 continuation 于正确对的 batch，而是续用最近一次 pass1 的
   `f.exec`（prev=cur=A 的退化对）——输出是同批三点一致的重复帧。实测旧版 multi=5 生成对
   n=20..24 哈希：`b467(real), e99e, 0d73, 0d73, 0d73`（后 3 个完全相同）。

CPU 路径（`ngx_generate.cpp` `generateTexturesMulti`）已有正确规则：`needSeed =
!(pairSeeded && lastPairIndex + 1 == pairIndex)`，seed 为 `reset=true,count=1,index=1`，
之后每个输出 `runPass(reset=false, multiFrameCount, i+1)`。驻留路径没有对齐这个规则。

## 修复

`vs-fg/src/engines/ngx/dlssg_gpu_stage.h`：`Stage` 增加批连续状态
`chainValid / chainPairA / chainPairB / chainPos / chainCount`。

`vs-fg/src/engines/ngx/dlssg_gpu_filter.cpp` `getFrame`：

- `count = mult - 1`，`index = haveCadence ? group.pos : slot`，pair 取 `group.pairA/pairB`。
- `continuation = samePair && index>=2 && index<=count && index == chainPos+1`：
  只发一个 pass（`reset=false, copyColor, multiFrameIndex=index`），单输出提取。
- `chainedPair = chainValid && chainCount==count && index==1 && chainPairB==pairA &&
  chainPairB!=chainPairA`：上一对的 cur 已是本对的 prev，provider 的 `prior` 槽直接可用；
  只发一个 `index=1` 的 pass（provider 内部 `NewBatch(index==1)` → `GenerateBatch` 成对）。
- 其余情况（首对、hold/cut 之后、乱序请求）：`seed`（`reset=true, count=1, index=1`，ring
  slot 0 异步）+ eval（ring slot 1 等待），与 CPU 路径 seed 一致；provider 在 `index=p>1`
  的新 batch 上会一次生成 outputs 0..p-1，因此乱序/跳 slot 请求也正确。
- `hold` 路径（dolby-vision、scene cut/duplicate、suppressed）与 tail 分支调用
  `invalidateChain()`，下次真实插值对重新 seed（等价 CPU 的 `pairSeeded=false`）。
- 成功 eval 后更新 chain 状态。

## 验证

宿主：VapourSynth R82（`.venv\Scripts\python.exe`），`resident=2`，脚本
`vk-interop/test/perf_ab.py`（GPU 驻留，`gpu` 模式）。

| 场景 | 修复前 | 修复后 |
|---|---|---|
| 1080p xemfg multi=5（48 源帧） | mean 37.54 ms / 27 fps，max 3092 ms | mean 2.63 ms / 380 fps，med 2.56，p95 4.58，max 7.3 |
| 4K 3840x2160 xemfg multi=5（24 源帧） | mean ~95 ms，max ~2848 ms，首对 ~1.16 s/帧 | mean 6.87 ms / 146 fps，med 2.74，p95 18.44，max 224.8（首对含首次加载），稳态 slot1 ~3–4.6 ms、slot2–4 ~2–3 ms |
| 1080p sm86（官方 DLSS-G）multi=4 回归 | mean 10.58 ms / 95 fps | mean 2.63 ms / 381 fps，每对 3 帧互不相同 |
| 1080p dlssg mfg D3D12 multi=5 回归 | mean 4.25 ms / 235 fps | mean 3.41 ms / 293 fps，每对 4 帧互不相同 |

正确性证据：

- 1080p xemfg GPU 输出哈希（n=20..24，真实生成对）：`b467(real), e99e, 4d1d, 0b17, 993a`
  （修复前 slot2–4 全为 `0d73`）。
- `.scratch/xemfg-perf/MAD_check.py`：生成帧对 prev/cur 源帧的平均绝对差随 slot 单调推进
  （如对 4/5：to_prev 9.50→12.37→15.53→18.23，to_cur 11.38→8.77→5.58→2.71）。
- `.scratch/xemfg-perf/ooo_check.py`：40 帧乱序/跳跃（跨对乱序、对内降序）请求与顺序请求
  逐帧哈希完全一致。
- 构建：`cd vs-fg\src; .\build.bat vdlssg vxessfg`（74/74 成功）。

## 修改文件

- `vs-fg/src/engines/ngx/dlssg_gpu_stage.h`
- `vs-fg/src/engines/ngx/dlssg_gpu_filter.cpp`
