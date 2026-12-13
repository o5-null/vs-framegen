# mpv 拖动进度条显存泄漏：根因与修复（2026-12-14）

## 结论

修复点不在 mpv 的 `vfgpu_destroy`，也不在 CUDA 导入/导出，而在 **VapourSynth core 的生命周期**：

Python 脚本环境销毁后，仍有 VideoNode 停在 `refs==1 && consumers==0`。这一份引用无人释放 →
对应的 filter 实例永不析构 → `numFilterInstances` 不归零 → `VSCore` 永不析构 →
该代的 `VkDevice` 与 VS 分配器（每 seek 各一份）永远留在进程里。
mpv 侧看到的 `teardown: VS input filter still alive after freeScript (cached graph); forcing cleanup`
就是这一状态的症状。

## 证据链

1. `[vs] unload done: in_node_active=1 infiltFree=0 core=0` —— `infiltFree`（Input 实例的 free 回调）从未被调用。
2. `VS_REF_HOW=1` 打印的引用账：末态 `'{{SECRET_r8dxgdqa}}' refs=1 consumers=0 deps=1`，无人再持有。
3. `VS_FREE_TRACE` + `[vsdump]`：`clearOutputs` 之后 `AssumeFPS refs=1 consumers=0`；脚本 globals 销毁后只剩 3 个开缓存的节点，其中 1 个是孤儿。
4. `[py] wrap node=` 14 个 / `[py] dealloc node=` 14 个逐地址配平 → Python 侧没有泄漏引用。
5. 每代两个孤儿固定为 `vsgpucopy.Cadence` 与 `vsgpucopy.Scene`（引擎链上的两个分析节点）。

## 代码改动

| 文件 | 改动 |
| --- | --- |
| `vs-src/src/core/vscore.h` | `VSCore` 增加 `std::set<VSNode *> allNodes` 注册表与 `int reapOrphans()`；`VSNode` 两个构造函数登记、析构注销 |
| `vs-src/src/core/vscore.cpp` | `reapOrphans()`：循环回收 `refcount==1 && consumers.empty()` 的节点，打印 `[vsreap] '%s' %p`，上限 10000；`VSCore::freeCore()` 在 `threadPool->waitForDone()` 之后、`sweepExecPools()` 之前调用它（回收会释放帧，随后的 sweep 才看得到） |
| `vs-src/src/cython/vapoursynth.pyx` | 退休表 `_RETIRED_CORES`：freeScript 时把 core 摘下，下一个 freeScript 开头 `funcs.freeCore()`；`_vpy4_clearOutputs_impl` 只断脚本侧引用（v2 的「addNodeRef 钉图 + 逆序 freeNode」方案在 seek 后会二次释放崩溃，默认关闭） |
| `mpv-src/video/filter/vf_vapoursynth.c` | `setMaxCacheSize(1 << 14)`（0 会导致下一次 reinit 卡在 `initializing...`）；删掉 freeScript 后对 `p->in_node` 的悬垂 freeNode，改为只警告；新增 `infiltFree` / `unload done` trace |

**为什么回收放在 `freeCore()` 而不是 `clearCoreCaches()`**：`clearCoreCaches` 由 mpv 在 `drv_vss_unload` 早期调用，
此时 Python 包装仍持有节点，按「refs==1 且无消费者」判定会误杀脚本仍在引用的节点（脚本 globals 还没销毁）。
退休表的 `freeCore` 发生在脚本环境销毁之后，是唯一安全时机。

## 复测数据（`test/seekleak.ps1`，`results/long720p.mkv` 320 s，VFG 链 `MEMC_VFG_NV.vpy`）

| 项目 | 修前 | 修后（20 seek） |
| --- | --- | --- |
| `unload done: in_node_active=0` | 0 | 21 |
| `[vsreap] freed N orphan node(s)` | — | 21（每次 2 个） |
| device created / deleted | 11 / 0 | 21 / 21 |
| `still alive after freeScript` | 每次 seek | 0 |
| nvidia-smi 驻留显存 | 每 seek 一阶 | 1962 → 3591 MiB，无逐 seek 台阶 |

最小链 `_seekleak_gpu.vpy` 同样 4/4 配平、`infiltFree=1`。

## 已知残留与非问题

- **进程级 DedicatedUsage 计数器仍线性上涨**（引擎链约 1 GB/s，20 seek 后 49 GB），但：
  - nvidia-smi 驻留显存平稳（≤3.6 GB）；
  - `Get-Process mpv` 的 private/working set 平稳（1.76 GB / 0.92 GB），20 s 内只涨约 5 MiB/2 s；
  - 进程退出后系统总 adapter dedicated 回落到 1.9 GB。

  判定为 WDDM 的提交量统计（含被驱逐/惰性回收的分配），不是真实占用。若后续需要，再单独查 `vsgpu_pilot`/`vvfg` 的 CUDA 侧异步池。
- DLSS-G 链（`MEMC_DLSSG_NV.vpy`）无法用 CLI `--vf` 验证：该路径绕过 Lua 的 `publish_host_device()`，显卡 LUID 不匹配会以 `NGX 0xbad00002` 失败。要用 Lua 应用 vf 的方式复验。
- `vs-src` 在 `vk-interop/.gitignore` 中，上述 VS 侧改动以本文件为准（另行生成 patch 时以 R82.tar.gz 为基线）。
