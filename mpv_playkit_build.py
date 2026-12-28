#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""mpv-playkit 构建助手（原 mpv-playkit-build.bat 的 Python 版）。

由根目录的 ``mpv-playkit-build.bat`` 通过 ``uv run`` 调起，也可以直接跑：

    uv run --no-project --with pyyaml mpv_playkit_build.py [动作] [参数...]

不带动作 = 交互菜单；带动作 = 跑一次就退出。

设计要点：
  * 只保留本地开发用的两个动作：``d/dev`` 本地测试构建（交互选档位包 / CPU 或互操作 /
    mpv 与 vs-fg 来源 / 输出目录）、``x/cl`` 只重编插件 DLL；
    旧的本地构建/发布/打包/冒烟/回归/配置/pin/状态/清理/shell 入口已移除；
  * 构建链本体（mpv-playkit/build 包）一行没改，这里只做「调用 + 选择 + 报告」；
  * dev 构建直接覆盖 ``dev\\mpv``，不再生成 zip/7z 等归档；
  * 所有子进程都直接继承 stdout，不捕获、不管道，实时输出不阻塞。
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE / "mpv-playkit"
PLAYER_DIR = HERE / "dev" / "mpv"      # dev 构建直接覆盖的本机测试播放器

# 动作名 -> 规范名
ACTIONS = {
    "d": "dev", "dev": "dev",
    "x": "cl", "cl": "cl",
    "h": "help", "help": "help",
}

