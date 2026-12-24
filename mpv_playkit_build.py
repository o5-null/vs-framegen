#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""mpv-playkit 构建助手（原 mpv-playkit-build.bat 的 Python 版）。

由根目录的 ``mpv-playkit-build.bat`` 通过 ``uv run`` 调起，也可以直接跑：

    uv run --no-project --with pyyaml mpv_playkit_build.py [动作] [参数...]

不带动作 = 交互菜单；带动作 = 跑一次就退出。

设计要点：
  * 构建链本体（mpv-playkit/build 包）一行没改，这里只做「调用 + 选择 + 报告」；
  * 唯一例外是 ``dev``：本地互操作构建，整套 vk-interop（mpv/FFmpeg/VS R82/引擎）
    用 ninja 并行重编，见 ``cmd_dev`` 与 build_dev.py --interop；
  * 所有子进程都直接继承 stdout，不捕获、不管道，实时输出不阻塞。
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE / "mpv-playkit"
ARCHIVE_DIR = HERE / "repos" / "dist"
DEV_DIR = REPO / "dev"
PLAYER_DIR = HERE / "dev" / "mpv"      # dev 构建直接覆盖的本机测试播放器

# 动作名 -> (说明, 规范名)
ACTIONS = {
    "1": "local", "local": "local",
    "a": "all", "all": "all",
    "2": "release", "release": "release",
    "3": "pack", "pack": "pack",
    "4": "smoke", "smoke": "smoke",
    "5": "regress", "regress": "regress",
    "c": "config", "config": "config",
    "d": "dev", "dev": "dev",
    "x": "cl", "cl": "cl",
    "7": "pin", "pin": "pin",
    "6": "status", "status": "status",
    "8": "clean", "clean": "clean",
    "s": "shell", "shell": "shell",
    "h": "help", "help": "help",
}

USAGE = """\
mpv-playkit-build.bat [动作] [附加参数...]

  1 / local      本地构建（--with-mpv 先用 mpv-src 重编 mpv）  不压缩
  a / all        用缓存组件重新装配 + 测试                    不压缩
  d / dev        本地互操作构建：本地整套 ninja 并行重编（mpv/FFmpeg/VS/引擎）+ 覆盖 dev\\mpv
  x / cl         只重编本地插件 DLL（vs-fg + vsaji，MSVC cl），不装配/不打包
 2 / release    出发布包（装配 + 全部档位 7z + 校验）
  3 / pack       只压缩已有 stage [--name 包名]
  4 / smoke      冒烟测试已有 stage（会问是哪一个）
  5 / regress    打包后回归 [--gpu 真渲染]
  c / config     重算已有 stage 的配置
  7 / pin        换组件版本 [--id ... --url ... / --file ...]
  6 / status     看版本、stage、归档
  8 / clean      删旧 stage 与历史归档（不动下载缓存）
  s / shell      打开已设好构建环境的 cmd

不带动作 = 交互菜单；附加参数原样传给 python -m build。
环境变量: PLAYKIT_ZIP_LEVEL（7z 档位，默认 7）、PLAYKIT_BUILD_NO_PAUSE=1（跑完不暂停）
"""


# ---------------------------------------------------------------- 基础工具


def say(message: str = "") -> None:
    print(message, flush=True)


def title(message: str) -> None:
    say(f"==== {message} ====")


def no_pause() -> bool:
    return bool(os.environ.get("PLAYKIT_BUILD_NO_PAUSE"))


def pause() -> None:
    if no_pause():
        return
    try:
        input("按回车继续...")
    except (EOFError, KeyboardInterrupt):
        pass


def ask(prompt: str) -> str:
    """读一行输入；EOF（管道/CI）当作空串，不抛异常。"""
    try:
        return input(prompt).strip()
    except (EOFError, KeyboardInterrupt):
        say()
        return ""


def ensure_repo() -> bool:
    if not (REPO / "build" / "__main__.py").is_file():
        say(f"[x] 找不到 mpv-playkit 仓库: {REPO}")
        say("    本脚本必须放在 E:\\code\\dlssg-vfi 根下、mpv-playkit 旁边。")
        return False
    if not (REPO / "VERSION").is_file():
        say(f"[x] {REPO} 里没有 VERSION，不像 mpv-playkit 仓库")
        return False
    return True


