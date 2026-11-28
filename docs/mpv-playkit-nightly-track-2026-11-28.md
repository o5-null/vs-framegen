# mpv 主体改为跟随 playkit-nightly（2026-11-28）

## 目标

用户要求两件事：

1. "拉取最新的 mpv 构建，mpv 已经启用了 cl，从那里拉"；
2. "始终使用 `https://github.com/o5-null/mpv/releases/tag/playkit-nightly`"。

即交付包里的播放器本体不再固定在 `playkit-2026.11.23-2`，而是跟随上游每天刷新的
rolling release 资产。

## 上游事实

`o5-null/mpv` 只有两个 release tag：

| tag | 资产 | 说明 |
| --- | --- | --- |
| `playkit-nightly` | `mpv-x86_64-playkit-nightly.zip` | 每天 06:00 UTC 刷新同一个资产名 |
| `playkit-2026.11.23` / `-2` | 对应日期资产 | 固定版本 |

本次拉到的 nightly（2026-11-28T04:16Z）：

- `mpv v0.42.0-dev-gc084b26a7-dirty`，built on Nov 28 2026 04:15:51
- libplacebo v7.387.0，FFmpeg 9.1（libavcodec 63.24.100 / libavformat 63.16.100）
- `--vf=help` 含 `vapoursynth` 与 `playkit  PlayKit frame multiplier (D3D11 zero-copy DLSS-G)`
- 78,276,538 B，sha256 `f4918a5e545d7ee1ee15e6e5097398ab743146869377c93bc484eeb0083ba5f0`

## 实现：lock 的 track 条目

固定 sha256 与"每天刷新的资产"天然冲突，所以给 `sources.lock.json` 加了 `track` 语义：

```json
"mpv": {
  "version": "2026.11.28-gc084b26",
  "url": "https://github.com/o5-null/mpv/releases/download/playkit-nightly/mpv-x86_64-playkit-nightly.zip",
  "pinned_at": "…",
  "track": true
}
```

改动点（`mpv-playkit`，提交 `e2315c5`）：

| 文件 | 改动 |
| --- | --- |
| `build/fetch.py` | track 组件走 `<缓存根>/_track/<文件名>`；`_download_tracked()` 用 `.meta.json` 里的 ETag / Last-Modified 发条件请求，304 即未变；下载完成后先比 sha256，相同就不替换文件；`comp["sha256"]` 回填本次实际值 |
| `build/fetch.py` | 下载临时文件名加进程号 `<名字>.<pid>.part`，修掉并行装配两个档位包时抢同一个 `.part` 的 `WinError 32` |
| `build/pin.py` | 新增 `--track`，只写 version/url/pinned_at/track；`--list` 显示"（跟随）" |
| `build/common.py` | `track` 条目跳过 `sha256` 必填校验；`comp["sha256"]` 允许为空 |
| `build/assemble.py` | `BUILD_INFO.json` 记本次实际 sha256，并加 `"tracked": true` |
| `docs/BUILD.md` | 新增"跟随上游的组件（track）"一节 |
| `docs/DECISIONS.md` | #44 |
| `AGENTS.md` | `sources.lock.json` 一行补充 track 语义 |

实测 `python -m build fetch` 两次：第一次落 `_track/mpv-x86_64-playkit-nightly.zip`；
第二次命中条件下载，GitHub 对 release 资产仍返回完整 200，但哈希相同、未替换文件，
`.meta.json` 为：

```json
{"etag":"\"0x8DF4D066FEC377E\"","last_modified":"Sat, 28 Nov 2026 04:16:55 GMT",
 "sha256":"f4918a5e545d7ee1ee15e6e5097398ab743146869377c93bc484eeb0083ba5f0","size":78276538}
```

## 构建与验证

- `python -m build pack --name vsdlssg --jobs 1` → 成功，`verify` 全量档校验通过：
  `mpv-playkit-pre-2026.11.28-92c851f-windows-x64-vsdlssg.7z`，347.4 MB，
  sha256 `9fe9d4dc20a5796a588a245f2798f2159d55581ec2400a3e3b7d1be39c24e081`（stage 947.1 MB）。
- 更早一次并行 `build pack` 中 vs-aji 成功（453.2 MB，sha256 `1a3bc4ea…`），
  vsdlssg 因上面那个 `.part` 竞争失败 —— 两个问题都已修。
- k7sfunc 侧沿用已推送的 `ee8d107`（`1.9.0+pre.13`，含插件签名探测与
  duplicate_threshold 过滤），lock 指向该 commit。

## 注意

- track 组件让 `lock_digest` 不再唯一对应产物字节：同一天两次装配可能拿到不同提交
  （上游每天 06:00 UTC 刷新）。要复现某次发布，把 mpv 改回固定 sha256 或换成带日期的资产。
- 归档里的 `BUILD_INFO.json` 记的是实际解包用的 sha256，排查时以它为准，不看 lock。
