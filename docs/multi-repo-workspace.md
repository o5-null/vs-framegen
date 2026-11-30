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

- `k7sfunc` 里有 39 个被追踪的 `__pycache__/*.pyc` 在刷屏，见 issue #1。

## 本地 dashboard

```powershell
.\tools\repo.ps1 status                           # 6 个仓库一行一个：分支 / 领先落后 / 脏文件
.\tools\repo.ps1 fetch                            # 全部 fetch --all --prune
.\tools\repo.ps1 pull                             # 只拉自己的 4 个 fork，--ff-only，有分叉就停
.\tools\repo.ps1 log -Count 20                     # 每个仓库最近 20 条
.\tools\repo.ps1 each "git status --short"         # 在每个仓库里跑同一条命令
```

**这个脚本必须是 UTF-8 with BOM**：Windows PowerShell 5.1 按 ANSI 读无 BOM 的脚本，
中文注释会吃掉后面的引号导致语法错误（已实测踩过）。改脚本时别用只写 UTF-8 无 BOM 的编辑器保存。

另一个坑：所有脚本级变量在 `switch` 块里要用 `$script:` 前缀。`& script.ps1 -Command x`
这种调用形式下，函数体里的裸 `$Var` 走动态作用域，拿不到脚本变量，会是 `$null`。
