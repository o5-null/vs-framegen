"""
线程时间线静态图（PNG）。

每条线程一条泳道，泳道分成上下两层，避免两种信息互相遮盖：
  - 顶部细带（3px）：该刻线程状态 —— Running 绿 / Waiting 深灰 / 其它 黄褐
  - 主体柱子：该刻 CPU 占用率（0..100%）
泳道左侧标线程名、累计 CPU 时间、上下文切换次数。
顶部叠一条总并行度曲线（等效核数），右轴读数。
下方：插件推来的打点（vtrace 事件），每行一个事件名，横条就是它的时长。
下图：每线程累计 CPU 时间条形图，右侧标注主要等待原因。
"""

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Patch
import numpy as np

# 中文标签需要中文字体，否则全是方框
matplotlib.rcParams["font.sans-serif"] = ["Microsoft YaHei", "SimHei", "DejaVu Sans"]
matplotlib.rcParams["axes.unicode_minus"] = False

BG = "#1b1b1b"
FG = "#d0d0d0"
GRID = "#3a3a3a"
ACCENT = "#4ec9b0"
RUN_COL = "#3d8a5f"
ACTIVE_COL = "#2c6b52"
WAIT_COL = "#333333"
READY_COL = "#3a5f8a"
OTHER_COL = "#8a6f2a"
COLORS = ["#569cd6", "#4ec9b0", "#ce9178", "#dcdcaa", "#c586c0",
          "#9cdcfe", "#b5cea8", "#d7ba7d", "#f48771", "#7f9f7f",
          "#e2b0ff", "#86c691"]

STATE_BAND = 0.16          # 泳道顶部状态带占高度比例


def _pad(v, n, fill):
    return (list(v) + [fill] * (n - len(v)))[:n]


def _trace_rows(summary, min_count=1):
    """插件推来的打点，按事件名分组；返回画图需要的行。"""
    tr = summary.get("trace") or {}
    rows = [g for g in (tr.get("lanes") or []) if g["count"] >= min_count]
    # 瞬时判定（cut/dup）排最前，跟交互界面里的顺序一致
    rows.sort(key=lambda g: (g["name"] not in ("cut", "dup"), g["cat"], g["name"]))
    return rows


# 事件颜色：区间事件统一青色，切镜/去重各自给一个醒目色
TRACE_COLS = {"cut": "#f48771", "dup": "#d7ba7d"}


def _draw_trace(ax, rows, label_x, span_s, y_start):
    """打点区画在线程泳道下方（y_start 起往下），每行一个事件名。

    区间事件画横条；瞬时事件（没有时长）画竖线——它是一次判定，不是一段时间。
    """
    row_h, gap = 0.58, 0.16
    y = y_start + 0.1
    for g in rows:
        y0 = y
        evs = g["events"]
        instant = bool(g.get("instant"))
        col = TRACE_COLS.get(g["name"], ACCENT)
        lefts = np.array([e["t_ms"] / 1000.0 for e in evs])
        if instant:
            # 竖线：从行底穿到行顶，宽度按总跨度折算，否则看起来是空的
            w = max(span_s * 0.0006, 1e-5)
            ax.broken_barh(list(zip(lefts - w / 2, np.full(len(lefts), w))),
                           (y0 + 0.06, row_h - 0.12), facecolors=col,
                           alpha=0.9, linewidth=0, zorder=4)
            note = f"{g['name']}   {g['count']} 次"
        else:
            durs = np.array([max(e["dur_ms"], 0.0) / 1000.0 for e in evs])
            floor = max(span_s * 0.0008, 1e-5)
            durs = np.maximum(durs, floor)
            ax.broken_barh(list(zip(lefts, durs)), (y0, row_h), facecolors=col,
                           alpha=0.55, linewidth=0, zorder=3)
            note = f"{g['name']}   {g['count']} 次   中位 {g['median_ms']:.2f} ms"
        ax.text(label_x, y0 + row_h / 2, note,
                color=col, fontsize=8, ha="right", va="center", clip_on=False)
        y = y0 + row_h + gap
    return y - y_start


