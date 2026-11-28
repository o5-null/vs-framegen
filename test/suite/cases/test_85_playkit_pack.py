"""打包后的回归：清单启用的每条 VS 预设与原生滤镜都要真的跑起来。

test_50 只确认 stage 能起 mpv、test_75 只盯原生滤镜的色彩；这里把 build 出来
的 stage 当成用户拿到的那个包，按 ``mpv-playkit/manifests/config.yml`` 的启用
清单逐条起 mpv：

* VS 预设：``--vf=format=nv12,vapoursynth="~~/vs/<脚本>"``；面板预设（aji）直接
  把层与引擎写进 ``user-data``，绕开 ``k7f_vpypar`` 的 IPC；
* 原生滤镜：``playkit:...`` 只吃 D3D11 硬件帧，走 ``d3d11va`` 显示路径，看桥接
  是否就绪、是否真把帧送到了显示器。

判定必须看日志：VS 滤镜初始化失败时 mpv 会 ``Disabling filter``，但仍然退出 0
并写出未处理的帧，只看退出码/输出帧会漏掉。2026.11.28 的包就是这么坏的——
k7sfunc 给四个 vs-framegen 引擎多传了 ``duplicate_threshold``。
"""

from __future__ import annotations

import os
from pathlib import Path

import pytest

from lib import display, mpv as mpvlib, paths, playkit
from lib.runner import run
from lib.util import require, require_file

pytestmark = [
    pytest.mark.mpv,
    pytest.mark.playkit,
    pytest.mark.gpu,
    pytest.mark.slow,
]

#: 交付的两个全量包（base/dev 不是用户拿到的归档）
PACKS = ("vsdlssg", "vs-aji")

#: 送进滤镜的输入帧数；补帧档会输出更多帧
SOURCE_FRAMES = 6

MANIFEST = Path("mpv-playkit") / "manifests" / "config.yml"


@pytest.fixture(scope="module")
def manifest():
    yaml = pytest.importorskip("yaml", reason="需要 pyyaml 解析 manifests/config.yml")
    path = require_file(paths.repo_root() / MANIFEST, "找不到 manifests/config.yml")
    return yaml.safe_load(path.read_text(encoding="utf-8"))


def _stage_for(pack: str) -> Path:
    """这个档位最近一次构建的 stage；没有就跳过。"""
    override = os.environ.get("VFI_PLAYKIT")
    if override:
        stage = Path(override)
        require(stage.is_dir(), f"VFI_PLAYKIT 不是目录：{stage}")
        return stage

    root = paths.repo_root() / "mpv-playkit" / "dist" / "stage"
    cands = [p for p in root.glob(f"*-{pack}") if (p / "mpv.exe").exists()]
    if not cands:
        pytest.skip(f"没有 {pack} 的 stage（先跑 python -m build pack）")
    return max(cands, key=lambda p: (p / "mpv.exe").stat().st_mtime)


def _presets(manifest: dict, pack: str) -> list[dict]:
    by_id = {p["id"]: p for p in manifest["presets"]}
    return [by_id[pid] for pid in manifest["packs"][pack]["enable"]]


def _chain(preset: dict) -> str:
    """把一条预设翻译成 mpv 的 ``--vf`` 字符串。

    aji 的四个预设共用 ``MIX_AJI.vpy``，差异在 ``panel_set``；直接写成
    ``user-data="stages=u;framegen=vaji"`` 就能跳过面板。``;`` 是 vf 的分隔符，
    所以值必须带引号，否则 mpv 报 "option parameter could not be parsed"。
    其它预设可能有多层 vpy（``vpys``），逐层串成链。
    """
    vpys = preset.get("vpys") or [preset["vpy"]]
    panel = preset.get("panel_set") or []
    if panel:
        data = ";".join(str(item).strip().replace(" ", "=", 1) for item in panel)
        return f'format=nv12,vapoursynth="~~/{vpys[0]}":user-data="{data}"'
    layers = ",".join(f'vapoursynth="~~/{vpy}"' for vpy in vpys)
    # aji 只收 4:2:0；其它滤镜也统一喂 nv12，免得逐条判断源格式
    return f"format=nv12,{layers}"


def _motion_clip(dest: Path) -> Path:
    """造一段有运动的 h264 素材：静止画面会让补帧一直判重复帧，跑不出真实路径。"""
    ffmpeg = require(paths.ffmpeg(), "找不到 ffmpeg（装到 PATH 或设 VFI_FFMPEG）")
    dest.parent.mkdir(parents=True, exist_ok=True)
    made = run(
        [
            ffmpeg, "-hide_banner", "-y", "-loglevel", "error",
            "-f", "lavfi", "-i", "testsrc2=size=320x240:rate=24:duration=1",
            "-pix_fmt", "yuv420p", "-c:v", "libx264", "-preset", "ultrafast",
            str(dest),
        ],
        cwd=dest.parent,
        timeout=120,
        monitor=False,
    )
    assert made.ok, f"ffmpeg 造素材失败：{made.tail()}"
    return dest


