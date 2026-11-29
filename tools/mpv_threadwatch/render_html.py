"""
生成可交互的线程时间线 HTML（单个文件，无外部依赖，直接双击打开）。

渲染逻辑在 timeline.js（与桌面 GUI 共用同一份），这里只负责把它的源码
内联进页面、再把数据序列化进 DATA。这样静态导出和 GUI 实时视图的画法
不会漂移。

观感对齐 Chrome DevTools 性能面板：
  - 每条线程一条泳道，横向是时间，泳道高度 = 该刻 CPU 占用率
  - 泳道底色只标出占用率看不出来的状态：Ready(可运行未获CPU) / Waiting / Gone；
    真在跑的格子由彩色占用柱本身表示（柱高 = 该格 CPU 占比）
  - 滚轮缩放时间轴，拖动平移，悬停显示该刻的精确数值
  - 顶部叠加总并行度（等效核数）曲线
"""

import json
import html as htmllib
import os

HERE = os.path.dirname(os.path.abspath(__file__))
TIMELINE_JS = os.path.join(HERE, "timeline.js")

PAGE = """<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<title>__TITLE__</title>
<style>
  :root{
    --bg:#1b1b1b; --fg:#d0d0d0; --grid:#3a3a3a; --accent:#4ec9b0;
  }
  *{box-sizing:border-box}
  body{margin:0;background:var(--bg);color:var(--fg);
       font:13px/1.4 "Microsoft YaHei",system-ui,sans-serif}
  header{padding:10px 14px;border-bottom:1px solid var(--grid);
         display:flex;gap:16px;align-items:baseline;flex-wrap:wrap}
  h1{font-size:14px;margin:0;font-weight:600}
  .meta{color:#8a8a8a;font-size:12px}
  .legend{display:flex;gap:12px;font-size:12px;color:#a8a8a8;margin-left:auto}
  .sw{display:inline-block;width:11px;height:11px;border-radius:2px;
      vertical-align:-1px;margin-right:5px}
  #wrap{position:relative}
  canvas{display:block;width:100%;cursor:crosshair}
  #tip{position:absolute;pointer-events:none;background:#2b2b2b;
       border:1px solid var(--grid);border-radius:4px;padding:6px 9px;
       font-size:12px;white-space:pre;display:none;z-index:10;
       box-shadow:0 4px 14px #0009}
  #hint{padding:6px 14px;color:#777;font-size:12px;border-top:1px solid var(--grid)}
  table{border-collapse:collapse;font-size:12px;margin:0 14px 18px}
  th,td{padding:4px 10px;text-align:left;border-bottom:1px solid #2c2c2c}
  th{color:#9a9a9a;font-weight:500}
  td.num{text-align:right;font-variant-numeric:tabular-nums}
  .bar{height:8px;background:var(--accent);border-radius:2px;display:inline-block}
</style>
</head>
<body>
<header>
  <h1>__TITLE__</h1>
  <span class="meta" id="meta"></span>
  <span class="legend">
    <span><i class="sw" style="background:#1e3a52;border:1px solid #456"></i>Ready(可运行未获CPU)</span>
    <span><i class="sw" style="background:#242424;border:1px solid #444"></i>Waiting(阻塞)</span>
    <span><i class="sw" style="background:#3a2f18;border:1px solid #5a4a1e"></i>Gone(已退出)</span>
    <span><i class="sw" style="background:#4ec9b0"></i>并行度</span>
    <span><i class="sw" style="background:#f48771"></i>cut 切镜</span>
    <span><i class="sw" style="background:#d7ba7d"></i>dup 去重</span>
  </span>
</header>
<div id="wrap">
  <canvas id="cv"></canvas>
  <div id="tip"></div>
</div>
<div id="hint">滚轮缩放时间轴 · 拖动平移 · 双击跟随最新 · 悬停看该刻详情（切镜/去重标记在泳道上方的标记带里）</div>
<table id="tbl"></table>
<script>
__TIMELINE_JS__
</script>
<script>
const DATA = __DATA__;
Timeline.mount(DATA);
</script>
</body>
</html>
"""


def slim(summary, min_share=0.002):
    """把采样器 summary 裁成画图需要的字段。"""
    lanes = [l for l in summary["lanes"]
             if l["total_busy_ms"] > summary["wall_ms"] * min_share]
    if not lanes:
        lanes = summary["lanes"][:1]
    out = {
        "pid": summary["pid"],
        "samples": summary["samples"],
        "interval_ms": summary["interval_ms"],
        "dt": summary.get("dt", []),
        "wall_ms": summary["wall_ms"],
        "ticks_per_ns": summary["ticks_per_ns"],
        "cores": summary["cores"],
        "lanes": [{
            "tid": l["tid"],
            "name": l["name"],
            "total_busy_ms": round(l["total_busy_ms"], 3),
            "total_ctx": l["total_ctx"],
            "util": [round(x, 4) for x in l["util"]],
            "state": l["state"],
            "wait": l["wait"],
            "ctx": l["ctx"],
            "anon_count": l.get("anon_count", 0),
            "anon_peak_cores": round(l.get("anon_peak_cores", 0.0), 3),
            "wait_profile": {k: round(v, 4) for k, v in
                             (l.get("wait_profile") or {}).items()},
        } for l in lanes],
    }
    tr = summary.get("trace") or {}
    rows = sorted((tr.get("lanes") or []),
                  key=lambda g: (g["name"] != "cut", g["name"] != "dup", g["cat"], g["name"]))
    out["trace"] = [{
        "name": g["name"],
        "cat": g["cat"],
        "count": g["count"],
        "median_ms": round(g["median_ms"], 3),
        "instant": bool(g.get("instant")),
        "events": ([[round(e["t_ms"], 3), 0.0, e.get("args") or {}] for e in g["events"]]
                   if g.get("instant")
                   else [[round(e["t_ms"], 3), round(max(e["dur_ms"], 0.0), 3)]
                         for e in g["events"]]),
    } for g in rows] if rows else []
    return out


def render(summary, out_html, title="mpv threads", min_share=0.002):
    with open(TIMELINE_JS, encoding="utf-8") as f:
        js = f.read()
    data = json.dumps(slim(summary, min_share), ensure_ascii=False,
                      separators=(",", ":"))
    out = (PAGE
           .replace("__TITLE__", htmllib.escape(title))
           .replace("__TIMELINE_JS__", js)
           .replace("__DATA__", data))
    with open(out_html, "w", encoding="utf-8") as f:
        f.write(out)
    return out_html