def build_env() -> dict[str, str]:
    """构建链按 UTF-8 写日志；同时避免 PYTHONPATH 之类污染子进程。"""
    env = os.environ.copy()
    env["PYTHONUTF8"] = "1"
    env["PYTHONIOENCODING"] = "utf-8"
    return env


def run(cmd: list[str], cwd: Path = REPO) -> int:
    """前台跑一条命令，输出直通控制台。返回退出码。"""
    say("[cmd] " + subprocess.list2cmdline(cmd))
    try:
        return subprocess.call(cmd, cwd=str(cwd), env=build_env())
    except OSError as exc:
        say(f"[x] 起不来: {exc}")
        return 127


def py_build(args: list[str]) -> int:
    return run([sys.executable, "-m", "build", *args])


def current_version() -> str:
    """VERSION + 提交短哈希，和构建链里的算法一致。"""
    ver = ""
    try:
        ver = (REPO / "VERSION").read_text(encoding="utf-8").strip()
    except OSError:
        pass
    commit = git_short(REPO)
    if not ver:
        return commit or "local"
    return f"{ver}-{commit}" if commit else ver


def git_short(root: Path) -> str:
    git = shutil.which("git")
    if not git:
        return ""
    proc = subprocess.run([git, "-C", str(root), "rev-parse", "--short", "HEAD"],
                          capture_output=True, text=True, errors="replace")
    return proc.stdout.strip() if proc.returncode == 0 else ""


def list_dir(path: Path, pattern: str = "*") -> list[Path]:
    if not path.is_dir():
        return []
    return sorted(path.glob(pattern), key=_mtime, reverse=True)


def _mtime(path: Path) -> float:
    try:
        return path.stat().st_mtime
    except OSError:
        return 0.0


def show_list(path: Path, pattern: str = "*") -> None:
    if not path.is_dir():
        return
    say()
    say(f"  目录: {path}")
    entries = list_dir(path, pattern)
    if not entries:
        say("    （空）")
    for item in entries:
        say(f"    {item.name}")


# ---------------------------------------------------------------- stage 选择


def stages() -> list[Path]:
    return list_dir(REPO / "dist" / "stage")


def guess_pack(stage_name: str) -> str:
    """stage 目录名是 <base>-windows-x64[-<包名>]；从名字推档位包。"""
    for name, pack in (("-windows-x64-vs-aji", "vs-aji"),
                       ("-windows-x64-vsdlssg", "vsdlssg")):
        if name in stage_name:
            return pack
    return "base"


def pick_stage() -> Path | None:
    found = stages()
    show_list(REPO / "dist" / "stage")
    if not found:
        say("  [x] dist\\stage 是空的，先跑一次构建")
        return None
    raw = ask("stage（写名字里的一段即可，回车取最新）: ")
    if not raw:
        selected = found[0]
    else:
        hits = [p for p in found if raw.lower() in p.name.lower()]
        if not hits:
            say(f"  [x] 没有匹配 {raw!r} 的 stage")
            return None
        if len(hits) > 1:
            say(f"  [x] {raw!r} 匹配到多个 stage：")
            for hit in hits:
                say(f"        {hit}")
            return None
        selected = hits[0]
    say(f"  选中: {selected.name}")
    return selected


def pick_pack() -> str:
    """dev 用：列出 manifests/packs 下的档位包让用户挑。"""
    packs = _known_packs()
    default = "vs-aji" if "vs-aji" in packs else (packs[0] if packs else "")
    if not packs:
        say("[x] manifests/packs/ 下没有档位包清单")
        return ""
    say("  档位包: " + ", ".join(f"[{p}]" for p in packs))
    raw = ask(f"选哪个（回车 = {default}，可写多个用空格分开）: ")
    if not raw:
        return default
    chosen = [x for x in raw.replace(",", " ").split() if x in packs]
    if not chosen:
        say(f"  [x] 没有这个档位包: {raw}")
        return ""
    return " ".join(chosen)


# ---------------------------------------------------------------- 动作


def cmd_all(rest: list[str]) -> int:
    title("跳过下载，重新装配 + 冒烟 + 回归 + 校验")
    return py_build(["all", *rest])


