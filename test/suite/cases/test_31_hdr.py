"""HDR10 线性光补帧回归用例。

为什么需要：帧生成在 SDR 上直接按码值插值是「够用」的，但 PQ/HLG 码值不是光强，
码值中点会比线性光中点暗一档（100->1000 nit：码值中点 616，线性光中点 666）。
插件现在的做法是把 PQ/HLG 解码到线性光再交给引擎插值、读回时重新编码。

两条链路的能力不同（2026-12-03 实测）：
- DLSS（vdlssg）：引擎接受线性光，生成帧落在码值中点与线性光中点之间，且明显偏离码值中点；
- VFG（vvfg）：引擎不接受线性光（线性输入会掉到 ~65/205），只能保持 PQ 码值域，
  所以这里只断言「不变暗」（>= 码值中点 - 2）。
"""

from __future__ import annotations

import ctypes
import struct

import numpy as np
import pytest
import vapoursynth as vs

pytestmark = pytest.mark.mpv

ROOT = r"E:\code\dlssg-vfi"

M1 = 2610 / 16384
M2 = 2523 / 4096 * 128
C1 = 3424 / 4096
C2 = 2413 / 4096 * 32
C3 = 2392 / 4096 * 32


def pq_eotf(e):
    e = np.clip(e, 0.0, 1.0)
    p = e ** (1 / M2)
    return 10000.0 * (np.maximum(p - C1, 0.0) / (C2 - C3 * p)) ** (1 / M1)


def pq_oetf(nits):
    y = (np.maximum(nits, 0.0) / 10000.0) ** M1
    return ((C1 + C2 * y) / (1 + C3 * y)) ** M2


def code_of(nits: float) -> int:
    """PQ 10-bit 有限范围码值（64..940）。"""
    return int(round(64 + float(pq_oetf(nits)) * 876))


def _addr(frame: vs.VideoFrame, plane: int, write: bool) -> int:
    raw = frame.get_write_ptr(plane) if write else frame.get_read_ptr(plane)
    if isinstance(raw, int):
        return raw
    return struct.unpack("<Q", raw)[0]


W, H = 320, 240
# 两帧纹理横向移半周期（有运动，避免引擎把静止画面判成无效），整体亮度 100 / 1000 nit。
YY, XX = np.mgrid[0:H, 0:W]
PATTERN_A = np.where(((YY // 16) + (XX // 16)) % 2 == 0, 40, -40)
PATTERN_B = np.where(((YY // 16) + ((XX + 4) // 16)) % 2 == 0, 40, -40)
LOW = code_of(100)
HIGH = code_of(1000)


def _fill(frame: vs.VideoFrame, base: int, pattern: np.ndarray) -> None:
    stride = frame.get_stride(0)
    buf = (ctypes.c_uint16 * (stride // 2 * H)).from_address(_addr(frame, 0, True))
    np.ctypeslib.as_array(buf).reshape(H, stride // 2)[:, :W] = (base + pattern).astype(np.uint16)
    for p in (1, 2):
        s = frame.get_stride(p)
        b = (ctypes.c_uint16 * (s // 2 * (H // 2))).from_address(_addr(frame, p, True))
        np.ctypeslib.as_array(b).reshape(H // 2, s // 2)[:, : W // 2] = 512


def _yavg(frame: vs.VideoFrame) -> float:
    stride = frame.get_stride(0)
    buf = (ctypes.c_uint16 * (stride // 2 * H)).from_address(_addr(frame, 0, False))
    return float(np.ctypeslib.as_array(buf).reshape(H, stride // 2)[:, :W].astype(np.float64).mean())


def _run(engine: str):
    core = vs.core
    if engine == "vdlssg":
        core.std.LoadPlugin(rf"{ROOT}\vs-dlssg\bin\vdlssg.dll")
        call = lambda c: core.vdlssg.FrameGen(  # noqa: E731
            c, proxy_dir=rf"{ROOT}\vs-dlssg\bin\dlss45", multi=3, scene_threshold=1.0, log=0)
    else:
        core.std.LoadPlugin(rf"{ROOT}\vs-dlssg\bin\vvfg.dll")
        call = lambda c: core.vvfg.FrameGen(  # noqa: E731
            c, proxy_dir=rf"{ROOT}\vs-dlssg\bin\vfg", multi=3, mode=1,
            scene_threshold=1.0, log=0)

    blank = core.std.BlankClip(width=W, height=H, format=vs.YUV420P10, length=2)

    def modify(n, f):
        out = f.copy()
        _fill(out, LOW if n == 0 else HIGH, PATTERN_A if n == 0 else PATTERN_B)
        return out

    src = core.std.ModifyFrame(blank, blank, modify)
    src = core.std.SetFrameProps(src, _Matrix=9, _Range=0, _Transfer=16, _Primaries=9,
                                 _ChromaLocation=0)
    return call(src)


def _check(engine: str, *, must_rise: bool) -> None:
    mid = (LOW + HIGH) / 2
    lin = float((pq_eotf((LOW - 64) / 876) + pq_eotf((HIGH - 64) / 876)) / 2)
    lin_code = code_of(lin)
    # multi=3 时第 2 帧是第二张生成帧（2/3 处），避开 2x 首帧的引擎 warm-up 偏置
    out = _run(engine)
    # VFG 的异步引擎在随机访问时会先返回黑帧；顺序请求前两帧后再取第 2 帧，
    # 与真实播放（逐帧推进）的访问顺序一致。
    out.get_frame(0)
    out.get_frame(1)
    f = out.get_frame(2)
    assert f.props.get("_DLSSGGenerated") == 1, f"{engine}: 第 2 帧不是生成帧，检查引擎是否 fallback"
    assert f.props.get("_Transfer") == 16, f"{engine}: 生成帧丢了 _Transfer=16"
    y = _yavg(f)
    if must_rise:
        # 线性光插值的结果必须比码值中点明显更亮。
        assert y > mid + 10, (
            f"{engine}: 生成帧亮度 {y:.1f} 没有高于码值中点 {mid:.1f}，"
            f"线性光中点约 {lin_code:.0f}——插件似乎仍在码值域插值")
    else:
        # VFG 引擎不接受线性光，只能保持码值域；断言没有变暗即可。
        assert y >= mid - 2, f"{engine}: 生成帧亮度 {y:.1f} 低于码值中点 {mid:.1f}，HDR 变暗回归"


def test_vdlssg_hdr10_blends_linear_light():
    """DLSS 路径按线性光插值：100->1000 nit 的生成帧应高于码值中点。"""
    _check("vdlssg", must_rise=True)


def test_vvfg_hdr10_keeps_code_domain():
    """VFG 引擎不接受线性输入，插件保持 PQ 码值域，但不得变暗。"""
    _check("vvfg", must_rise=False)
