# 根 AGENT.md 拆分瘦身（2026-12-15）

## 目标

根 `AGENT.md` 涨到 632 行 / 37KB（含测试套件详情、播放器说明、实测坑等长块），拆到 `docs\` 里，
根文件只留目录索引、硬约束与跨子项目的全局规则。

## 拆分结果

| 文件 | 内容 | 来源 |
| --- | --- | --- |
| `docs\dev-player.md` | 两份本地播放器（`dev\mpv\`、`vk-interop\dev\mpv-playkit-resident\`）的完整说明与关系对照 | 原根文件「开发用播放器」整节 |
| `docs\testing.md` | §1 概要（硬约束）、§2 测试环境、§3 测试套件（含 3.1 临时目录与测试统一化、3.2 套件详细内容）、§4 mpv + VapourSynth 实测坑 | 原根文件「测试环境」「测试套件」「临时目录…」「测试套件详细内容」「实测坑」五块 |

根 `AGENT.md`（403 行 / 23.7KB；再次拆分后 309 行 / 17.6KB）：

- 「开发用播放器」改为 3 条索引 + 指向 `docs\dev-player.md`。
- 「测试环境与测试套件」改为索引 + 两条硬约束（`test\suite` 唯一入口不另起套件；一次脚本放临时目录、
  `test\*.py` 只读留档、默认样片 `测试数据\test.mp4`）+ 环境速记。
- 删掉已迁出的四个长块（测试环境、套件、临时目录、详细内容、实测坑），保留「Python 环境与包管理（uv）」。
- 目录总览 `docs\` 行加了两个推荐入口（`docs\dev-player.md`、`docs\testing.md`）。

## 第二轮：Logging 拆分（同日）

- 原 `## Logging (global)` 113 行整体搬到 `docs\logging.md`（新增文件，保留全文含 registered tags、levels、frequency、sinks、frozen lines、vocabulary、审计 grep）。
- 根 `AGENT.md` 的 `## Logging (global)` 改为 `## Logging (global) — 摘要`：指向 `docs\logging.md` + 6 条硬约束（English ASCII、一行一事件+tag、error/warn+状态码、频率门控、sink、冻结 playkit 行、词表）。
- `vs-fg\docs\logging.md` 头部指针从「`AGENT.md` section Logging (global)」改为「`docs\logging.md`（AGENT.md 只留摘要），冲突以 `docs\logging.md` 为准」。
- 目录总览 `docs\` 行加上 `docs\logging.md`。

## 未变

- 「文案与术语」「Logging」「Release 规则」「发布流程」「邻近仓库」「工作目录与子项目（目录总览/记录与查记忆/
  构建入口速查/两份本地播放器/CPU vs GPU 路径对照）」「两条路径」「参数变更」「Python 环境与包管理」保持原位。
- `test\AGENT.md` 与 `test\suite\README.md` 仍指向根 `AGENT.md` 的相关条目（根里保留了索引与硬约束）。
