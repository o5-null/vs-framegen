"""ABI 4 原生滤镜的接口契约回归（设计 §9.2 N1..N12 里可稳定自动化的部分）。

与 ``test_75_playkit.py``（画面/色彩口径）分工不同，这里只盯**桥接会话的
时序与计数**：

* N11：每对提交的 fence 值严格 +1，且跨对的输入哈希首尾相接（同一张源纹理
  在相邻两对里哈希必须相同），输出哈希两两不同；
* N5/N12：seek 会重置桥接流，之后的第一个 pair 必须从 0 开始、流号递增，
  连续 seek 不挂起；
* N9/multi：multi=2/4/6 时每对写出的生成帧数必须是 multi-1，总数对得上；
* 旁路：桥接引擎不支持 ABI 4（拿老引擎 ``vdlssg_old.dll`` 顶替）时，
  滤镜必须安静旁路、播放照常，不能崩。

这些断言全部基于滤镜自己的日志（PLAYKIT_DEBUG 的 TIMING/HASH 位），不截图，
所以跑得快、也不受显示色彩管理影响。
"""

from __future__ import annotations

import re

import pytest

from lib import display, paths, playkit

pytestmark = [pytest.mark.mpv, pytest.mark.gpu]

#: `playkit: frames out source=.. generated=.. total=..`
_OUT_RE = re.compile(
    r"playkit: frames out source=(\d+) generated=(\d+) total=(\d+)"
)


@pytest.fixture(scope="module")
def env():
    exe = paths.dev_mpv()
    if exe is None:
        pytest.skip("没有开发构建 mpv（work/mpvdev/mpv.exe 或 VFI_MPV_DEV）")
    bridge = playkit.bridge_dir(exe)
    if bridge is None:
        pytest.skip("找不到 vdlssg.dll / dlss45（原生滤镜桥接）")
    return exe, bridge


def _run(case, env, clip: str, *, frames: int, multi: int = 2,
         debug: str = "0x2", vf: str | None = None, seeks=None,
         timeout: float = 180.0):
    exe, bridge = env
    r = case.run(f"m{multi}")
    cap = display.capture_display(
        exe,
        clip,
        cwd=r.dir,
        frames=frames,
        pre=[vf or playkit.vf_chain(exe, bridge, multi=multi)],
        extra=["--hwdec=d3d11va", "--gpu-context=d3d11"],
        env={"PLAYKIT_DEBUG": debug},
        seeks=seeks,
        log_level="all=info,playkit=trace,vf=trace",
        timeout=timeout,
    )
    return cap


def _out_counts(log: str) -> tuple[int, int, int] | None:
    m = _OUT_RE.search(log)
    return tuple(int(x) for x in m.groups()) if m else None


def test_fence_increments_and_hashes_chain(case, env):
    """N11：fence 每对 +1；相邻对的输入哈希首尾相接；输出哈希互不相同。"""
    clip = case.base / "abi4_fade_hash.mp4"
    made = playkit.make_fade_clip(clip, frames=32)
    assert made.ok, made.tail()

    # TIMING(0x2) 给 result 行，HASH(0x10) 给纹理哈希
    cap = _run(case, env, str(clip), frames=8, multi=2, debug="0x12")
    ps = playkit.pairs(cap.log)
    assert len(ps) >= 3, f"提交对数太少：{len(ps)}\n{cap.log[-3000:]}"

    # 1) fence 是在同一桥上递增的计数，逐对必须恰好 +1（不能跳号/回退）
    fences = [p.fence for p in ps]
    assert fences == list(range(fences[0], fences[0] + len(fences))), (
        f"fence 不是逐对 +1：{fences}"
    )

    hs = playkit.hashes(cap.log)
    ins = [h for _, h in hs["in"]]
    outs = [h for _, h in hs["out"]]

    # 最后一对的 result 行可能被 destroy 截掉，所以以 result 行数为准
    # 只校验前 len(ps) 对；多余的 in 哈希（末对已提交未完成）忽略。
    assert len(ins) >= 2 * len(ps), (
        f"输入哈希条数 {len(ins)} < 2×对数 {len(ps)}\n{cap.log[-3000:]}"
    )
    ins = ins[:2 * len(ps)]
    assert len(outs) == len(ps), (
        f"输出哈希条数 {len(outs)} != 对数 {len(ps)}\n{cap.log[-3000:]}"
    )

    # 2) 同步参考：第 k 对的 in[1]（当前帧）就是第 k+1 对的 in[0]（上一帧）
    for k in range(len(ps) - 1):
        assert ins[2 * k + 1] == ins[2 * k + 2], (
            f"pair {k}→{k + 1} 的输入纹理哈希不连续："
            f"{ins[2 * k + 1]} != {ins[2 * k + 2]}"
        )

    # 3) 每对的两张输入必须是不同帧（渐变片），否则「同内容重复出帧」查不出来
    assert any(ins[2 * k] != ins[2 * k + 1] for k in range(len(ps))), (
        "所有输入哈希都相同，测试片没有画面变化"
    )

    # 4) 每个生成帧必须不同（同内容重复出帧说明 pts/索引错位）
    assert len(set(outs)) == len(outs), f"生成帧哈希出现重复：{outs}"