USAGE = """\
mpv-playkit-build.bat [动作] [附加参数...]

  d / dev        本地测试构建：交互选档位包、CPU 驻留或互操作、mpv/vs-fg 来源、输出目录
                 （dev\\mpv 或 mpv-playkit\\dist\\stage；不生成 zip/7z 归档）
  x / cl         只重编本地插件 DLL（vs-fg + vsaji），不装配
  h / help       显示本帮助

不带动作 = 交互菜单；附加参数原样传给 build_dev.py。
环境变量: PLAYKIT_BUILD_NO_PAUSE=1（跑完不暂停）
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


# ---------------------------------------------------------------- dev（本地测试版）


def _known_packs() -> list[str]:
    return sorted(p.stem for p in (REPO / "manifests" / "packs").glob("*.yml"))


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


def ask_choice(prompt: str, choices: dict[str, str], default: str) -> str:
    """读一个选项：输入 key 映射到值；空回车（或 EOF）取 default；非法输入重问。"""
    while True:
        raw = ask(prompt)
        if not raw:
            return default
        key = raw.lower()
        if key in choices:
            return choices[key]
        say(f"  [x] 没有这个选项: {raw}")


def pick_path() -> str:
    """选运行路径：CPU 驻留（playkit-pre 主线）还是互操作（vk-interop 本地整套）。"""
    say("  运行路径:")
    say("    [1] CPU 驻留（playkit-pre 主线：官方 mpv + lock vsfg，非互操作）")
    say("    [2] 互操作（本地 vk-interop 整套：mpv/FFmpeg/VS R82/引擎，GPU 驻留）")
    return ask_choice("选哪个（回车 = 2）: ", {"1": "cpu", "2": "interop"}, "interop")


def pick_sources() -> tuple[str, str]:
    """CPU 路径下分别选 mpv 与 vs-fg 的来源：官方正式版还是本地源码构建。"""
    say("  mpv 来源:")
    say("    [1] 官方正式版（shinchiro 官方构建，不重编）")
    say("    [2] 本地源码构建（从 mpv-src 重编）")
    say("    [3] 缓存（不下载也不重编）")
    mpv = ask_choice("选哪个（回车 = 1）: ",
                     {"1": "official", "2": "fork", "3": "cache"}, "official")
    say("  vs-fg 来源:")
    say("    [1] 本地源码构建（重编 vs-fg 引擎 DLL + vsaji）")
    say("    [2] 官方正式版（lock 里的 vs-framegen）")
    say("    [3] 缓存（全走 lock）")
    vsfg = ask_choice("选哪个（回车 = 1）: ",
                      {"1": "local", "2": "official", "3": "cache"}, "local")
    return mpv, vsfg


def pick_output() -> str:
    """选输出去向：覆盖本机测试播放器 dev\\mpv，还是只装配到 mpv-playkit\\dist\\stage。"""
    say("  输出目录:")
    say(f"    [1] {PLAYER_DIR}（覆盖本机测试播放器）")
    say(f"    [2] {REPO / 'dist' / 'stage'}（只装配到 stage，不覆盖播放器）")
    return ask_choice("选哪个（回车 = 1）: ", {"1": "player", "2": "stage"}, "player")


def cmd_dev(rest: list[str]) -> int:
    """本地测试构建：无参数（菜单进入）时逐项交互提问——档位包、运行路径
    （CPU 驻留 / 本地互操作整套）、mpv 与 vs-fg 来源（官方正式版 / 本地源码构建）、
    输出目录（dev\\mpv 或 mpv-playkit\\dist\\stage）。

    互操作路径走 build_dev.py --interop：整套 vk-interop（mpv/FFmpeg/VS R82/
    vsxexport/引擎/配置）从本地源码 ninja 并行重编；CPU 路径走 --no-interop 的
    lock mpv + vsfg 流程（可用 --mpv-source/--vsfg-source 选来源）。
    命令行带参数（如 `d vsdlssg`）时不再提问，按参数与默认值直接跑。
    """
    packs = _known_packs()
    parser = argparse.ArgumentParser(prog="dev", add_help=False)
    parser.add_argument("names", nargs="*", metavar="[档位包...]",
                        help="档位包名（可多个）；不给就交互选择")
    parser.add_argument("--pack", action="append", default=[], metavar="NAME",
                        help="档位包名（等价于位置参数，可重复）")
    parser.add_argument("--no-mpv", action="store_true",
                        help="不重编 mpv，直接用缓存")
    parser.add_argument("--no-local-dlls", action="store_true",
                        help="不重编 vs-fg / vsaji 的本地 DLL（默认每次都编）")
    parser.add_argument("--no-interop", action="store_true",
                        help="不启用本地互操作整套，退回旧的 lock mpv/vsfg 流程（CPU 路径）")
    parser.add_argument("--interop", action="store_true",
                        help="启用本地互操作整套（默认；与 --no-interop 互斥）")
    parser.add_argument("--mpv-source", choices=("official", "fork", "cache"),
                        help="mpv 来源（仅 CPU 路径；默认 official）")
    parser.add_argument("--vsfg-source", choices=("local", "official", "cache"),
                        help="vs-fg 来源（仅 CPU 路径；默认 local）")
    parser.add_argument("--stage-dir", metavar="DIR",
                        help="装配 stage 输出根目录（默认 .work\\dev-stage；"
                             "配 --no-player 时保留 stage，例如 mpv-playkit\\dist\\stage）")
    parser.add_argument("--local", action="append", default=[], metavar="ID",
                        help="改从工作区取源码的组件（逗号分隔，可重复）；"
                             "默认 k7sfunc，all=全部可读工作区的组件，none=全走 lock")
    parser.add_argument("--keep-stage", action="store_true",
                        help="保留装配暂存目录（默认覆盖播放器后删除）")
    parser.add_argument("--player", metavar="DIR",
                        help="直接覆盖的播放器目录（默认 dev\\mpv）")
    parser.add_argument("--no-player", action="store_true",
                        help="不覆盖本机播放器，只装配到 .work\\dev-stage")
    parser.add_argument("--version", help="包版本，默认 dev-<时间戳>")
    known, passthrough = parser.parse_known_args(rest)
    if passthrough:
        say("[x] 无法识别的参数: " + " ".join(passthrough))
        say("    可用参数: --pack NAME --no-mpv --no-local-dlls --no-interop "
            "--interop --mpv-source official|fork|cache --vsfg-source local|official|cache "
            "--stage-dir DIR --keep-stage --player DIR --no-player --version VER "
            "--local ID[,ID]|all|none")
        return 2

    if known.interop and known.no_interop:
        say("[x] --interop 和 --no-interop 只能选一个")
        return 2
    interactive = not rest  # 从菜单进入（或 `bat d` 无参数）才逐项交互提问

    # argparse 只解析第一个位置参数组，`dev a b` 会把 b 丢进 passthrough；
    # 所以在 rest 里手工按「已知档位包名」补回位置参数。
    names = list(known.pack) + list(known.names)
    for token in rest:
        if token in packs and token not in names:
            names.append(token)
    if not names:
        chosen = pick_pack()
        if not chosen:
            return 1
        names = chosen.split()

    # 运行路径：CPU 驻留（lock mpv + vsfg）还是本地互操作整套（vk-interop）
    if known.interop:
        path = "interop"
    elif known.no_interop:
        path = "cpu"
    elif interactive:
        path = pick_path()
    else:
        path = "interop"

    mpv_source = known.mpv_source
    vsfg_source = known.vsfg_source
    if path == "cpu" and interactive:
        mpv_source, vsfg_source = pick_sources()

    stage_dir = known.stage_dir
    if interactive and known.player is None and not known.no_player and stage_dir is None:
        if pick_output() == "stage":
            stage_dir = str(REPO / "dist" / "stage")

    if not (REPO / "build_dev.py").is_file():
        say(f"[x] 找不到 {REPO / 'build_dev.py'}")
        return 1
    if known.no_player:
        target = "不覆盖播放器（--no-player）"
    elif known.player:
        target = known.player
    elif stage_dir:
        target = stage_dir
    else:
        target = str(PLAYER_DIR)
    title(f"本地测试构建 -> {target}")
    say("  档位包: " + ", ".join(names))
    say("  路径: " + ("互操作（本地 vk-interop 整套）" if path == "interop" else "CPU 驻留"))
    cmd = [sys.executable, str(REPO / "build_dev.py"), *names]
    if known.no_mpv:
        cmd.append("--no-mpv")
    if known.no_local_dlls:
        cmd.append("--no-local-dlls")
    if path == "interop":
        # 本地互操作整套（vk-interop：ninja 并行重编全部组件）
        cmd.append("--interop")
    else:
        if mpv_source:
            cmd += ["--mpv-source", mpv_source]
        if vsfg_source:
            cmd += ["--vsfg-source", vsfg_source]
    if known.keep_stage:
        cmd.append("--keep-stage")
    if known.player:
        cmd += ["--player", known.player]
    if known.no_player:
        cmd.append("--no-player")
    if stage_dir:
        cmd += ["--stage-dir", stage_dir]
        # 只指定 stage 输出根且没指定播放器时，默认不覆盖 dev\mpv
        if not known.player and not known.no_player:
            cmd.append("--no-player")
    for cid in known.local:
        cmd += ["--local", cid]
    if known.version:
        cmd += ["--version", known.version]
    return run(cmd, cwd=REPO)


# ---------------------------------------------------------------- cl（只重编插件 DLL）


def cmd_cl(rest: list[str]) -> int:
    """只跑 cl 重编：vs-fg 引擎 DLL + vsaji.dll，编完退出（不装配/不打包）。

    等价于 build_dev.py --local-dlls-only；手动测试时想先确认插件编得过，
    再决定要不要跑 dev，用这个比带一长串 dev 参数更直接。
    """
    if not (REPO / "build_dev.py").is_file():
        say(f"[x] 找不到 {REPO / 'build_dev.py'}")
        return 1
    title("cl 重编本地插件 DLL（vs-fg / vsaji）")
    return run([sys.executable, str(REPO / "build_dev.py"), "--local-dlls-only", *rest],
               cwd=REPO)


# ---------------------------------------------------------------- 菜单 / 入口


MENU = """\
  mpv-playkit 构建助手
  ------------------------------------------------------------
   [d] 本地测试构建          交互选档位包 / CPU 或互操作 / 来源 / 输出目录
   [x] cl 重编插件          只重编 vs-fg / vsaji 的本地 DLL，不装配
   [h] 帮助
   [q] 退出
"""


def menu() -> int:
    while True:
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
        say()
        pause()


def dispatch(action: str, rest: list[str]) -> int:
    table = {
        "dev": cmd_dev,
        "cl": cmd_cl,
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
    else:
        say(f"[x] 失败（退出码 {rc}）")
    say()
    pause()
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
