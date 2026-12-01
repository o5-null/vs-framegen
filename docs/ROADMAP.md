# 路线图 / 未来功能计划

本文件是 **意向层**：想做什么、先后顺序、跨哪几个仓库。具体方案、取舍、实测数据写在
`docs/<feature>-<日期>.md`，任务跟踪在 GitHub Projects。

- 任务看板（跨 4 个仓库，状态/优先级/范围）：<https://github.com/users/o5-null/projects/4>
- 现状约束（目录职责、Release 规则、构建与环境要求）：`AGENT.md`
- 已做过的实测与设计记录：`docs/` 下按日期命名的条目

## 怎么用这份文件

1. **只有"下一个季度要动"的事情进这里**。远处想法建 issue 挂 P3，不占本文件的篇幅。
2. 每条一句话 + 涉及仓库 + 阻塞点。定下来要做，就在 Projects 建 issue 并在此处链接。
3. 做完的条目移到文末「已完成」，保留一行结论与文档链接，不删（避免重复讨论）。
4. 跨仓库的条目必须写清 **主仓库 / 引擎插件 / k7sfunc / mpv-playkit / vsaji** 各自要改什么——
   否则后代 agent 会以为只改一处就够。

---

## 进行中

### R1. 多仓库统一管理与计划入口 — 已完成
- 涉及：全仓库
- 结果：GitHub Projects #4 挂了 4 个仓库（带「优先级 / 范围」字段）；`tools/repo.ps1` 支持
  `status / fetch / pull / log / each`，PS 5.1 与 7 都验过；三层分工写在 `docs/multi-repo-workspace.md`。

### R2. k7sfunc 工作树整理
- 涉及：`k7sfunc`
- 问题：39 个未提交改动，绝大多数是 `src/k7sfunc/__pycache__/*.pyc`——被追踪的缓存文件在刷屏。
- 计划：把 `__pycache__` 从索引里摘掉并补 `.gitignore`，剩下的真实改动单独提交。

---

## 待排期

### P1-1. VFG（NVIDIA VFG）在 mpv 里的常驻 context 复用
- 涉及：主仓库 `vs-dlssg/src`、k7sfunc 的 `MEMC_*.vpy`
- 现状：VFG 每中间帧建一条 context，4K 耗时几乎不随分辨率涨（22.63 ms/pair），但小分辨率仍偏慢。
- 想验证：跨帧复用 context 是否还能守住 4K 优势。

### P1-2. 多引擎同进程并存
- 涉及：主仓库 `vs-dlssg/src`
- 阻塞：NGX 每进程只能初始化一次；`vdlssg` + `vxessfg` 同时加载会让第二个失败。
- 想验证：代理层做 NGX 单例转发（把多次 init 收敛到一次），可行性见 `docs/mfg-unlocker-proxy-feasibility.md`。

### P2-1. 8K 输入路径
- 涉及：主仓库 `vs-dlssg/src`、`bench/`
- 现状：基准最高 4K；8K 下 DLL 内显存/描述符分配是否成立未知。
- 前置：先补齐 8K 素材与 GT 中间帧（现在 `测试数据/` 只有到 4K）。

### P2-2. 帧生成质量回归套件
- 涉及：主仓库 `bench/`、`test/`
- 现状：`bench/` 是一次性快照式的八引擎对比；没有"改一版源码 → 跑质量回归"的固定 CI 入口。
- 想法：把 VMAF/锐度口径固化成一个跑完出对错的脚本，改动 `frame_gen.cpp` 前后能直接比。

### P2-3. k7sfunc 的帧生成参数持久化
- 涉及：`k7sfunc`（`k7f_*.lua` + `script-opts/*.conf`）、主仓库 `docs/mpv-osd-vpy-params.md`
- 现状：OSD 调参是运行时状态，换片或重启后是否保留要看前端脚本实现，目前没有明确约定。

---

## 已完成

| 条目 | 结论 | 文档 |
|---|---|---|
| 八引擎横向基准（吞吐 + 1080p VMAF） | DLSS-G 最快最软、VFG 4K 反超、RIFE 质量最好 | `docs/benchmark.md`、`bench/results/report.md` |
| sm86 上跑通 DLSS-G / XeSS-FG | 通过代理 / IAT 钩子，官方不支持的显卡可用 | `docs/dlssg-on-3080-spike.md` |
| `frame_gen.cpp` 拆分为 `fg_*` 模块 | 单文件过大已拆 | `docs/frame-gen-split-2026-11-30.md` |
| vdlssg DLSS 超分（`sr` / `sr_order`）跑通 + 真实运动矢量 + 仅超分 `multi=1` | 共设备零拷贝、`srSrcWidth/Height` 区分源与目标、`mv` 进 `pInMotionVectors` 且两会话各上传各的场、`multi=1` 纯超分补上 view 通路两侧 GPU copy | `vs-dlssg/docs/sr-integration-2026-12-01.md`、`vs-dlssg/docs/vdlssg-plugin.md` |
| mpv-playkit 统一产物与共享缓存 | 子仓库共用 `repos/dist` 与 `repos/.cache` | `AGENT.md`「统一产物与共享缓存」 |
| 本地多仓库 dashboard | `tools/repo.ps1`：status / fetch / pull / log / each，PS 5.1 与 7 都验过 | `docs/multi-repo-workspace.md` |

---

## 任务清单在哪

上面这些条目是**意向**；具体执行与状态在 GitHub Projects #4。当前登记的 issue：

| issue | 内容 | 优先级 |
|---|---|---|
| #4 | vsfg: 错误处理与正常路径的控制台输出 | P0 |
| #8 | 修复 HDR 工作异常 | P0 |
| #6 | vsfg: 超分辨率（SR）实现与 LDR 输入族阻塞 | P1 |
| #5 | vsfg: ANR 插帧完善（质量对齐 + multi 上限 + 切镜） | P1 |
| #3 | 调试器：VS 滤镜 / 原生滤镜行为分析 | P1 |
| #7 | 迁移更多引擎到原生滤镜 | P2 |
| #1 | k7sfunc: 把 `__pycache__` 从索引中摘掉 | P2 |
| #2 | 本地多仓库 dashboard（已完成：`tools/repo.ps1`） | Done |

依赖关系：**#8（HDR）是 #6（SR）的前置**——backend 的 SR 内核路由只覆盖 HDR 族，
HDR 不通则 SR 无路可走。#3（调试器）依赖 #4（结构化日志）先落地。
