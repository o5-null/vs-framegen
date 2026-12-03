"""指标行（进程 / GPU / 编解码）的统一构造。

GUI 实时视图（app/main.py）与 CLI 静态导出（watch.py）必须画出同一套指标：
名字、分组、颜色类别、单位都要一致。以前两边各写一份，改一处容易漏另一处，
这里收敛成唯一实现。

行结构沿用前端约定：
    {name, cat, group, label, unit, track:[[ms, value], ...]}

`cat` 决定前端配色（rows.js / hover.js 的 metricColor）：
    cpu  -> 进程 CPU / 内存 / 磁盘
    gpu  -> GPU 占用 / 显存 / 编解码单元
    pcie -> PCIe 收发
    mpv  -> 编解码节拍
"""

import lanes_model
import metrics_gpu

PROC_COLS = (
    ("cpu", "进程 CPU", "核"),
    ("rss_mb", "进程内存", "MiB"),
    ("io_r_mbs", "进程读盘", "MB/s"),
    ("io_w_mbs", "进程写盘", "MB/s"),
)


def _metric_row(name, cat, unit, track, group="metric", info=None):
    row = {
        "name": name,
        "cat": cat,
        "group": group,
        "label": lanes_model.group_label(group),
        "unit": unit,
        "track": track,
    }
    if info:
        row["info"] = info
    return row


def proc_rows(step, now_ms):
    """一次进程采样 -> 若干单点指标行（供 GUI 逐次累积）。"""
    rows = []
    t = round(float(now_ms), 1)
    for key, label, unit in PROC_COLS:
        if key not in step:
            continue
        rows.append(_metric_row(label, "cpu", unit,
                                [[t, round(float(step[key]), 3)]]))
    return rows


def gpu_rows(tracks, t_offset_ms=0.0):
    """dmon 的整条轨道 -> 指标行。

    `tracks` 是 {列名: [[ms, value], ...]}。dmon 的横坐标相对它自己的首个样本，
    `t_offset_ms` 用于把它平移到采样起点（目前 GUI/CLI 都传 0，保持既有行为）。
    """
    rows = []
    off = float(t_offset_ms or 0.0)
    for name in metrics_gpu.COL_NAMES:
        pts = tracks.get(name) or []
        if not pts:
            continue
        if off:
            pts = [[round(float(t) + off, 1), v] for t, v in pts]
        rows.append(_metric_row(
            metrics_gpu.LABELS.get(name, name),
            "pcie" if name in ("rxpci", "txpci") else "gpu",
            metrics_gpu.UNITS.get(name, ""),
            pts,
        ))
    return rows


def codec_row(fps, codec, dec_drop, now_ms):
    """mpv 编解码节拍：一条单点轨，info 里带 fps / 编码器 / 丢帧。

    mpv IPC 不暴露单帧解码耗时，所以画的是"每帧节拍"（1000/fps）；真正的解码
    负载看 GPU 组里的 NVDEC %。没有 fps 时返回 None（不出一行空轨）。
    """
    if not fps:
        return None
    info = "%.2f fps" % float(fps)
    if codec:
        info = "%s  %s" % (codec, info)
    if dec_drop:
        info += "  丢帧 %d" % int(dec_drop)
    return _metric_row(
        "帧间隔", "mpv", "ms",
        [[round(float(now_ms), 1), round(1000.0 / float(fps), 3)]],
        group="codec", info=info,
    )
