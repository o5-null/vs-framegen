# 多仓库工作区与计划入口

本仓库主仓库是 `vs-framegen`（GitHub: `o5-null/vs-framegen`），根目录下还有 6 个**独立 git 仓库**
（各自有自己的 `.git` 与 remote），主仓库的 `.gitignore` 把它们挡在外面，所以主仓库 push
不会带上它们。

## 六个子仓库

| 目录 | remote | 性质 | 本地改动 |
|---|---|---|---|
| `k7sfunc` | `o5-null/K7sfunc`（fork hooke007/mpv_PlayKit） | 自己维护 | 有，见 issue #1 |
| `mpv-playkit` | `o5-null/mpv-playkit-pre`（upstream hooke007） | 自己维护 | — |
| `vsaji` | `o5-null/vsaji` | 自己维护 | — |
| `k7sfunc-wiki` | `o5-null/K7sfunc.wiki` | 自己维护 | — |
| `mpv-src` | `mpv-player/mpv`（fork `o5-null/mpv`） | 只读参考 | 干净 |
| `ngxsdk` | `NVIDIA/DLSS` | 只读参考 | 干净 |

`k7sfunc-wiki-pages`、`vs-framegen-wiki-pages` 是静态页输出，**不是仓库**。

## 三层各管什么

| 层 | 位置 | 管什么 | 不该放什么 |
|---|---|---|---|
| 任务 | GitHub Projects #4 <https://github.com/users/o5-null/projects/4> | 要做什么、做到哪、跨哪个仓库、优先级 | 长方案、实测数据 |
| 意向 | `docs/ROADMAP.md` | 下一步要动什么、先后、阻塞点 | 逐条任务状态 |
| 现状 | `AGENT.md` | 目录职责、Release 规则、构建与环境硬约束 | 会变的计划 |

`docs/ROADMAP.md` 的每条会链到 Projects 里的 issue；`docs/<feature>-<日期>.md` 是方案与实测的落点，
issue 描述里链过去而不是复制。

## 为什么要这么分

`AGENT.md` 是给 agent 的稳定约束——它一变，历史提交里的构建说明就跟着失效。
计划和意向会反复变，混进 `AGENT.md` 会让它失去可信度。所以「现状」留在 `AGENT.md`，
「下一步做什么」去 Projects，中间夹一层 `ROADMAP.md` 做可读的总览。

## 跨仓库改动怎么提

同一个功能要同时改主仓库和子仓库时，**分别提交到各自的仓库**，不要试图用主仓库带上去：

```powershell
git -C .              commit -am "vs-dlssg: ..."
git -C k7sfunc        commit -am "k7sfunc: ..."
git -C mpv-playkit    commit -am "mpv-playkit: ..."
```

`mpv-playkit` 按 commit 钉 k7sfunc 的版本，所以**先提交 k7sfunc 并 push，再更新 mpv-playkit 的锁定**，
否则别人 assemble 出来的包会指向不存在的 commit。

## 已知遗留

- `tools/repo.ps1`（一键看 6 个仓库状态）还没写，见 issue #2。
- `k7sfunc` 里有 39 个被追踪的 `__pycache__/*.pyc` 在刷屏，见 issue #1。