def test_multi_frame_count_contract(case, env):
    """N9：multi=M 时每对写 M-1 张生成帧，总生成数 = 对数 × (M-1)。"""
    clip = case.base / "abi4_ramp_multi.mp4"
    made = playkit.make_clip(clip, hdr=False, frames=48)
    assert made.ok, made.tail()

    seen: dict[int, tuple[int, int]] = {}
    for multi in (2, 4, 6):
        cap = _run(case, env, str(clip), frames=10, multi=multi, debug="0x2")
        ps = playkit.pairs(cap.log)
        assert ps, f"multi={multi} 没有提交任何一对\n{cap.log[-3000:]}"
        for p in ps:
            assert p.out == multi - 1, (
                f"multi={multi} 的 pair {p.pair} 写出 {p.out} 张，应为 {multi - 1}"
            )
            assert p.frames == multi - 1, (
                f"multi={multi} 的 pair {p.pair} 引擎报告 frames={p.frames}，"
                f"应为 {multi - 1}"
            )
        counts = _out_counts(cap.log)
        assert counts is not None, cap.log[-3000:]
        source, generated, total = counts
        assert total == source + generated
        # 最后一对可能还在流水线里（mpv 退出时未排空），允许差一对
        expected = (multi - 1) * len(ps)
        assert generated == expected, (
            f"multi={multi} 总生成数 {generated} != 对数 {len(ps)}×(M-1) {expected}"
        )
        seen[multi] = counts

    # 倍数越高，单对产出的帧越多：6x 的总生成量应明显高于 2x
    assert seen[6][1] > seen[2][1], f"multi 帧数没有随倍数增长：{seen}"


def test_seek_restarts_pair_and_advances_stream(case, env):
    """N5：每次 seek 后第一对的 pair=0，stream 严格递增。"""
    clip = case.base / "abi4_fade_seek.mp4"
    made = playkit.make_fade_clip(clip, frames=96)
    assert made.ok, made.tail()

    seeks = [0.8, 1.6, 2.4]
    cap = _run(case, env, str(clip), frames=4, multi=2, debug="0x2",
               seeks=seeks)
    assert cap.result.ok, f"mpv 退出码 {cap.result.rc}\n{cap.result.tail()}"

    marks = playkit.new_streams(cap.log)
    # 首帧本身已算一次新流；最后一对可能在退出时还没提交，故按 >= 次数量要求。
    assert len(marks) >= len(seeks), (
        f"新流标记 {len(marks)} 个，至少应有 {len(seeks)} 个"
        f"（{len(seeks)} 次 seek）\n{cap.log[-4000:]}"
    )
    assert all(pair == 0 for pair, _, _, _ in marks), f"新流首对不是 0：{marks}"

    streams = [s for _, s, _, _ in marks]
    assert streams == sorted(set(streams)), f"stream 没有严格递增：{streams}"

    # seek 之后必须真的继续出对，不能停在旧流里
    ps = playkit.pairs(cap.log)
    assert len(ps) >= len(seeks), f"seek 后没有继续提交：{len(ps)} 对"


def test_repeated_seeks_do_not_hang(case, env):
    """N12：连续 seek 10 次不挂起，每次新流 pair=0，进程正常退出。"""
    clip = case.base / "abi4_fade_seeks10.mp4"
    made = playkit.make_fade_clip(clip, frames=120)
    assert made.ok, made.tail()

    seeks = [0.2 + 0.1 * i for i in range(10)]
    cap = _run(case, env, str(clip), frames=2, multi=2, debug="0x2",
               seeks=seeks, timeout=180.0)
    assert not cap.result.timed_out, "连续 seek 超时（疑似排空挂起）"
    assert cap.result.ok, f"mpv 退出码 {cap.result.rc}\n{cap.result.tail()}"

    marks = playkit.new_streams(cap.log)
    # 首帧本身就算一次新流，所以 10 次 seek 至少 10 条标记；最后一条可能
    # 因为退出时而没有后续帧，因此不要求 +1。
    assert len(marks) >= len(seeks), (
        f"新流标记只有 {len(marks)} 个，10 次 seek 没有每次重置\n{cap.log[-4000:]}"
    )
    assert all(pair == 0 for pair, _, _, _ in marks), marks
    assert not any("abandoned" in line for line in cap.log.splitlines()), (
        "日志里出现 dispatch abandoned"
    )


def test_bypass_when_engine_lacks_abi4_fence(case, env):
    """没有 ABI 4 桥接能力时不崩：拿老引擎顶替，滤镜必须旁路、播放继续。"""
    exe, bridge = env
    old = bridge / "vdlssg_old.dll"
    if not old.exists():
        pytest.skip("没有 vdlssg_old.dll，无法模拟旧引擎")
    clip = case.base / "abi4_bypass.mp4"
    made = playkit.make_clip(clip, hdr=False, frames=24)
    assert made.ok, made.tail()

    # 路径相对 mpv.exe 目录（滤镜先按 cwd、再按 exe 目录解析）
    vf = (f"playkit:multi=2:dll={old.relative_to(exe.parent).as_posix()}:"
          f"proxy_dir={(bridge / 'dlss45').relative_to(exe.parent).as_posix()}")
    cap = _run(case, env, str(clip), frames=2, multi=2, debug="0x2", vf=vf)

    assert cap.result.ok, f"旁路时 mpv 退出码 {cap.result.rc}\n{cap.result.tail()}"
    assert ("Disabling filter playkit" in cap.log
            or "bridge unavailable" in cap.log), (
        f"没有看到滤镜旁路的证据\n{cap.log[-3000:]}"
    )
    assert len(cap.shots()) == 2, f"旁路后画面没有继续解码：{cap.shots()}"