def cmd_release(rest: list[str]) -> int:
    title("出发布包（装配 + 全部档位 7z + 校验）")
    return py_build(["release", *rest])


def cmd_pack(rest: list[str]) -> int:
    title("压缩已有 stage")
    return py_build(["pack", *rest])


def cmd_smoke(rest: list[str]) -> int:
    title("冒烟测试")
    stage = pick_stage()
    if stage is None:
        return 1
    return py_build(["smoke", "--stage", str(stage), *rest])


def cmd_regress(rest: list[str]) -> int:
    if "--gpu" in rest:
        title("回归（含 GPU 条目，会真渲染，较慢）")
    else:
        title("回归（跳过 GPU 条目，加 --gpu 真渲染）")
    return py_build(["regress", *rest])


def cmd_config(rest: list[str]) -> int:
    stage = pick_stage()
    if stage is None:
        return 1
    pack = guess_pack(stage.name)
    title(f"重算配置: {stage.name}  档位 {pack}")
    return py_build(["config", "--stage", str(stage), "--pack", pack, *rest])


# ---------------------------------------------------------------- local（重编 mpv）


def find_msys() -> Path | None:
    env = os.environ.get("PLAYKIT_MSYS")
    candidates = [Path(env)] if env else []
    candidates += [Path(r"C:\msys64"), Path(r"C:\software\msys64")]
    for cand in candidates:
        if (cand / "usr" / "bin" / "bash.exe").is_file():
            return cand
    say("[x] 找不到 MSYS2（试过 C:\\msys64、C:\\software\\msys64）")
    say("    设置 PLAYKIT_MSYS 指向 MSYS2 根目录，或改用 [a] 跳过本地编译。")
    return None


def cmd_local(rest: list[str]) -> int:
    """本地构建 = 用自己的 mpv 构建喂给打包链，再走不压缩的完整验证。

    用 PLAYKIT_MPV_ARCHIVE 而不是改 lock：锁里的 sha256 只代表已发布的资产，
    本地刚编的 zip 对不上；直接 pin 会把这个本地文件当成发布版本钉死。
    """
    if "--with-mpv" in rest:
        rest = [x for x in rest if x != "--with-mpv"]
        msys = find_msys()
        if msys is None:
            return 1
        say(f"  MSYS2: {msys}")
        mpvzip = REPO / "dist" / "mpv-x86_64-playkit-local.zip"
        title(f"编译 mpv（{msys}，ninja）")
        # build-mpv.sh 自己切 MSYSTEM/PATH；增量编译，失败会中途退出
        rc = run([str(msys / "usr" / "bin" / "bash.exe"), "-lc",
                  "cd /e/code/dlssg-vfi && ./build-mpv.sh"], cwd=HERE)
        if rc != 0:
            say("[x] mpv 编译失败，见上面的 ninja 输出")
            return 1
        title(f"打包 mpv -> {mpvzip}")
        mpvzip.parent.mkdir(parents=True, exist_ok=True)
        rc = run([sys.executable, str(HERE / "mpv-src" / "scripts" / "package_windows.py"),
                  "--out", str(mpvzip), "--version", "local",
                  "--msys-bin", str(msys / "clang64" / "bin")], cwd=HERE)
        if rc != 0:
            say("[x] mpv 打包失败")
            return 1
        # fetch 会跳过下载与哈希；BUILD_INFO.json 记实际 sha256 并标 overridden
        os.environ["PLAYKIT_MPV_ARCHIVE"] = str(mpvzip)
        title("用刚编的 mpv 装配 + 冒烟 + 回归 + 校验")
        return py_build(["all", *rest])
    title("用缓存组件重新装配 + 冒烟 + 回归 + 校验")
    return py_build(["all", *rest])


# ---------------------------------------------------------------- dev（本地测试版）


def _known_packs() -> list[str]:
    return sorted(p.stem for p in (REPO / "manifests" / "packs").glob("*.yml"))


