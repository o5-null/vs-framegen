# GPU 帧槽与流水线设计（vf_vsgpu / vf_vapoursynth_gpu）
  `hwdec_vulkan.c:43` 装的是 `ra_vulkan` 的锁，libplacebo 不经过它。需在 VO 侧统一。
| D22 | `vs-src/src/core/vscore.cpp` `VSCore::freeCore()` 不复检存活节点：Python 侧脚本 globals 已销毁、但仍有节点停在 `refs==1 && consumers==0`（实测 `vsgpucopy.Cadence` 与 `vsgpucopy.Scene` 每代各 1 个），无人再释放 → `Input` 实例永不 `freeFilter` → core 永不析构 → VkDevice + 分配器每 seek 多留一代 | I1/I3 | **已修（2026-12-14）**：vscode.h 加 `allNodes` 注册表 + `reapOrphans()`，`freeCore()` 在 `threadPool->waitForDone()` 后回收「refs==1 且无消费者」的节点（触发点是 pyx 退休表在下一个 freeScript 开头调 `freeCore`，此刻脚本环境已销毁，不会误杀 Python 仍持有的节点；`clearCoreCaches` 阶段做同样的事会早一步误杀）。修后 20 seek：`unload done: in_node_active=0` ×21、`[vsreap] freed 2` ×21、device created/deleted 21/21、`still alive after freeScript` 0、nvidia-smi 驻留 1962→3591 MiB 无逐 seek 台阶 |
# GPU 帧槽与流水线设计（vf_vsgpu / vf_vapoursynth_gpu）

> 本文记录「槽 + 时间线信号量」这套帧路径的**设计意图与不变量**。改这两个滤镜前先读本文和
> `AGENTS.md` §3；代码与本文冲突时，先判断是哪一边错了，不要直接改代码去迁就现状。
> 行号以 2026-12-09 的 `interop` / `pr24316` 工作树为准，改动后会漂移，按符号名搜索。

## 1. 两条路径，两个槽模型

| | `vf_vsgpu`（CUDA 上传/回读） | `vf_vapoursynth_gpu`（VS 平面导入） |
|---|---|---|
| 数据来源 | 解码器的 AVVkFrame → CUDA / 线性缓冲 | `vsxexport` 插件导出的 NT 共享内存 + 时间线信号量 |
| 槽的内容 | `cmd[]` + `staging[]` + `pend[]`（每槽记录"哪张图还在 VO 手里"） | `cb[4]` + `fence[4]` + `ilv_stage[4]` / `sh_stage[4]` |
| 槽回收依据 | timeline `sem_value`（VO 消费完才 +1） | 本模块自己的 `VkFence`（提交完成） |
| 目标 | 上传与计算重叠 | 导入拷贝与 VS 计算重叠 |

**核心区分（最容易出错的地方）**：槽（slot）只保证「我的命令缓冲/fence 能安全复用」，
**不保证**「上一帧写过的那张 AVVkFrame 可以覆写」。图像归属永远由 `AVVkFrame` 自己的
`sem[]/sem_value[]` 表达。把这两件事混为一谈，就会写出「slot 空着就往回写、VO 还在采样」
的竞态（D3）。

## 2. 三条时间线，三种语义

| 时间线 | 谁 signal | 谁 wait | 语义 / 后果 |
|---|---|---|---|
| `vkf->sem[p]`（ffmpeg AVVkFrame，每平面） | 我们在提交里 `sem_value[p] + 1` | **同一提交也要 wait `sem_value[p]`**；VO 消费后 wait 新值 | 「上一次消费者读完之前不许覆写」。只 signal 不 wait = 覆写在用图像（D3） |
| VS `ready` 时间线（每帧新句柄） | VS 生产侧 | 我们在 **CPU** 上等（不进 submit） | 进了 submit 会和同队列上的解码器互等死（见 §4） |
| VS `done` 时间线（每帧新句柄） | 我们在提交里 `rec.doneValue` | VS 生产侧 | VS 据此复用平面内存；**任何失败路径都必须归还**，否则生产侧永久卡住（D5） |

`ready` / `done` 的 NT 句柄每帧由生产侧 `DuplicateHandle` 新建（`vsxexport.c:163-167`），
所以「每帧 import 一个新 `VkSemaphore`」本身是必要的；错的是**销毁时机**，不是重建本身。

## 3. 不变量（代码必须满足）

