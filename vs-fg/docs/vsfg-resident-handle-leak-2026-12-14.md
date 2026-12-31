# 驻留路径 NT Section 句柄线性泄漏：定位与修复（2026-12-14）

> **2027-01-01 迁移说明**：文中 `Resident=1` 是迁移前脚本选项；现行模板链头由
> `k7f.VPY_GPU_CHAIN.head()` 自动上传 GPU 帧、链尾不手动回读（官方 R82 边界自动回读），
> 插件按输入帧驻留自动选路、已无 `resident` 参数。

## 现象

驻留播放（`Resident=1`，`GPUDownload` 回读）持续输出时，进程的 **NT Section 对象** 线性增长；
长时间播放后内核 Section/驱动共享引用不回收，用户感知为"内存线性增加"（宿主 WS 与显存基本平稳，
不是 malloc/池块泄漏）。触发于把"每帧同步归还导入"改为"事件完成后再归还"之后：导入条目在表里
留存到 6 槽延迟环排空，同一块分配的再导出变成常态，命中分支的句柄漏关才暴露。

## 测量方法

- 类型分桶：`NtQuerySystemInformation(SystemExtendedHandleInformation, 64)`，按 `ObjectTypeIndex`
  统计目标进程：只有 **type 15 = Section** 增长，Event/Thread/File/Key 全平。
- 时间序列：`--vo=null --untimed --frames=3000 --vf=vapoursynth=~~/vs/_perf_vfg_m5_r1.vpy`，
  4K vp9（3840×1632）素材，每 4 s 采一次 Section 数（`.scratch/perf/htypes2.ps1`）。
- 每次运行都校验 mpv 日志的 `initialized.` / `finished playback` / `Disabling filter`，只认有效样本。
  另一条坑：PowerShell 哈希表键大小写不敏感，`@{t=…;T=…}` 会 ParserError（t/T 视为重复键）。

## 结果（4K，30 fps 源，m5 输出，GPU 同时有 91% 外部负载，只比较斜率）

| 配置 | Section@4s | @8s | @12s | @16s | @20s | @24s | @28s | @32s | 判定 |
|---|---|---|---|---|---|---|---|---|---|
| 修复前（延迟归还 + 事件异步 HEAD 构建） | 246 | 1321 | 2324 | 3217 | 4306 | 5179 | 5980 | 6787 | 线性 +215/s ≈ 3.2 句柄/输出帧 |
| 修复后（本次 CloseHandle） | 150 | 292 | 292 | 292 | 290 | 292 | 281 | 290 | 预热到池稳后持平 |
| 官方 0.4.0 vvfg + 同一 vpy | 15 | 277 | 283 | 283 | 283 | 286 | 283 | 277 | 持平（同步归还，命中路径极少） |
| 官方 0.4.0 vdlssg m2_r1 | 20 | 318 | 321 | 321 | 315 | 321 | 321 | 321 | 持平（预热） |
| 纯 `std.GPUUpload→std.GPUDownload`（无插件） | — | — | — | — | — | — | — | — | 900 帧 56→13，无增长 |

vdlssg / vxessfg 的共享导入表同样走这次修复；实测 vdlssg 驻留预热后持平，xess 的常规档位
（`Resident=0`）根本不走导入路径。播放全程无 `Disabling filter` / `ILLEGAL_ADDRESS`。

## 根因

`vs-fg/src/vsgpu_cu.cpp` 的 `Imports::get()`：

- 键 = `(memoryId, offset, size)`（同一块分配分 Y/U/V 三平面导出，offset/size 必须进键，见 12-11 DOUBLE FREE）。
- **未命中**：`cuImportExternalMemory` 成功后 `CloseHandle(e.handle)`，正确。
- **命中**：复用已有 `devPtr` 后直接 `return true`，**新导出的 NT section 句柄无人关闭**。
  12-12 修 DOUBLE FREE 时把调用方的 `CloseHandle` 都删了（约定"句柄交给 get，get 负责关"），
  命中分支没有补上，于是每次命中漏一个 Section。

`exportGPUPlane` 每次调用都产生一个新的句柄（同一块内存的又一个引用），CUDA 侧持有的是第一次
导入留下的句柄，因此关闭这个新句柄不影响已有映射。

## 修复

命中分支补 `CloseHandle(reinterpret_cast<HANDLE>(e.handle))`，并把契约写成不变量：
句柄交给 `get`，成功/失败/命中都由 `get` 关闭，调用方永不二次关。

## 备注

- 不要用"官方 0.4.0 不涨"作对照推出"这是我们引入的崩溃级问题"：0.4.0 的同步归还让命中路径几乎
  不触发，同一个潜在缺陷被隐藏；本次性能改动（延迟归还 0edf19b / 事件异步 a797fd7）只是让它可见。
- 该句柄泄漏不会导致显存或宿主 WS 线性增长，但长期播放会累积内核 Section 对象与驱动共享引用，
  且播放结束也不回收（进程退出才清）。
- 退役的测量脚本坑：`'--log-file='+$log` 在参数数组里曾导致部分批次不生成日志，早期"stock 不泄漏"
  的对照因此不可信；已统一为 `"--log-file=$log"` 插值并校验日志三行。