def cmd_dev(rest: list[str]) -> int:
    """本地互操作构建：整套 vk-interop（mpv/FFmpeg/VS R82/vsxexport/引擎/配置）
    从本地源码用 ninja 并行重编，装配结果直接覆盖 dev\\mpv 播放器目录。

    走 build_dev.py --interop：普通组件照 lock 下载，k7sfunc 直接读磁盘工作区。
    互操作整套来自 ..\\vk-interop 的本地构建（ninja 并行），不再下载 lock 里的
    正式版 mpv / vsfg；--no-interop 才退回旧的 lock mpv + vsfg 正式版/本地模式。
    产物：<工作区根>\\dev\\mpv（直接跑里面的 mpv.exe）、dev\\<包名>.zip（可分发）。
    """
    packs = _known_packs()
    parser = argparse.ArgumentParser(prog="dev", add_help=False)
    parser.add_argument("names", nargs="*", metavar="[档位包...]",
                        help="档位包名（可多个）；不给就交互选择")
    parser.add_argument("--pack", action="append", default=[], metavar="NAME",
                        help="档位包名（等价于位置参数，可重复）")
    parser.add_argument("--no-archive", action="store_true",
                        help="不出 zip，只覆盖播放器（迭代调试最快）")
    parser.add_argument("--no-mpv", action="store_true",
                        help="不重编 mpv，直接用缓存")
    parser.add_argument("--no-local-dlls", action="store_true",
                        help="不重编 vs-fg / vsaji 的本地 DLL（默认每次都编）")
    parser.add_argument("--no-interop", action="store_true",
                        help="不启用本地互操作整套，退回旧的 lock mpv/vsfg 流程")
    parser.add_argument("--local", action="append", default=[], metavar="ID",
                        help="改从工作区取源码的组件（逗号分隔，可重复）；"
                             "默认 k7sfunc，all=全部可读工作区的组件，none=全走 lock")
    parser.add_argument("--keep-stage", action="store_true",
                        help="保留装配暂存目录（默认覆盖播放器后删除）")
    parser.add_argument("--player", metavar="DIR",
                        help="直接覆盖的播放器目录（默认 dev\\mpv）")
    parser.add_argument("--no-player", action="store_true",
                        help="不覆盖本机播放器，只装配/打包")
    parser.add_argument("--version", help="包版本，默认 dev-<时间戳>")
    known, passthrough = parser.parse_known_args(rest)
    if passthrough:
        say("[x] 无法识别的参数: " + " ".join(passthrough))
        say("    可用参数: --pack NAME --no-archive --no-mpv --no-local-dlls --no-interop "
            "--keep-stage --player DIR --no-player --version VER --local ID[,ID]|all|none")
        return 2

    # argparse 只解析第一个位置参数组，`dev a b --no-archive` 会把 b 丢进
    # passthrough；所以在 rest 里手工按「已知档位包名」补回位置参数。
    names = list(known.pack) + list(known.names)
    for token in rest:
        if token in packs and token not in names:
            names.append(token)
    if not names:
        chosen = pick_pack()
        if not chosen:
            return 1
        names = chosen.split()

    if not (REPO / "build_dev.py").is_file():
        say(f"[x] 找不到 {REPO / 'build_dev.py'}")
        return 1
    target = "不覆盖播放器（--no-player）" if known.no_player \
        else (known.player or str(PLAYER_DIR))
    title(f"本地测试构建 -> {target}")
    say("  档位包: " + ", ".join(names))
    say(f"  归档/json: {DEV_DIR}")
    cmd = [sys.executable, str(REPO / "build_dev.py"), *names]
    if known.no_archive:
        cmd.append("--no-archive")
    if known.no_mpv:
        cmd.append("--no-mpv")
    if known.no_local_dlls:
        cmd.append("--no-local-dlls")
    if not known.no_interop:
        # d 动作默认走本地互操作整套（vk-interop：ninja 并行重编全部组件）
        cmd.append("--interop")
    if known.keep_stage:
        cmd.append("--keep-stage")
    if known.player:
        cmd += ["--player", known.player]
    if known.no_player:
        cmd.append("--no-player")
    for cid in known.local:
        cmd += ["--local", cid]
    if known.version:
        cmd += ["--version", known.version]
    return run(cmd, cwd=REPO)


# ---------------------------------------------------------------- cl（只重编插件 DLL）