- **I1 提交内必须 wait 帧自身的时间线**
  每个有 `sem[p]` 的平面，`pWaitSemaphores` 收 `vkf->sem[p]`、`pWaitSemaphoreValues` 收
  `vkf->sem_value[p]`，`pWaitDstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT`，同时 signal `+1`。
  依据 `ffmpeg-src/libavutil/hwcontext_vulkan.h:294-299`（"Must be waited on at every submission"）。
  违反：VO 采样期间图像被覆写 → 间歇撕裂 / 半新半旧，校验层报 timeline 语义错误。

- **I2 信号量对象不能活过引用它的提交，也不能死在它前面**
  时间线信号量被销毁前，引用它的提交必须完成（`VUID-vkDestroySemaphore-semaphore-05149`）。
  槽内策略：`ready_sem`/`done_sem` 按 **slot 索引**保存，销毁点只能放在该 slot 的
  `vkWaitForFences` 之后；禁止「每帧开头先 `vkDestroySemaphore`」。

- **I3 句柄所有权：import 完成后立即 `CloseHandle`，缓存命中也要关**
  生产侧每帧给新句柄（`vs-src/include/VSVulkan4.h:406-410`：key by `memoryId`，close surplus handles）。
  `get_import()` 命中缓存分支必须 `CloseHandle(pl->handle)` 再 return，否则每帧每平面漏一个
  NT 句柄（D4，长播必然耗尽）。CUDA 侧 `cuImportExternalMemory` 同理（D13）。

- **I4 逐平面维护 `layout[]/access[]/sem_value[]/queue_family[]`**
  multiplane 单图时索引 0 代表全部（`hwdec_vulkan.c:251`）；**一图一平面**时必须逐张
  transition 并逐索引回写。只写 `layout[0]` 会让 `img[1..2]` 以 `UNDEFINED` 被当成
  `TRANSFER_DST_OPTIMAL` 使用（D6）。模板见 `vf_vsgpu.c:468-484`。

- **I5 队列是 externally synchronized**
  `vkQueueSubmit` 的 `queue` 必须持 `AVVulkanDeviceContext.lock_queue`。libavutil 61
  （`ffmpeg-src/libavutil/version.h:81`，`FF_API_VULKAN_SYNC_QUEUES` 仍开）下
  `hwdec_vulkan.c:113-116` 会真的装上回调，所以「新 API 不需要锁」的前提不成立（D1）。
  正确模板：`vf_vsgpu.c:456-460`。

- **I6 失败必须归还**
  任何在 `ring_pop` 成功之后失败的路径（import 语义失败 / 等 ready 超时 / 分配失败），
  都要么提交一个只 signal `done_sem` 的空提交（`commandBufferCount = 0` 合法），
  要么走 `vsx_ring_drop`，让 VS 侧能回收平面；同时必须 `vkEndCommandBuffer`。

- **I7 销毁顺序：先 idle，再释放**
  `destroy_vk` 里先 `vkDeviceWaitIdle(g->dev)`，再销毁 import 的内存/信号量/fence（AGENTS §3.10）。
  当前是「先 `vkDestroyBuffer`/`vkDestroySemaphore`，最后才 `vkWaitForFences`」，反了（D7）。

- **I8 校验前置**
  所有可能失败的准备（`get_import`、`ensure` / `wait_*`）都放在 `vkBeginCommandBuffer` 之前；
  `vkResetCommandBuffer`/`vkBeginCommandBuffer` 的返回值要检查（D12）。

- **I9 共享状态要加锁**
  `vfgpu_frame` 由 VS 的 worker 线程经 `vs_frame_done` 直接调用（`vf_vapoursynth.c:306-333`，
  CPU 路径 `max_requests = av_cpu_count()`，`vf_vapoursynth.c:1163-1170` 只有 gpu_in 才收紧到 2），
  `g->slot++`、`imports[]`、信号量数组都是共享状态。用一把滤镜内部 mutex 保护，
  且**锁内不碰 mpv 的锁**、不跨等待。

- **I10 slot 必须独占**
  全局计数轮转只保证「不同线程拿到不同编号」，不保证「同一编号同时只有一个使用者」：
  4 个 slot、最多 16 个并发请求时，第 5 个线程会回到第 1 个 slot，而此时第 1 个线程可能
  还没提交（fence 还是上一帧的信令态，`vkWaitForFences` 会立刻通过），两个线程随后
  `destroy_slot_sem` / `vkResetCommandBuffer` / `vkResetFences` 同一组对象 → 竞态。
  必须按 slot 加锁，锁的覆盖范围是「等到 fence → 建 CB → 提交 → 回写 sem_value」。

