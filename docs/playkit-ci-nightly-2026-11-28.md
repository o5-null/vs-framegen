# PlayKit fork：CI 构建与每日滚动 release

日期：2026-11-28
仓库：`o5-null/mpv`（`mpv-player/mpv` 的 fork），工作流文件在 fork 的
`master` 上，本地对应 `E:\code\dlssg-vfi\mpv-src`。

## 结论先说

- fork 的 workflow **曾被 GitHub 整体停用**，原因是「fork 的 Actions 用量规模」
  （mpv 的 fork 数量极大，GitHub 对这类 fork 限流）。页面横幅：
  > Workflows are not currently being run on this fork due to the scale of
  > GitHub Actions usage. A repository maintainer can choose to re-enable these.
- 该状态在 REST API 里看不到：`actions/permissions` 一直返回
  `{"enabled": true, "allowed_actions": "all"}`；`POST /actions/enable`、
  `PUT /actions/permissions/enabled` 都是 404。**只能由仓库维护者在 Actions
  页面点横幅按钮重新启用**。
- 停用期间的表现：push 不触发任何 run、`gh workflow run` 返回
  `HTTP 422: Actions has been disabled for this repository`、
  `event=schedule` 计数长期为 0。启用后三个症状同时消失。

## 工作流改动（`mpv-src/.github/workflows/playkit-windows.yml`）

| 改动 | 说明 |
| --- | --- |
| `schedule: cron "0 6 * * *"` | 每天 06:00 UTC（14:00 北京）构建一次 |
| `workflow_dispatch.inputs.rolling` | 手动跑时可选发布滚动 release |
| Package 步骤追加 `cp` | 额外产出固定名 `dist/mpv-x86_64-playkit-nightly.zip` |
| 新步骤 `Refresh rolling release (daily)` | `github.event_name == 'schedule' \|\| inputs.rolling` 时用 `softprops/action-gh-release@v2` 更新固定 tag `playkit-nightly` |

固定的资产名很重要：`Resolve version` 默认用当天日期做版本号，若直接发布
`mpv-x86_64-playkit-2026.11.28.zip`，滚动 release 每天会多出一个 75MB 资产。
现在 tag 固定为 `playkit-nightly`（prerelease），资产业名固定，
`overwrite_files: true` 原地替换。

稳定版仍走 tag：push `playkit-*` tag 时由 `Create release (tag push only)`
步骤生成正式 release。

## 定时同步上游

`sync-upstream.yml`（每天 05:00 UTC）把 `mpv-player/mpv` 的上游 rebase 到
fork 的 `master`，`git push --force-with-lease`，然后显式
`gh workflow run playkit-windows.yml`。最后这一步不能省：用 `GITHUB_TOKEN`
推送产生的 push 事件**不会**再触发其它 workflow（GitHub 防止递归）。

它和每日 06:00 UTC 的滚动构建是两条独立的定时线；前者改了代码，后者负责
出包。若 fork 被再次停用，两条线都会静默失效 —— 这是本方案唯一的单点风险，
退路是改用非 fork 的公开仓库承接 CI（限制只针对 fork）。

## 验证记录（2026-11-28）

- 手动触发：`gh workflow run playkit-windows.yml -R o5-null/mpv --ref master -f rolling=true`
  → run `46106504893`，`build` job **3m46s 全绿**，14 个步骤无失败
  （`Create release (tag push only)` 按设计 skip）。
  唯一 annotation 是 Node 20 弃用提示（`actions/checkout@v4` 等被强制跑在 Node 24）。
- 滚动 release：`playkit-nightly` / `PlayKit nightly (rolling)` / `prerelease=true`，
  资产 `mpv-x86_64-playkit-nightly.zip` **74.6MB**，单资产。
- 构建源：该 run 的 `head_sha = c084b26`（`master`）。

## 本地与 fork 的关系

fork `master` 现为 `c084b26`，比旧的 `a67869b` 多 6 个 commit：

```
1541b45 vf_playkit: take BT.2020 output from the engine as YCbCr
468088e vf_playkit: pipeline the bridge across a ring of slots
8f58700 vf_playkit: match the video processor colour space to the frame parameters
659d269 vf_playkit: set video processor color space to match the frame parameters
aa03ade vf_playkit: keep generated frames' params identical to the source
d32be60 ci: refresh a single rolling nightly release every day
c084b26 ci: temporary schedule probe   <- 仅用于验证 cron，验证后删除
```

`c084b26`（`schedule-probe.yml`，每 20 分钟）是临时探针，确认 GitHub 的
schedule 真的会触发后应删除，避免长期占用队列。
