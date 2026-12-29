"""100ms 输出帧采样与预热/稳态分析（VS 理论吞吐与 mpv 实际吞吐共用）。

约定：采样序列为 ``(t_s, out_frames)``，按时间升序，``out_frames`` 是截至该时刻
的累计输出帧数（含预热段）。分析步骤：
1. 以 ``win_s`` 秒对齐分窗，计算每窗帧数/帧率；
2. 从首个满足「两相邻窗均有足够帧且相对差 <= tol」的窗口结束点作为稳态起点；
3. 稳态吞吐 = 稳态起点到序列末尾的帧数差 / 时长；同时给出预热时长/帧数与全程均值。
"""
from __future__ import annotations

SAMPLE_MS = 100
SAMPLE_S = SAMPLE_MS / 1000.0


def analyze_samples(samples, multi: int = 2, *, win_s: float = 1.0, tol: float = 0.08,
                    min_frames: int = 8, warm_min: float = 1.0,
                    warm_max: float | None = 12.0) -> dict:
    """从累计输出帧采样序列计算预热与稳态吞吐。"""
    pts = [(float(t), float(f)) for t, f in samples if t is not None and f is not None]
    pts.sort(key=lambda x: x[0])
    out: dict = {"samples_n": len(pts)}
    if len(pts) < 2 or pts[-1][0] - pts[0][0] <= 0.0:
        out.update({"duration_s": 0.0, "overall_out_fps": None, "total_out_frames": 0,
                    "warmup_s": None, "warmup_frames": None, "steady_s": None,
                    "steady_frames": None, "steady_out_fps": None, "steady_src_fps": None,
                    "settled": False})
        return out

    t0, f0 = pts[0]
    t1, f1 = pts[-1]
    dur = t1 - t0
    out.update({
        "duration_s": round(dur, 2),
        "overall_out_fps": round((f1 - f0) / dur, 2),
        "total_out_frames": int(round(f1 - f0)),
    })

    # 累计帧数的分段线性插值：窗口边界与采样点对齐时直接用采样点，否则在相邻
    # 采样点之间插值，避免 100ms 采样抖动（计时器唤醒早晚）放大成窗口速率差。
    def frame_at(tq: float) -> float:
        if tq <= pts[0][0]:
            return pts[0][1]
        lo, hi = 0, len(pts) - 1
        while lo < hi - 1:
            mid = (lo + hi) // 2
            if pts[mid][0] <= tq:
                lo = mid
            else:
                hi = mid
        ta, fa = pts[lo]
        tb, fb = pts[hi]
        if tb <= ta:
            return fb
        return fa + (fb - fa) * (tq - ta) / (tb - ta)

    # 以 t0 对齐切 1s 窗；末尾不足一个完整窗的余量不参与稳态判定，但计入稳态吞吐。
    nwin = int(dur // win_s)
    wins = []
    for i in range(nwin):
        a = t0 + i * win_s
        b = a + win_s
        df = frame_at(b) - frame_at(a)
        wins.append((a, b, df, df / win_s))

    settle = None
    for i in range(len(wins) - 1):
        a1, b1, df1, r1 = wins[i]
        a2, b2, df2, r2 = wins[i + 1]
        if b2 - t0 < warm_min:
            continue
        if warm_max is not None and b2 - t0 > warm_max:
            break
        if df1 < min_frames or df2 < min_frames:
            continue
        hi_r, lo_r = max(r1, r2), min(r1, r2)
        if hi_r > 0 and (hi_r - lo_r) / hi_r <= tol:
            # 稳态段至少留一个完整窗口且足够帧数，否则视为本次运行未进入稳态
            if (t1 - b2) >= win_s and (f1 - frame_at(b2)) >= min_frames:
                settle = b2
            break

    if settle is None:
        out.update({
            "settled": False, "warmup_s": None, "warmup_frames": None,
            "steady_s": None, "steady_frames": None, "steady_out_fps": None,
            "steady_src_fps": None,
        })
        return out

    f_settle = frame_at(settle)
    steady_dur = t1 - settle
    steady_frames = f1 - f_settle
    steady_out_fps = steady_frames / steady_dur if steady_dur > 0 else None
    out.update({
        "settled": True,
        "warmup_s": round(settle - t0, 2),
        "warmup_frames": int(round(f_settle - f0)),
        "steady_s": round(steady_dur, 2),
        "steady_frames": int(round(steady_frames)),
        "steady_out_fps": round(steady_out_fps, 2) if steady_out_fps is not None else None,
        "steady_src_fps": (round(steady_out_fps / multi, 2)
                           if steady_out_fps is not None and multi else None),
    })
    return out


def parse_samples_tsv(path) -> list[tuple[float, float]]:
    """解析 lua 探针写出的 ``t_ms\\tout_frames`` TSV（首行表头）。"""
    rows: list[tuple[float, float]] = []
    try:
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return rows
    for line in lines[1:]:
        parts = line.split("\t")
        if len(parts) < 2:
            continue
        try:
            rows.append((float(parts[0]) / 1000.0, float(parts[1])))
        except ValueError:
            continue
    return rows


def write_samples_csv(path, samples) -> None:
    """把采样序列写成 ``t_ms,out_frames`` CSV，供外部画图/复核。"""
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        with path.open("w", encoding="utf-8") as fh:
            fh.write("t_ms,out_frames\n")
            for t, f in samples:
                fh.write(f"{round(float(t) * 1000.0, 1)},{int(round(float(f)))}\n")
    except OSError:
        pass


def samples_from_pairs(pairs) -> list[tuple[float, float]]:
    """把 JSON 里的 ``[[t_ms, out_frames], ...]`` 转成 ``[(t_s, out_frames), ...]``。"""
    out: list[tuple[float, float]] = []
    for row in pairs or []:
        try:
            if isinstance(row, dict):
                out.append((float(row.get("t_ms", row.get("t", 0.0))) / 1000.0,
                            float(row.get("out_frames", row.get("f", 0.0)))))
            elif len(row) >= 2:
                out.append((float(row[0]) / 1000.0, float(row[1])))
        except (TypeError, ValueError):
            continue
    return out