- **I11 导入必须「用完即还」，不是「缓存越多越好」**
  `VSVulkan4.h:476-489`：Windows 上持有 import 会让这块共享分配**按设备再计一次**进程预算
  （`VS_GPU_IMPORT_CHARGED_AGAIN = 1`），并明确要求「keep the number of imports you hold bounded」；
  `:482-484`：core 已经释放的块，只要我们还持有 import 就被我们单独钉住，core 也不再计入。
  `:728-730`：被释放的区域**立刻回到池里**可被下一个资源复用。
  规范侧依据（`VkMemoryDedicatedAllocateInfo` / `VkMemoryDedicatedRequirements`）：
  导出共享的单位是**整块 `VkDeviceMemory`**，导入方必须建**独占分配**并把 `buffer` 绑成与导出方
  同一个（`VUID-VkMemoryDedicatedAllocateInfo-buffer-04752` 等），所以块内无法再切分给多个 buffer；
  `requiresDedicatedAllocation` 对 Win32 外部内存并不强制（`VkMemoryDedicatedRequirements`：仅
  DRM_FORMAT_MODIFIER 可能为 TRUE），128 MB 是 VS 分配器的桶大小，不是规范要求。
  ⇒ 因此「只用一个块、排队复用」不是要改协议，而是**把 import 的寿命压到一次拷贝**：
  本帧拷贝提交完成（slot fence 到）就 `vkFreeMemory`/`vkDestroyBuffer` 并丢掉缓存条目，
  同时在 `reserveGPUMemory` 里申报（`VS_GPU_IMPORT_CHARGED_AGAIN=1` 时）。
  缓存上限应按「在飞 slot 数」量级（4–8），不是 32/64——每多留一块 128 MB，预算就多扣 128 MB。

## 4. 流水线形态：哪里可以慢，哪里必须重叠

允许的串行点（有明确理由）：

1. `ring_pop` 取帧（无数据可拷，必须等 VS 生产）。
2. CPU 等 VS `ready`（**不能**改成提交内 wait：解码器与我们在同一队列提交，
   我们的提交若排在解码器要等的那次之前，会互相等死 —— 见 `vf_vapoursynth_gpu.c:865-867` 的既有注释，
   这条结论要保留）。
3. 槽数用尽时的 `vkWaitForFences`（VO 消费慢，属背压）。

必须重叠、不许每帧同步的点：

- 帧图像的覆写等待要用**提交内 wait** 表达，不许 `vkWaitSemaphores` 在 CPU 上阻塞。
- `vf_vsgpu` 的上传暂存只等「上一提交的 timeline 值」（`wait_staging()`），而不是整队 idle。
- `cuMemcpy2DAsync` 走解码器 stream（`vf_vsgpu_cuda.c:376`）是正确范本。

**下一步（未做）**：`ready` 的 CPU 等待可以预取一帧（先 pop N+1 再提交 N），把 VS 计算与
本模块拷贝重叠；这是唯一还能再吃掉的串行开销。

## 5. 已知缺陷 → 不变量映射（2026-12-09 静态审查）

