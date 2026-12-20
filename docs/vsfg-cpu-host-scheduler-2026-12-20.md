# vs-fg CPU 路径接入公共 HostScheduler（2026-12-20）

主题：把各引擎各自的「延迟提交 / 预取 / 多缓冲 / 回读」逻辑收口到 `vs-fg/src/common/cpu_schedule.h` 的
`fg::HostScheduler` + `fg::HostSession` 两槽环（`kHostSlots=2`），引擎只实现五个钩子：
`hostPreparePair` / `hostSubmit` / `hostWait` / `hostUnpack` / `hostDrain`。

## 提交（本地，未 push）

| 提交 | 引擎 | 要点 |
| --- | --- | --- |
| `44eef72` | lsfg（vlsfg） | 引入公共 `HostScheduler` / 异步槽环，首个接入方 |
| `5af234b` | vfg（vvfg） | 单 lane CPU 批处理路径接入；`lanes>1` 与 `VFG_BATCH=0` 保留原路径。1080p multi=4 逐帧 md5 与直连/`lanes=2` 一致；稳态 multi=4 3.31 ms vs 直连 5.51 ms（约 −25%/−28%） |
| `6e46614` | flyhigh | `flyhigh_session.cpp` 五钩子 + 两槽 `outSlots[2]/rgbaOut[2]`；R74 multi=2/3/4/7、整片 3759 帧 exit 0，multi=3 15.1 ms/输出帧持平 |
| `fe9c906` | ngx（vdlssg/vxessfg） | `generate()` 仅剩校验+仿射+YUV+`scheduler.run()`，删约 260 行旧内联槽位/预取；reset pass 的 `resetSlot` 时间戳在复用前先 `resolveSlot` 取走；`VDLSSG_ASYNC=0`、SR 激活时退回同步；multi=2/3/4 md5 与基线逐帧一致，性能持平（回读带宽瓶颈） |
| `a4ae761` | anr（vanr） | 保留 `nr_fg` 整批语义：`hostSubmit(mfIndex==1)` 用 `runPassBatchAsync` 一条 command list 提交整批，后续 index 为批次成员不触 GPU，`hostWait` 首次等一次并 map 分段，`hostUnpack` 按段解码；单帧/YUV 每提交一次 `runPassAsync`；rgb multi=2..6、yuv 2/3、零场、乱序 seek 全与基线 md5 一致 |
| `f10a937` | fsr4（vfsr4） | `generate()` 保留 multi=2 校验与同对重复读回，`feed()` + `feedAsync()`；未改 `fsr4_vk.cpp`（上限 2x，`mfCount=1` 永不触发预取，桥为单 out 纹理 + 同步 fence），收益是统一边界与生命周期，12 帧耗时噪声内持平 |

## 各引擎接入时踩过的坑 / 约束

- **NGX**：两槽环下预取必复用 reset pass 的槽，`beginSlot()` 会重置该槽时间戳查询回读，必须在复用前
  `resolveSlot(resetSlot)` 把 reset 计时取走；`HostRequest` 不带运动矢量，`prevMv/curMv` 经
  `hookPrevMv/hookCurMv` 在 `scheduler.run()` 期间传递。
- **ANR**：`runPassBatchAsync` 必须回写 `batch.stride` / `batch.count`，否则 `hostWait` 的 `assign`
  长度算成 0、`hostUnpack` 越界（曾致 `0xC0000005`）；`hostDrain` 清在飞批与 pair 缓存，但不清
  `pushedFrames`。
- **生命周期统一**：`shutdown()` / `resetHistory()` / `newStream()` 均先 `scheduler.reset(*this)` 再
  释放；计时口径由调度器覆盖（`uploadMs`=prepare 墙钟、`evaluateMs`=eval0→wait1 墙钟、`readbackMs`、
  `wallMs`），与旧「pass 时间戳之和」口径不同，详见 `vs-fg/docs/engines.md`。
- **构建目录**：`cmake -S vs-fg/src -B vs-fg/obj/ninja-<engine> -G Ninja` 传 `VS_R82_INCLUDE` 等路径
  必须用绝对路径，相对路径会让 GPU 驻留分支被静默跳过（CPU-only DLL 也能编过但尺寸明显偏小）。
- **测试宿主**：偶发进程退出 `0xC0000005`（0x40000015）在基线 DLL 上同样出现，与改动无关。
- **测试脚本**：`vs-fg/test/vfg_multi_check.py` 的 `proxy_dir=PKG/vfg` 应为 `PKG/bin/vfg`（旧 bug 未改）。

## 未做 / 后续

- FSR4 的 staging 双缓冲异步上传/下载（需扩 `fsr4_vk.cpp` 为异步 fence + 双 staging 或双 out 纹理）：
  收益最低，暂缓。
- FlyHigh 未做 R82 核对照（R74 已覆盖）。NGX 的 `generateTextures`/`generateTexturesMulti`（共享纹理
  批量路径）与 GPU 驻留 `residentRun` 未走调度器，仍直接用 `runPass`。