def _check_vs(name: str, m) -> None:
    fatal = m.fatal()
    assert not fatal, f"{name} 初始化失败：\n  " + "\n  ".join(fatal) + f"\n\n{m.log[-1500:]}"

    # mpv 在滤镜被禁用时照样退出 0 并写出源帧，所以"有没有帧"是必要但不充分的；
    # 真正的判据是 fatal 里没有 "Disabling filter"。
    got = len(m.frame_files())
    assert got, f"{name} 没有输出帧\n\n{m.log[-1500:]}"

    # k7f_vpypar 面板脚本会在 vf 观察器里按状态重建链；重建错了一次就会把
    # vapoursynth 整条删掉（只剩 format），此时没有 error、照样有输出帧——
    # 用户看到的就是"补帧不生效但日志没报错"。所以再看一眼链的最后形态。
    # 预设多由 --vf 直接上链，面板若中途重建会留下一条运行时 "property: vf="；
    # 两者都看，取最后一条 vf 形态（没有任何运行时设置就以命令行那条为准）。
    sets = [ln for ln in m.log_lines if "property: vf=" in ln]
    last = sets[-1] if sets else next(
        (ln for ln in m.log_lines if "Command line options:" in ln), ""
    )
    assert last, f"{name} 日志里没有 vf 记录\n\n{m.log[-1500:]}"
    assert "vapoursynth" in last, (
        f"{name} 的滤镜链在运行中被清空了（最后一条 vf 没有 vapoursynth）：\n  "
        + last
        + f"\n\n{m.log[-1500:]}"
    )


def test_every_vs_preset_runs(case, manifest):
    """每个档位启用了几条 VS 预设，就起几次 mpv，逐条检查是否真的初始化。"""
    failures: list[str] = []
    ran = 0
    clip = _motion_clip(case.base / "src.mp4")

    for pack in PACKS:
        stage = _stage_for(pack)

        for preset in _presets(manifest, pack):
            vpy = stage / "portable_config" / preset["vpy"]
            if not vpy.exists():
                # stage 比清单旧（或该预设本来就不进这个包），跳过但不失败
                continue
            ran += 1
            r = case.run(f"{pack}-{preset['id']}")
            # 用这个档位自己的 mpv：~~/ 指向 mpv.exe 所在目录，拿别的包的 exe
            # 会既加载别的包的 vpy，又看不到本包的依赖
            m = mpvlib.run_mpv(
                stage / "mpv.exe",
                str(clip),
                cwd=r.dir,
                frames=SOURCE_FRAMES,
                pre=[_chain(preset)],
                config=True,
                timeout=300,
            )
            try:
                _check_vs(f"{pack}/{preset['id']}", m)
            except AssertionError as exc:
                failures.append(str(exc))

    assert ran, "没有任何 VS 预设可测（stage 与清单不匹配？）"
    assert not failures, "以下 VS 预设没有跑起来：\n\n" + "\n\n".join(failures)


def test_every_native_filter_runs(case, manifest):
    """原生滤镜条目同样逐条起 mpv，确认桥接就绪并真的把帧送到显示。

    不看 ``dst[]`` 统计：它由桥自己打印，release 里的旧桥未必带这段代码。
    生成帧的范围与色度由 test_75 负责，这里只回答"装好的包能不能跑起来"。
    """
    failures: list[str] = []
    ran = 0

    for pack in PACKS:
        stage = _stage_for(pack)
        exe = stage / "mpv.exe"
        bridge = stage / "vs-plugins"
        if not (bridge / "vdlssg.dll").exists() or not (bridge / "dlss45" / "version.dll").exists():
            continue

        entries = [e for e in manifest["native"]["entries"] if pack in e["packs"]]
        if not entries:
            continue

        clip = case.base / "native.mp4"
        made = playkit.make_clip(clip, hdr=False)
        assert made.ok, made.tail()

        for entry in entries:
            ran += 1
            r = case.run(f"{pack}-{entry['id']}")
            cap = display.capture_display(
                exe,
                str(clip),
                cwd=r.dir,
                frames=6,
                pre=[playkit.vf_chain(exe, bridge)],
                extra=["--hwdec=d3d11va", "--gpu-context=d3d11"],
                env={"PLAYKIT_DSTSTAT": "1"},
                probe=None,
                log_level="all=info,playkit=trace,vf=trace",
                timeout=180,
            )
            report = playkit.parse_log(cap.log)
            reason = report.skip_reason()
            if reason:
                failures.append(f"{pack}/{entry['id']}: 滤镜没运行（{reason}）")
                continue
            if "bridge ready" not in cap.log:
                failures.append(
                    f"{pack}/{entry['id']}: 桥没有就绪\n{cap.result.tail()}"
                )
                continue
            shots = cap.shots()
            if len(shots) < 2:
                failures.append(
                    f"{pack}/{entry['id']}: 只捕获到 {len(shots)} 帧\n{cap.result.tail()}"
                )

    assert ran, "没有任何原生滤镜可测（stage 缺 vdlssg/dlss45？）"
    assert not failures, "以下原生滤镜没有跑起来：\n\n" + "\n\n".join(failures)