| 编号 | 位置 | 违反 | 症状 |
|---|---|---|---|
| D1 | `vf_vapoursynth_gpu.c:109-112`、`:880-884` | I5 | 偶发 device lost、提交乱序 |
| D2 | `:610-618`、`:833-835` | I2 | 长播崩溃、`VUID-...-05149` |
| D3 | `:842-849`、`:868-878` | I1 | 撕裂/半新半旧帧，间歇性截图不一致 |
| D4 | `:183-186` vs `:226` | I3 | 句柄线性增长，最终分配失败 |
| D5 | `:714/723/728/827-831` | I6 | VS 生产卡死 → 队列填满 → 丢帧/冻结 |
| D6 | `:745-761/797/817-824` | I4 | 4:4:4 / RGB 花屏（NV12 冒烟测不出） |
| D7 | `:899-925` | I7 | 退出/seek 偶发崩溃 |
| D12 | `:738-743` | I8 | 失败时命令缓冲状态不确定 |
| D11 | `vf_vapoursynth.c:306-333` → `vfgpu_frame` | I9 | 并发崩溃、帧号与画面错位 |
| D8 | `vsxexport.c:49-55`（ring 跨 core 不清理） | I6 | seek 后头几帧导入失效句柄 |
| D13 | `vf_vsgpu_cuda.c:160-173`、`:377-417` | I3/I6 | 句柄泄漏；失败后 slot 永久不可用 |
| D9 | `:187-188` `imports[64]` 只增不淘汰 | I3 | **实测必死**：720p 每 ~46 帧换一个 128 MB 导出分配，`frame 3091`（124 s）报 `import cache full (64 entries)` 后滤镜被禁用。**LRU-32 也不行**（`VS_GPU_IMPORT_CHARGED_AGAIN=1`，常驻即双计预算 → `rc=-2`/OOM）：2026-12-09 改为「import 寿命 = 引用它的那次提交」，条目按 slot 位归还，容量 `VFGPU_SLOTS*2` |
| D10 | `:700`、`:655` 5 s 超时 | — | 首帧编译 >5 s 直接判死（待改续等/重试） |
| D14 | `g->slot++ % VFGPU_SLOTS` 只做编号轮转 | I10 | ≥5 路并发时两个线程可能同时持有同一 slot（fence 等待不构成互斥） |
| D15 | `vsxexport.c:328-330` 重建时清空环形队列 | I6 | 被清掉的记录里的 NT 句柄无人关闭：`--loop-file=inf` 实测 55 s 内 +7489 句柄 |
| D16 | `vsxexport.c` `vsxGetFrame` 把 `export_ready` 放在平面循环里（每平面一次 `DuplicateHandle`），而记录只有一个 `readyHandle` | — | **已修（2026-12-09）**：nplanes=3 时每帧 `DuplicateHandle` 出 3 个副本，只有最后一个随记录被宿主 `CloseHandle`，前 2 个永久泄漏 = `DxgkSharedSyncObject` +2.0/帧（720p）。改为每帧只导出一次（平面 0 的 `readySemaphore`），循环内加 (sem,value) 一致性断言（命中 0）。修后 720p 120 s/3626 帧与 200 s/6026 帧句柄恒 38、总句柄 2779→2766 持平；320x240 同样平 |
| D17 | `vsxexport.c` 从不归还 `getExportableFrameFilter` take 的帧（`vsxFree` 把 `pending_free` 丢成 NULL） | I3/I12 | **已修**：take 路径探针 `take-nofree` 每 core 256 MB（2 块）vs `take-free-late` 128 MB（1 块）；修后 720p 600 s `unique_memId` 恒为 1、显存 1.33→1.47 GB 持平。释放用非阻塞 FIFO + `vkGetSemaphoreCounterValue` 判定，未发布 done 对的帧直接归还 |
| D18 | core teardown 不回收仍被 take 的帧（`VSVulkan4.h:426-427` 的「core 才收回」在销毁路径不成立） | I3 | **已修**：二分证明充要条件是「take 帧在 core 销毁前未归还」——`FREE_NOW`/`PLAIN_FRAME` 跑 60 次重建不崩，其余 34–36 次必崩（`nvoglv64.dll+0xb89019`），崩溃变体峰值 6.0 GB ≈ 35×128 MB。`vsxFree` 改用 `pf_release_teardown()`：`published==0` 直接还；counter 已推进直接还；取过但未确认等 500 ms 后还。修后 80/80 重建 ×2 无 WER、峰值 1.45 GB |
| D19 | `pf[VSX_PF_CAP=8]` 小于 segment 末尾 `npf`（实测 13–21） | I3 | 每个 segment 丢 5–7 个指针，仍钉住整块 128 MB/core；cap 提到 **32**，`overflow_total` 全程 0。另：`freeFrame` → `~VSPlaneData` → `waitPlaneHost` 会 `WaitSemaphore(..., UINT64_MAX)`（`vs-src/src/core/vscore.cpp:141`），对「宿主从没取过」的帧直接 free 必挂死，必须先 `vkSignalSemaphore` 补 signal 再 free |
| D20 | `vs-fg/src/vsgpu_cu.cpp` `Imports::clear()` 只 `cuDestroyExternalMemory()`，不 `cuMemFree(devPtr)` | I3 | **已修（2026-12-10）**：`cuda.h` 明确要求 `cuExternalMemoryGetMappedBuffer` 的返回指针必须 `cuMemFree`。不 free 时映射钉住整块外部内存（VS 分配器 128 MiB），而宿主侧 `vkFreeMemory` 照常执行、显存不回来 → mpv 每次 seek 恒漏 128 MiB（实测适配器 +125~190 MiB/seek，8 次 seek 2162→3222 MiB；`VFG_MEM_TRACE` 显示每代 `createStage` 空闲少 128、`destroyStage` 归还 0）。修后 `destroyStage` 每代 +128、10 代空闲稳在 8663~8673 MiB；20 次 0.6 s 暴力 seek 适配器 2154~2203 MiB 持平 |
| D21 | `vsxexport.c` `pf_release_teardown()` 只给「宿主从没 pop」的帧补 host signal；「pop 过但未确认」的帧直接 `freeFrame` | I3/I6 | **已修（2026-12-10）**：那类帧的 producer 对永不推进，`freeFrame` 在 `~VSPlaneData` 里按 `UINT64_MAX` 等 → mpv 永久冻结（`take frame seq=N not confirmed ... host_taken=1` 之后卡住，0.6 s 间隔 seek 必现）。现在 500 ms 有界等待后对**所有**未确认 seq 补 signal（唯一调用点 `vsxFree`，且宿主此前已 `vkDeviceWaitIdle`，不存在在飞 signal 撞值）；`VSX_NO_RECLAIM_SIGNAL=1` 保留旧行为。顺带修 `Kernels::unload()` 从不 `cuModuleUnload`（每代往复用上下文加一份 cubin 模块） |

