# 打包回归测试 test_85 与 11.28 补帧回归

2026-11-28

## 起因

2026.11.28 的 release 里，`dlssg / xessfg / vfg / fsr4` 四条 VS 补帧预设全部初始化失败：

```
[f][vapoursynth] Python exception: FrameGen: Function does not take argument(s) named duplicate_threshold
[e][vf] Disabling filter vapoursynth.00 because it has failed.
```

mpv 仍然退出 0 并写出**未处理**的源帧，所以只跑一次播放、看成败是发现不了的。原来的
`test_50_playkit.py` 只确认 stage 能起 mpv，`test_75_playkit.py` 只盯原生滤镜的色彩，
都不回答"这个包整体能不能用"。

## 根因

k7sfunc `1fd7269`（11-27，"SCDetect2 增加 HOG 检测；补帧脚本默认值对齐插件"）起，
`src/k7sfunc/mod_vpy.py` 的 `FRAMEGEN_VPY` 无条件给 `FrameGen` 传 `duplicate_threshold`。
vs-framegen 0.2.2 的四个插件签名里没有这个参数，构图期直接抛错。11.25 版用的
`40d1a115` 没有这一行，所以是这次发布带进来的回归。

## 新增

`test/suite/cases/test_85_playkit_pack.py`（`test/suite/README.md` 已登记）：

- 读 `mpv-playkit/manifests/config.yml`，对 `vsdlssg`、`vs-aji` 两个 stage **各用自己的
  mpv** 起播（`~~/` 指向 mpv.exe 所在目录，借用别的包的 exe 会看错脚本与依赖）；
- VS 预设：`--vf=format=nv12,vapoursynth="~~/vs/…"`；aji 的四条共用 `MIX_AJI.vpy`，
  用 `user-data="stages=u;framegen=vaji"` 绕开 `k7f_vpypar` 的 IPC（`;` 是 vf 分隔符，
  值必须带引号）；
- 原生滤镜：`d3d11va` + gpu-next 显示路径，看桥接是否 `bridge ready`、截图是否 ≥ 2 帧；
  不看 `dst[]` 统计——它由桥自己打印，release 里的旧桥未必带这段代码；
- 判定看日志：没有 `Python exception` / `Disabling filter`，且有输出帧。失败聚合成一条
  assertion，一次看到所有坏掉的预设。

依赖：`requirements-test.txt` 增加 `pyyaml>=6`（解析清单）。

## 修复

k7sfunc `cceab06`（版本 `1.9.0+pre.11`）：vpy 侧拿不到插件参数表，改成构建失败且错误
就是这个参数时，去掉 `duplicate_threshold` 再建一次；支持该参数的构建照原样传。
本地验证：把修好的 `mod_vpy.py` 临时放进 11.28 的 stage，`test_every_vs_preset_runs`
通过；`test_80_k7.py` 7 条仍通过。

## 现状

- 测试已提交（父仓库 `42baf37`），在未重打的 11.28 包上如预期失败；
- k7sfunc 已本地提交，**未 push**，mpv-playkit 也**未重钉、未重打、未重发**；
- 要让 11.28 修好：push k7sfunc → `python -m build.pin --id k7sfunc --url <codeload tarball>`
  → `python -m build pack` → 重跑 `test_85`。
