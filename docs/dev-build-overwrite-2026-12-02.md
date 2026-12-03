# dev 构建直接覆盖 dev\mpv（2026-12-02）

## 问题

`mpv-playkit-build.bat d` 在装配完 stage 后崩在：

```
File "E:\code\dlssg-vfi\mpv-playkit\build_dev.py", line 283, in build_one
    target = common.package_stage(stage, out_dir=DEV_DIR, version=version,
AttributeError: module 'build.common' has no attribute 'package_stage'. Did you mean: 'package_basename'?
```

`package_stage` 在 `build/package.py` 里（另一次重构把它从 common 挪走），`build_dev.py`
只导入了 `common, fetch, pack, verify`，所以打到 zip 这一步必然 AttributeError。

## 改动

- `mpv-playkit/build_dev.py`
  - `from build import ... package`，改调 `package.package_stage(...)`。
  - `DEV_STAGE_ROOT` 从 `dev\stage` 改为 `mpv-playkit\.work\dev-stage`（gitignore，装配完即删）。
  - 新增 `DEFAULT_PLAYER_DIR = <工作区根>\dev\mpv` 与 `mirror_to_player()`：
    校验通过后按 stage 内容 **robocopy /MIR** 覆盖播放器目录（无 robocopy 时纯 Python 镜像），
    删除上一版残留文件；镜像前用 `open(exe,'r+b')` 探测 `mpv.exe/mpv.com/python.exe`
    是否被占用，占用时给出「先关掉 mpv」而不是 robocopy 的 0x5。
  - 新参数 `--player DIR`、`--no-player`；`--keep-stage` 改为「保留装配暂存目录」。
  - 多档位包时 `dev\mpv` 只保留最后一个（日志明说），其余只出 zip。
  - `dev\<包名>.dev.json` 增加 `player` 字段。
- `mpv_playkit_build.py`（根目录薄壳）
  - `dev` 透传 `--player/--no-player`，标题显示目标播放器；状态里显示 `dev 播放器`；
    清理选项 4 额外清 `.work\dev-stage`，播放器目录不动。
- 文档：`AGENT.md`（开发用播放器一节）、`mpv-playkit/docs/BUILD.md`。

## 验证

- 两文件 `py_compile` 通过；`build_dev.py --help` 正常。
- `build.package.package_stage(fmt="zip")` 在临时 stage 上产出 zip + `.sha256`。
- `mirror_to_player` 与 `_mirror_pure` 在临时目录验证：覆盖同名文件、删除多余文件。
- 用假的 `assemble_pack` 跑通 `build_one`：镜像、残留删除、stage 清理、dev.json 字段都对。
- 未跑完整 dev 构建（装配 1.4 GB + mpv 检查，耗时较长，留给用户执行 `d`）。

## 使用

```bat
mpv-playkit-build.bat d vsdlssg --no-archive
```

构建结束直接跑 `E:\code\dlssg-vfi\dev\mpv\mpv.exe`。注意镜像语义会删掉 `dev\mpv` 里
上一版构建没有的文件（例如手写的 `probe_*.vpy`、`mpvout.txt`）。