def cmd_cl(rest: list[str]) -> int:
    """只跑 cl 重编：vs-fg 的四个引擎 DLL + vsaji.dll，编完退出（不装配/不打包）。

    等价于 build_dev.py --local-dlls-only；手动测试时想先确认插件编得过，
    再决定要不要出包，用这个比带一长串 dev 参数更直接。
    """
    if not (REPO / "build_dev.py").is_file():
        say(f"[x] 找不到 {REPO / 'build_dev.py'}")
        return 1
    title("cl 重编本地插件 DLL（vs-fg / vsaji）")
    return run([sys.executable, str(REPO / "build_dev.py"), "--local-dlls-only", *rest],
               cwd=REPO)


# ---------------------------------------------------------------- pin


def cmd_pin(rest: list[str]) -> int:
    show_lock_table()
    pin_args = " ".join(rest)
    if not pin_args:
        pin_args = ask("参数（回车取消）: ")
    if not pin_args:
        return 0
    import shlex
    rc = run([sys.executable, "-m", "build.pin", *shlex.split(pin_args)])
    if rc == 0:
        say()
        say("  pin 完成。下一步跑【d 本地测试构建】或【1 本地构建】验证这一版。")
    return rc


def show_lock_table() -> None:
    """打印 lock 里的组件表（左列就是 --id 的值；档位包组件写 "包名/组件"）。"""
    say()
    say("  当前钉住的组件（左列就是 --id 的值；档位包组件写 \"包名/组件\"）：")
    say()
    rc = run([sys.executable, str(REPO / "mpv-playkit-ide.py"), "list"], cwd=REPO)
    if rc != 0:
        say("  [x] 读 lock 失败")
        say()
        return
    say()
    say("  例：--id mpv --url https://...          （下载 → 算 sha256 → 写 lock）")
    say("      --id mpv --url <直链> --dry-run    （只算不写）")
    say("      --id mpv --url <直链> --track      （跟随滚动资产）")
    say("      --id mpv --url <直链> --file 本地文件  （资产还没上传）")
    say()


# ---------------------------------------------------------------- 状态 / 清理


def show_status() -> None:
    say()
    say(f"  仓库: {REPO}")
    say(f"  版本: {current_version()}     (VERSION + 提交短哈希)")
    say(f"  归档: {ARCHIVE_DIR if ARCHIVE_DIR.is_dir() else REPO / 'dist' / 'out'}")
    say(f"  stage: {REPO / 'dist' / 'stage'}")
    found = stages()
    if not found:
        say("    （空）")
    for stage in found:
        say(f"    {stage.name}")
    if DEV_DIR.is_dir():
        say(f"  dev 归档: {DEV_DIR}")
        for item in list_dir(DEV_DIR)[:5]:
            say(f"    {item.name}")
    say(f"  dev 播放器: {PLAYER_DIR}"
        + ("" if (PLAYER_DIR / "mpv.exe").is_file() else "（还没构建过）"))


def cmd_status(rest: list[str]) -> int:
    show_status()
    say()
    pause()
    return 0


def cmd_clean(rest: list[str]) -> int:
    say()
    say("  清理范围（下载缓存 repos\\.cache 一律不动）：")
    say("    [1] dist\\stage 里的旧 stage（保留最新 2 个）")
    say("    [2] repos\\dist 里当前版本以外的历史归档（.7z/.zip + .sha256）")
    say("    [3] 两者都清")
    say("    [4] dev 构建中间产物（dev\\mpv 播放器保留）")
    pick = rest[0] if rest else ask("选择 [1/2/3/4]（回车取消）: ")
    if not pick:
        return 0
    if pick in ("1", "3"):
        clean_stages()
    if pick in ("2", "3"):
        clean_archives()
    if pick in ("4", "3"):
        clean_dev()
    show_status()
    say()
    pause()
    return 0


def clean_stages() -> None:
    say("  保留最新 2 个 stage，其余删除。")
    for stage in stages()[2:]:
        say(f"    删除 stage {stage.name}")
        shutil.rmtree(stage, ignore_errors=True)


def clean_archives() -> None:
    version = current_version()
    say(f"  当前版本 {version} 的归档不删。")
    if not ARCHIVE_DIR.is_dir():
        return
    for item in list(ARCHIVE_DIR.glob("*.7z")) + list(ARCHIVE_DIR.glob("*.zip")):
        if version in item.name:
            say(f"    保留 {item.name}")
            continue
        say(f"    删除 {item.name}")
        item.unlink(missing_ok=True)
        item.with_suffix(item.suffix + ".sha256").unlink(missing_ok=True)


