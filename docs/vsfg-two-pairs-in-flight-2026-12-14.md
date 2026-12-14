# 驻留插帧路径：能否让两对在飞（去掉 generateDevice 末尾的 tween join）

日期 2026-12-14 · 结论：**不动手**。两对在飞不是"把 join 挪到事件上"就能拿到的东西，它要第二个 nvVFX effect，
属于引擎并发提交，且显存预留的记账在 `vfg_gpu.cpp`（越界）。下面是判断依据、可做的零显存改良和风险清单。

现状基线：`0edf19b`（`4aa85d8` 源帧转 RGBA 缓存 + `0edf19b` 导入按 fence 归还）。

## 1. 末尾那道 join 现在保护什么

位置 `vs-fg/src/vfg_session.cpp:583-600`（`tweenDevice`）：先按 `count` 个 `FrameIndex` 把 `NvVFX_Run`
一口气排到 lane 的流上，然后 `cuStreamSynchronize(l.stream)`。这一等同时承担六件事：

1. **`dst[i]` 的内容**。消费方是滤镜里的 `fromDstSlot`（`vfg_gpu.cpp:655-691`），它在 **`stage.stream`**
   上读 `session->deviceDstSlot(slot)` 这个裸设备指针。两条流同 context、无任何 event 关系，今天完全靠
   这次 join 保证"内核读之前模型已写完"。
2. **下一个 pair 的 `SrcImage0/1` 重绑**。`vfg_session.cpp:295-300` 写明 SDK 判断"新一对"的依据是源图重绑，
   而 `:571-578` 每对都重绑。重绑是主机侧的 NVF 调用，若旧一对的 run 还在队列里，SDK 在执行时读绑定就会
   **用新一对的源算出旧一对的帧**。
3. **`shared[0/1]` 源面的重写**。滤镜的 `convertSourceCached` 用 `yuvToRgba` 往这两块上写（`stage.stream`），
   在飞 run 正在读它们 → 同样错帧。
4. **`l.dst[i]` / `l.imgDst[i]` 的复用**。只有 8 个槽，下一对直接从 `dst[0]` 开始写，覆盖前一对的输出。
5. **簿记复位**：`:601-604` 把 `sharedIndex[0/1]=-1`、`batchPair=-1`、`pairCount=0`，前提是没有在飞工作。
6. **析构前提**：`~Impl`（`:356-361`）先 `cuStreamSynchronize` 再 `cuStreamDestroy`/`cuMemFree`，它依赖
   这条流上的工作在调用它之前已经被排空过一次。

所以 join 不是"多余的串行"，它是**一条流 + 一套表面 + 一个 effect** 这个设计下唯一可用的所有权交接点。

## 2. 两对在飞要复制什么

| 资源 | 现在 | 两对在飞 | 说明 |
|---|---|---|---|
| `CUcontext` | 1 | **共享 1** | 同 context 才允许跨流 event 关系 |
| `CUstream` | 1 | **可共享 1** | 两对都在同一条流上排队，GPU 天然背靠背，真正的"并发"就是 GPU 自己流水 |
| `void* effect` | 1 | **必须 2** | 一个 effect 只有一组 `SrcImage0/1` 绑定；重绑是执行期语义（见 1.2），所以第二对没有地方挂 |
| `dst[8]` | 8×frameBytes | **2 套，各按 count 缩容** | 4K 8bit：frameBytes=25 067 520 B=23.9 MiB；m5 只用 4 槽 |
| `shared[2]` | 2×frameBytes | **2 套** | 源面属于"这一对"的绑定 |
| `packed` / `batchHost` | 主机 pinned | 不用加 | 不是显存 |
| `stage` 的 RGBA 槽、导入 | 已有 | 不变 | 消费侧不需要按对翻倍，因为每个输出帧拷完就发布 |

**帧号 → 槽 的映射**（`vfg_gpu_filter.cpp:379-404`）：输出帧 `n` → `srcA=n/mult`、`slot=n%mult`，
组键是 `(pairA, run)`，现在只记在 `stage->cadenceG/cadenceK` 这一个槽里——键一变就重跑引擎。
两对在飞时组键必须改成"环形 2 槽 + generation"，且每槽带一个**消费完成事件**（在 `stage.stream` 上、
最后一次 `fromDstSlot` 之后 `cuEventRecord`），重绑前对该事件 `cuStreamWaitEvent`，否则 VS 乱序请求
（审计里见过 34 先于 33）会让 A 组的拷贝读到 B 组的 `dst`。

