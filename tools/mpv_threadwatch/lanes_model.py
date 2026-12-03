"""
mpv_threadwatch 的"打点泳道"模型：事件分类、合并、排序、默认顺序。

这个镜头调的是**滤镜管线**，不是线程占用，所以打点泳道是主体：
    编解码 → VS 脚本 → VS 插件 → 原生滤镜（playkit）→ 旁路打点
GPU/显存/PCIe 走普通泳道（group="metric"），可以和别的组一起拖。

分组只认 cat + name：
    cat "mpv"                        -> codec  （mpv 编解码，收成一条泳道）
    cat "vpy"/"vs"/"vapoursynth"     -> vpy    （VS 脚本侧耗时）
    cat "vfg"                        -> vfg    （vs-dlssg 帧生成插件）
    cat "sr"                         -> vsr    （vs-dlssg 超分插件）
    cat "pk"                         -> native （mpv 原生滤镜 vf_playkit）
    cat "gpu"/"vram"/"pcie"          -> metric （外部采样，普通泳道）
    其它                              -> other

合并开关：把同一组里的所有打点按时间着色（区间图着色），互不重叠的落同一行，
所以合并后**行数 = 该组此刻的并行度**。渲染与合并互不依赖，可以直接单测。
"""

# 组顺序 = 从上到下的默认顺序；用户拖过之后以保存的顺序为准。
GROUPS = [
    ("codec", "编解码"),
    ("vpy", "VS 脚本"),
    ("vfg", "VS 帧生成"),
    ("vsr", "VS 超分"),
    ("native", "原生滤镜"),
    ("other", "其它打点"),
    ("metric", "GPU/显存/PCIe"),
    ("thread", "线程"),
]

CATEGORY = {
    "mpv": "codec",
    "vpy": "vpy",
    "vs": "vpy",
    "vapoursynth": "vpy",
    "vfg": "vfg",
    "sr": "vsr",
    "pk": "native",
    "gpu": "metric",
    "vram": "metric",
    "pcie": "metric",
}

GROUP_RANK = {g: i for i, (g, _l) in enumerate(GROUPS)}
GROUP_LABEL = {g: l for g, l in GROUPS}


def group_of(cat, name=""):
    """事件 -> 组名。name 里带组前缀（"pk/submit"）时以前缀为准。"""
    if name and "/" in name:
        head = name.split("/", 1)[0]
        if head in CATEGORY:
            return CATEGORY[head]
    return CATEGORY.get((cat or "").lower(), "other")


def group_label(group):
    return GROUP_LABEL.get(group, group)


def group_rank(group):
    return GROUP_RANK.get(group, len(GROUPS))


def build_trace(trace_summary, merge_parallel=False):
    """vgtrace.summary() -> 前端用的 trace 行。

    1) 每行补 group / label，并按组 + 名字排好默认顺序；
    2) merge_parallel=True 时**把同一组里的所有打点合并**成若干条泳道：
       互不重叠的事件落同一行（区间图着色），所以行数 = 该组的峰值并行度。
       合并行带 parts（按打点名分段上色），逐条名字的信息不会丢。
    """
    lanes = list((trace_summary or {}).get("lanes") or [])
    lanes.sort(key=lambda g: (group_rank(group_of(g.get("cat"), g.get("name"))),
                              g.get("name") or ""))
    rows = []
    by_group = {}          # group -> [row]，只收区间事件行，合并用
    for g in lanes:
        group = group_of(g.get("cat"), g.get("name"))
        instant = bool(g.get("instant"))
        base = {
            "name": g["name"],
            "cat": g["cat"],
            "group": group,
            "label": group_label(group),
            "count": g["count"],
            "median_ms": round(g.get("median_ms") or 0.0, 3),
            "instant": instant,
        }
        if instant:
            # 瞬时事件（cut/dup）永远待在标记带里，不参与合并
            base["events"] = _pack_events(g)
            rows.append(base)
            continue
        base["events"] = _pack_events({"events": g["events"], "instant": False})
        if merge_parallel:
            by_group.setdefault(group, []).append(base)
        else:
            base["base"] = g["name"]
            base["adj"] = 0
            rows.append(base)

    for group in sorted(by_group, key=group_rank):
        bars = by_group[group]
        if len(bars) <= 1:
            # 组里只有一摊打点，合并等于不合并，别给名字加噪音
            if bars:
                bars[0]["base"] = bars[0]["name"]
                bars[0]["adj"] = 0
                rows.append(bars[0])
            continue
        label = group_label(group)
        for k, bucket in enumerate(_merge_parallel(bars)):
            parts, events = [], []
            for row, ev in bucket:
                events.append(ev)
                if parts and parts[-1]["name"] == row["name"]:
                    parts[-1]["events"].append(ev)
                else:
                    parts.append({"name": row["name"], "cat": row["cat"],
                                  "events": [ev]})
            durs = sorted(e[1] for e in events if e[1] > 0)
            med = durs[len(durs) // 2] if durs else 0.0
            rows.append({
                "name": f"{label} {k + 1}",
                "cat": bars[0]["cat"],
                "group": group,
                "label": label,
                "count": len(events),
                "median_ms": round(med, 3),
                "instant": False,
                "events": events,
                "parts": parts,
                "base": group,
                "adj": k,
                "merged": True,
            })
    return rows


def _merge_parallel(bars, max_rows=6):
    """把一个组里的全部打点按时间着色成若干"并行行"。

    bars 里每行是 {name, cat, events:[[t_ms,dur_ms],...]}；返回
    [[(row, event), ...], ...]，每个子列表就是一条合并后的泳道。
    """
    ticks = []
    for row in bars:
        for ev in row["events"]:
            ticks.append((ev[0], ev[0] + (ev[1] or 0.0), row, ev))
    ticks.sort(key=lambda x: x[0])
    rows_end, buckets = [], []
    for t0, t1, row, ev in ticks:
        for i, end in enumerate(rows_end):
            if t0 >= end - 1e-9:
                rows_end[i] = t1
                buckets[i].append((row, ev))
                break
        else:
            if len(buckets) < max_rows:
                rows_end.append(t1)
                buckets.append([(row, ev)])
            else:
                buckets[-1].append((row, ev))
                rows_end[-1] = max(rows_end[-1], t1)
    return buckets


def _pack_events(g):
    """统一 events 形状：[t_ms, dur_ms(, args)]；瞬时事件时长记 0 但保留 args。"""
    if g.get("instant"):
        return [[round(e["t_ms"], 2), 0.0, e.get("args") or {}] for e in g["events"]]
    return [[round(e["t_ms"], 2), round(max(e["dur_ms"], 0.0), 3)]
            for e in g["events"]]


# 前端首次运行写进 localStorage 的默认顺序
DEFAULT_ORDER = [g for g, _l in GROUPS]