def clean_dev() -> None:
    """清掉 dev 构建的中间产物（dev\\mpv 播放器保留，下次构建会覆盖）。"""
    targets = [DEV_DIR, REPO / ".work" / "dev-stage"]
    cleared = False
    for target in targets:
        if not target.is_dir():
            continue
        say(f"  清空 {target}")
        for item in target.iterdir():
            if item.is_dir():
                shutil.rmtree(item, ignore_errors=True)
            else:
                item.unlink(missing_ok=True)
        cleared = True
    if not cleared:
        say("  dev 产物目录不存在，跳过。")
    say(f"  播放器目录保留: {PLAYER_DIR}")


# ---------------------------------------------------------------- shell / 菜单


def cmd_shell(rest: list[str]) -> int:
    title("构建环境 cmd（exit 退出）")
    say(f"  cd 已在 {REPO}，可直接 python -m build ...")
    comspec = os.environ.get("COMSPEC", "cmd.exe")
    subprocess.call([comspec, "/k"], cwd=str(REPO), env=build_env())
    return 0


MENU = """\
  mpv-playkit 构建助手
  ------------------------------------------------------------
   [1] 本地构建 --with-mpv   先重编 mpv 再装配（不压缩）
   [a] 本地构建              直接用缓存组件重新装配 + 测试（不压缩）
   [d] 本地互操作构建        本地整套 ninja 并行重编（mpv/FFmpeg/VS/引擎）+ 覆盖 dev\\mpv
   [x] cl 重编插件          只重编 vs-fg / vsaji 的本地 DLL（cl.exe），不装配
   [2] 出发布包              装配 + 全部档位 7z + 校验
   [3] 只打 7z               压缩已有 stage
   [4] 冒烟测试              已有 stage 的 python/mpv/vs 自检
   [5] 回归                  逐个起 mpv 跑启用的预设  [--gpu 真渲染]
   [c] 重算配置              改过 manifests/config.yml 后
   [7] 换组件版本            pin 新的 url / commit
   [8] 清理                  旧 stage、历史归档、dev 产物
   [s] 打开构建 shell
   [6] 状态
   [q] 退出
"""


def menu() -> int:
    while True:
        show_status()
        say(MENU)
        pick = ask("请输入选项: ")
        if not pick or pick.lower() == "q":
            return 0
        action = ACTIONS.get(pick.lower())
        if action is None:
            say("[x] 没有这个选项")
            say()
            continue
        if action == "help":
            print(USAGE)
            say()
            continue
        rc = dispatch(action, [])
        say()
        say("[ok] 完成" if rc == 0 else f"[x] 失败（退出码 {rc}）")
        show_artifacts(action)
        say()
        pause()


def show_artifacts(action: str) -> None:
    if action in ("release", "pack"):
        show_list(ARCHIVE_DIR, "*.7z")
        show_list(ARCHIVE_DIR, "*.zip")
    elif action in ("all", "local", "dev"):
        show_list(REPO / "dist" / "stage")
        if action == "dev":
            show_list(DEV_DIR)


# ---------------------------------------------------------------- 入口


def dispatch(action: str, rest: list[str]) -> int:
    table = {
        "local": cmd_local,
        "all": cmd_all,
        "release": cmd_release,
        "pack": cmd_pack,
        "smoke": cmd_smoke,
        "regress": cmd_regress,
        "config": cmd_config,
        "dev": cmd_dev,
        "cl": cmd_cl,
        "pin": cmd_pin,
        "status": cmd_status,
        "clean": cmd_clean,
        "shell": cmd_shell,
    }
    return table[action](rest)


def main(argv: list[str]) -> int:
    if not ensure_repo():
        return 1
    if not argv:
        if no_pause():
            print(USAGE)
            return 1
        return menu()
    action = ACTIONS.get(argv[0].lower())
    if action is None:
        say(f"[x] 未知动作: {argv[0]}")
        say()
        print(USAGE)
        return 1
    if action == "help":
        print(USAGE)
        return 0
    rc = dispatch(action, argv[1:])
    say()
    if rc == 0:
        say("[ok] 完成")
        show_artifacts(action)
    else:
        say(f"[x] 失败（退出码 {rc}）")
        show_status()
    say()
    pause()
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