def plot(summary, out_png, title="mpv threads", min_share=0.004, max_bottom=10):
    lanes = summary["lanes"]
    if not lanes:
        raise RuntimeError("没有可画的线程数据")
    n = summary["samples"]
    dts = summary.get("dt") or [summary["interval_ms"]] * n
    # 时间轴用每格实际间隔累计，采样抖动才不会把曲线拉歪
    edges = np.concatenate([[0.0], np.cumsum(dts)]) / 1000.0
    x0 = edges[:-1]
    widths = np.diff(edges)
    itv = summary["interval_ms"]

    lanes = [l for l in lanes if l["total_busy_ms"] > summary["wall_ms"] * min_share]
    if not lanes:
        lanes = summary["lanes"][:1]
    k = len(lanes)
    trace_rows = _trace_rows(summary)
    trace_h = (len(trace_rows) * 0.74) if trace_rows else 0.0
    row_h = 0.46 if k + len(trace_rows) > 14 else 0.80
    fig_h = max(4.6, row_h * (k + len(trace_rows)) + 3.4)
    fig, (ax, ax2) = plt.subplots(
        2, 1, figsize=(14, fig_h),
        gridspec_kw={"height_ratios": [max(k, 1) * 1.0,
                                       max(2.2, 0.5 * min(k, max_bottom))],
                     "hspace": 0.08},
    )
    fig.patch.set_facecolor(BG)
    for a in (ax, ax2):
        a.set_facecolor(BG)
        a.tick_params(colors=FG, labelsize=8)
        for s in a.spines.values():
            s.set_color(GRID)
        a.grid(True, color=GRID, linewidth=0.5, alpha=0.5)

    total = np.zeros(n)
    HEAD = 1.1                 # 顶部留给并行度曲线的高度（单位=一个泳道）
    for i, l in enumerate(lanes):
        u = np.clip(np.array(_pad(l["util"], n, -1.0), dtype=float), -1, 1) * 100.0
        full = np.clip(np.array(_pad(l["util"], n, -1.0), dtype=float), -1, None) * 100.0
        total += np.clip(full, 0, None)
        ax_name = (f"{l['name']}   {l['total_busy_ms'] / 1000:.2f}s   ctx {l['total_ctx']:.0f}")
        if l.get("anon_count"):
            # 合并泳道的 util 是这一组线程的合计占用率，可能 > 100%，按峰值归一化显示
            scale = max(full.max(), 100.0)
            u = np.clip(full, -1, None) / scale * 100.0
            ax_name = (f"{l['name']}   {l['total_busy_ms'] / 1000:.2f}s   "
                       f"峰值 {l.get('anon_peak_cores', 0):.2f} 核")
        st = _pad(l.get("state", []), n, "GONE")
        y0, y1 = i + HEAD, i + 1.0 + HEAD
        # 倒置坐标轴：y0 在上。状态带贴在泳道顶部，柱子从泳道底部往上长
        band_top, band_bot = y0 + 0.02, y0 + 0.02 + STATE_BAND
        body_bot = y1 - 0.03

        # 泳道底
        ax.add_patch(plt.Rectangle((0, y0), edges[-1], 1.0, facecolor="#1f1f1f",
                                   edgecolor=GRID, linewidth=0.5, zorder=0))
        # 状态带只画"占用率说不出来"的信息：
        # READY(可运行没抢到 CPU) 蓝 / WAITING 灰 / GONE 黄褐；
        # 真在跑的那些格留底色即可 —— 下面的占用率柱本身已经说清楚了。
        for name, col in (("READY", READY_COL), ("WAITING", WAIT_COL),
                          ("GONE", OTHER_COL)):
            mask = np.array([s == name for s in st])
            if not mask.any():
                continue
            ax.bar(x0, np.where(mask, 1.0, 0.0) * STATE_BAND, width=widths,
                   bottom=band_top, align="edge", color=col, linewidth=0, zorder=1)
        # 占用率柱：从泳道底部往上长（y 轴倒置，y 越大越靠下）
        hh = np.clip(u, 0, 100) / 100.0 * (y1 - 0.04 - band_bot - 0.04)
        ax.bar(x0, hh, width=widths, bottom=y1 - 0.04 - hh, align="edge",
               color=COLORS[i % len(COLORS)], linewidth=0, zorder=2)

        ax.text(-0.008 * edges[-1], y0 + 0.52, ax_name,
                color=FG, fontsize=8, ha="right", va="center", clip_on=False)

    # 打点区：线程泳道下方，每行一个事件名（cat 空格 name）
    if trace_rows:
        _draw_trace(ax, trace_rows, -0.008 * edges[-1], edges[-1], k + HEAD + 0.1)
        ax.axhline(k + HEAD + 0.02, color=GRID, linewidth=0.6, zorder=3)

    ax.set_ylim(k + HEAD + trace_h + 0.18, -0.05)
    ax.set_xlim(0, edges[-1])
    ax.set_yticks([])
    ax.set_title("")
    ax.legend(handles=[
        Patch(facecolor=READY_COL, label="Ready(可运行未获CPU)"),
        Patch(facecolor=WAIT_COL, edgecolor=GRID, label="Waiting(阻塞)"),
        Patch(facecolor=OTHER_COL, label="Gone(已退出)"),
    ], loc="lower right", bbox_to_anchor=(0.995, 1.012), ncol=3, frameon=False,
        fontsize=8, labelcolor=FG, handlelength=1.2, columnspacing=1.4)

    # 并行度曲线画在顶部留出的 HEAD 区域里（换算成泳道坐标）
    cores_top = max(total.max() / 100.0 * 1.15, 1.0)
    ycurve = HEAD * 0.92 - (total / 100.0) / cores_top * (HEAD * 0.82)
    ax.fill_between(x0 + widths / 2, ycurve, HEAD * 0.94,
                    color=ACCENT, alpha=0.18, linewidth=0, zorder=4)
    ax.plot(x0 + widths / 2, ycurve, color=ACCENT, linewidth=1.1, zorder=5)
    ax.axhline(HEAD, color=GRID, linewidth=0.6, zorder=3)
    ax.text(0.004, 1.005,
            f"总并行度   峰值 {total.max() / 100.0:.2f} 核 · 均值 {summary['cores']:.2f} 核",
            color=ACCENT, fontsize=8, va="bottom", ha="left",
            transform=ax.transAxes, zorder=6)
    # 标题 / 图例放到图外顶部，避免和并行度曲线、类名挤在一起
    fig.suptitle(
        f"{title} — 并行度均值 {summary['cores']:.2f} 核 | "
        f"{n} 格 × {itv:.0f} ms = {edges[-1]:.2f}s | "
        f"总线程序 {sum(l['total_busy_ms'] for l in lanes) / 1000:.2f}s",
        color=FG, fontsize=10.5, x=0.012, ha="left", y=0.985)

    # ---- 下：累计 CPU + 等待原因 ----
    bot = lanes[:max_bottom]
    names, vals, waits = [], [], []
    for l in bot:
        names.append(l["name"])
        vals.append(l["total_busy_ms"] / 1000.0)
        wp = [(kk, vv) for kk, vv in (l.get("wait_profile") or {}).items()
              if kk and kk != "-"]
        waits.append(", ".join(f"{kk} {vv * 100:.0f}%" for kk, vv in wp[:2]))
    ys = np.arange(len(names))
    ax2.barh(ys, vals, color=[COLORS[i % len(COLORS)] for i in range(len(names))],
             height=0.6, zorder=2)
    ax2.set_yticks(ys)
    ax2.set_yticklabels(names, color=FG, fontsize=8)
    ax2.invert_yaxis()
    ax2.set_xlabel("该线程累计 CPU 时间 (s)", color=FG, fontsize=9)
    xmax = max(vals) if vals else 1
    for y, v, w in zip(ys, vals, waits):
        lbl = f"{v:.2f}s" + (f"   {w}" if w and w != "WrAlertByThreadId 100%" else "")
        ax2.text(v + xmax * 0.012, y, lbl, color="#9a9a9a", fontsize=7.5, va="center")
    ax2.set_xlim(0, xmax * 1.75)

    fig.subplots_adjust(left=0.22, right=0.90, top=0.92, bottom=0.09)
    fig.savefig(out_png, facecolor=BG, dpi=130)
    plt.close(fig)
    return out_png
