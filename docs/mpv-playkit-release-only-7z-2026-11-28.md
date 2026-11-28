# playkit：7z 压缩改为只在发 release 时执行（2026-11-28）

## 目标

`7z -mx=7` 固实压缩要十几分钟且吃满 CPU。此前 `build ci` / `build all` 每次装配都顺带出包，
日常改一行配置也要付这个代价。改为：日常构建只装配到 stage 校验，压缩与上传只在发版时做。

## 改动（mpv-playkit `6aa436c`）

| 位置 | 变化 |
| --- | --- |
| `build/__main__.py` | `ci` / `all` 去掉 `package.package_stage()` + `verify.check_archive()`，止于 `verify.check_stage()`；新增 `release` 子命令（`--name/--out-dir/--jobs`） |
| `.github/workflows/build.yml` | 删掉 7-Zip PATH、`pack`、逐包 `verify --pack`、`upload-artifact` 步骤；保留 fetch→assemble→smoke→verify→regress |
| `.github/workflows/release.yml` | 新增；手动 `workflow_dispatch`，跑 `python -m build release --jobs 1` 后 `gh release create` 上传 7z 与 sha256（tag 默认 `pre-<VERSION>-<短提交>`） |
| `docs/BUILD.md` | 「一次完整构建做了什么」与 CI 章节按新分工重写 |
| `docs/DECISIONS.md` | 新增 #45 |
| `AGENTS.md` | 常用命令表更新 |

## 行为

- `build ci`：fetch → assemble → smoke → regress → verify，**不产生归档**。
- `build all`：同上但跳过 fetch。
- `build release`：装配 → smoke → 校验 stage → 逐档位包压缩 → `verify.check_full_pack_archive`。
- `build pack`：保留为"只压缩已有 stage"的调试入口。

## 验证

`python -m build ci` 全流程通过（exit 0，末行 `CI 复现通过（stage 已校验；出包请用 python -m build release）`）；
`repos/dist` 下最新 7z 仍是 13:30/13:33 生成的 e2315c5 两包，确认 ci 没有写新归档。
`python -m build release --help` 参数正常。

## 备注

- CI 现在不保留任何归档产物；要从 Actions 拿包必须走 release 工作流。
- `release.yml` 需要 `contents: write`，用 `GITHUB_TOKEN` 建 release；未在本机实际跑过该工作流。
- 本次未 push，只做了本地提交。