ffmpeg 侧（`pr24316`）无高危；仅 3 条低危（`hwcontext_d3d11va.c:1493-1511` OOM 半完成、
`:503-507` EINVAL→ENOSYS 语义、`:313-318` mutex 提前初始化）与 1 条性能
（`hwcontext_vulkan.c:5830` 单暂存纹理使跨帧 GPU 拷贝串行）。

## 6. 验证

- **不许用编码模式验证 GPU 路径**（没有 VO，滤镜不运行）；用 `--vo=null` 只测解码/计时。
- 确定性取帧：`--start=1.0 --pause` + `test/shot_pause.lua`，plain / 滤镜版 PNG 逐字节比对
  （`66-zc-shot.sh`、`67-zc-shot4k.sh`）。
- 严格模式 `vsgpu=zero-copy=2` 证明没走回退；暂停时 slot 超时属正常。
- 本轮修复的针对性验证：
  1. 冒烟：`bash 74-mpv-gpu.sh`（320x240）。
  2. 真实片源：`bash 77-mpv-gpu-real.sh`，NV12 与 **YUV444P** 各一次（覆盖 D6）。
  3. 长播 5–10 分钟，取句柄总数（Process Explorer / `Get-Process | Select HandleCount`）
     前后差值应接近 0（覆盖 D4/D13）。
  4. seek 20 次后仍能继续播放（覆盖 D8）。
  5. 开 validation layer 跑一次短片段，看有无 layout / semaphore / queue 相关 VUID。
- 同一时间只跑一个 GPU 重负载；测试窗口用 `--focus-on=never --geometry=4000:3000 --no-border`，
  **不要** `--window-minimized=yes` 配 Vulkan。

## 7. 未决

- `imports[]` 溢出（D9）已改为「import 寿命 = 提交」的借用式回收（`slot_mask` + 该 slot fence 后 reap），见 §5；D10（首帧超时改续等）仍涉及「失败即终止」的行为变更，待用户决定。
- `ready` 预取一帧（§4 末）属性能改造，未做。
- `waitGPUFrame` 是否必需（跨两个 VkDevice 的可用性链）仍是规范灰区，需 A/B 验证。
- **D16 已修（2026-12-09，我方）**：根因是 `vsxexport.c` 在平面循环里逐平面 `export_ready`，记录只有一个 `readyHandle` 字段 → 每帧漏 nplanes-1 个 `DxgkSharedSyncObject`（720p 2.0/帧）。改成每帧一次 + 一致性断言后 720p 200 s 句柄恒 38。此前「已排除我方」的结论来自 `test/vk_sem_leak.c`（只测了 import/destroy 循环，没覆盖「复制后只关最后一个」这条路径）。
  另修宿主 `import_sem` 两条早退路径（`*sem` 已存在 / `vkCreateSemaphore` 失败）没关入参句柄的同源泄漏。
- **seek 崩溃（预存在）→ 已解**：根因是 take 帧在 core 销毁前未归还（D18），不是 VS/Vulkan 设备生命周期本身。
  修后 `--frames=1 --loop-file=inf` 80/80 重建 ×2 无 WER，`--length=200` 211 s 未崩；原 34–36 次必崩的
  `nvoglv64.dll+0xb89019` 不再出现。
- **队列外部同步不全（预存在）**：validation layer 报 `vkQueueSubmit2(): THREADING ERROR`，
  我们的 `vk_lock` 已生效（原子计数 overlap=0），重叠方是 libplacebo 自己的提交路径；
  `hwdec_vulkan.c:43` 装的是 `ra_vulkan` 的锁，libplacebo 不经过它。需在 VO 侧统一。