**最坏显存增量**（3840×1632，8bit RGBA，m5）：第二套 `dst[4]`=95.6 MiB + `shared[2]`=47.8 MiB
≈ **143 MiB**；不缩容按 8 槽算则是 239 MiB。**再加**第二个 effect 自己的内部工作区（TensorRT 引擎/
中间缓冲，未测，未知）。主机侧零增长。

## 3. 为什么停

1. **需要第二个 nvVFX effect = 引擎并发提交**。这是本任务写明的停止条件："nvVFX 的 feature 是否可并发
   submit"。一个 effect 无法持有两套源绑定（1.2），所以要么两个 effect（未验证 SDK 是否允许同 context
   多 effect、工作区多大、`NvVFX_Run` 是否可重入排队），要么就做不成"两对"。
2. **显存记账越界**。session 的 lane 分配（现在 ~250 MiB，翻倍 +143~250 MiB）**不在** `stage.reservation`
   里——预留只统计 stage 自己的槽（`vfg_gpu.cpp:204-205, 372`）。要如实记账就得改 `vfg_gpu.cpp`，不在
   允许改动的文件集内。
3. **契约要改两处**：`vfg_session.h:48-50` 明确写着 `generateDevice` "returns after the stream has finished,
   so the outputs are readable right away"，非驻留 bridge 依赖这条语义（`vsgpu_pilot.cpp` 侧也这么用），
   必须"旧语义保留 + 新增非阻塞入口"，等于两套路径。

顺带一个量级判断（来自 `_s1.._s6` 的 VFG_TIMING）：每组 4 个 in-between 的 tween 中位 **53.9–54.5 ms**
（冷启动 68–74），占滤镜主机时间 **56–65%**；组内非模型的主机工作约 **30 ms/组**（5 个输出帧）。
也就是说：即使两对完美流水，GPU 侧的 54 ms 一分不少，能重叠的只有那 ~30 ms/组；
按输出帧摊薄的理论上限约 **≤6 ms/帧**，而且要在主机真的能推进到下一组时才吃得到。

## 4. 便宜且合规的改良（方案 B，零显存、不动引擎）

`done[8]` 事件**已经存在**（`vfg_session.cpp:307, 522`，CPU batch 路径在 `:730/:791` 就是这么用的），
device 路径却退化成"全部排完再整条流同步"。可做的最小改动：

1. `tweenDevice` 每排一个 run 后 `cuEventRecord(done[i], l.stream)`，删掉末尾的 join；
2. `vfg_session.h` 加 `unsigned long long deviceDstEvent(int index) const`；
3. `fromDstSlot` 在 `stage.stream` 上先 `cuStreamWaitEvent(stage.stream, event)`（同 context，合法）；
4. 真正的 join 推迟到**下一个 pair 重绑之前**（`cuEventSynchronize(done[count-1])`），即 join 从"排完立刻等"
   变成"下次重绑前等"——中间隔着的正是 4 次发布和下一组的导入/转换/measure。

收益上限：把方案 B 吃满也只能重叠"下一次重绑前的那段主机工作"，量级 1–3 ms/组（<1 ms/帧）；
但它为方案 A 打好事件基础，且不碰引擎、不加显存、不改对外契约。

## 5. 风险清单（A 方案若推进）

1. SDK 是否允许同 context 两个 effect；工作区显存未知（可能几百 MiB）。
2. 两 effect 同一条流的排队顺序是否保证"先到的 run 先执行"（今天靠单 effect 天然串行）。
3. 重绑/共享源面的执行期语义：任何主机侧提前 rebind 都错帧，事件的等待必须放在 rebind 前而不是 run 前。
4. 显存预留契约（`stage.reservation`）要覆盖 session 的第二套表面，否则与"GPU 全驻留 + 预留"的设计冲突。
5. seek/重排：ring 必须带 generation，`cadenceG/cadenceK` 单槽语义要一并改，且要在 discontinuity 时
   清空在飞请求（记录的事件全部 `cuEventSynchronize` 后销毁）。
6. VS 乱序请求下"输出帧号 ↔ ring 槽"的对应必须按组键而不是按提交奇偶。
7. 非驻留 bridge 的"返回即可读"契约必须原样保留。
8. 错误路径：run 失败时 ring 里残留事件/在飞工作，靠 `~Impl` 的 `cuStreamSynchronize` 兜底。

## 6. 若要推进，先做 30 分钟判别实验

单文件探针（不进仓库源码）：同一 context 建两个 effect，交替用两组源图 + 各自 `dst`，同一条流上背靠背
提交，最后对比"逐字节：双 effect 流水输出 vs 单 effect 串行输出"，并 `cuMemGetInfo` 记录第二个 effect
的显存增量。三项都通过（逐位相同、增量 ≤200 MiB、SDK 不报错）才谈 A 方案；否则维持现状 + 只做方案 B。
