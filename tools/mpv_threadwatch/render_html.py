"""
生成可交互的线程时间线 HTML（单个文件，无外部依赖，直接双击打开）。

观感对齐 Chrome DevTools 性能面板：
  - 每条线程一条泳道，横向是时间，泳道高度 = 该刻 CPU 占用率
  - 泳道底色只标出占用率看不出来的状态：Ready(可运行未获CPU) / Waiting / Gone；
    真在跑的格子由彩色占用柱本身表示（柱高 = 该格 CPU 占比）
  - 滚轮缩放时间轴，拖动平移，悬停显示该刻的精确数值
  - 顶部叠加总并行度（等效核数）曲线

数据全部内嵌，不需要起服务。
"""

import json
import html as htmllib

TEMPLATE = """<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<title>__TITLE__</title>
<style>
  :root{
    --bg:#1b1b1b; --fg:#d0d0d0; --grid:#3a3a3a; --run:#2f6b46;
    --wait:#242424; --other:#5a4a1e; --accent:#4ec9b0;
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
  </span>
</header>
<div id="wrap">
  <canvas id="cv"></canvas>
  <div id="tip"></div>
</div>
<div id="hint">滚轮缩放时间轴 · 拖动平移 · 双击复位 · 悬停看该刻详情</div>
<table id="tbl"></table>
<script>
const DATA = __DATA__;
const cv = document.getElementById('cv');
const ctx = cv.getContext('2d');
const tip = document.getElementById('tip');
const wrap = document.getElementById('wrap');

const LANE_H = 46, LANE_GAP = 6, PAD_L = 190, PAD_R = 70, PAD_T = 54, PAD_B = 26;
const COLORS = ['#569cd6','#4ec9b0','#ce9178','#dcdcaa','#c586c0','#9cdcfe',
                '#b5cea8','#d7ba7d','#f48771','#7f9f7f','#e2b0ff','#86c691'];

const n = DATA.samples, itv = DATA.interval_ms;
const totalMs = (DATA.dt && DATA.dt.length === n)
  ? DATA.dt.reduce((a, b) => a + b, 0) : n * itv;
// 每格的起止时间（采样有抖动，按实际间隔铺）
const EDGES = (() => {
  const e = new Float64Array(n + 1);
  for (let i = 0; i < n; i++) e[i + 1] = e[i] + (DATA.dt ? DATA.dt[i] : itv);
  return e;
})();
const laneOf = t => {           // t(ms) -> 格号
  let lo = 0, hi = n;
  while (lo < hi) { const m = (lo + hi) >> 1; if (EDGES[m + 1] <= t) lo = m + 1; else hi = m; }
  return Math.min(n - 1, lo);
};
const lanes = DATA.lanes;
// 插件推来的打点：每行一个事件名，落在所有线程泳道下方，共用同一条时间轴
const traceRows = DATA.trace || [];
const H = PAD_T + (lanes.length + traceRows.length) * (LANE_H + LANE_GAP) + PAD_B;
const TRACE_Y0 = () => PAD_T + lanes.length * (LANE_H + LANE_GAP);

let view = {t0: 0, t1: totalMs};   // 可见时间窗（ms）

function resize(){
  cv.width = Math.floor(cv.clientWidth * devicePixelRatio);
  cv.height = Math.floor(H * devicePixelRatio);
  cv.style.height = H + 'px';
  ctx.setTransform(devicePixelRatio,0,0,devicePixelRatio,0,0);
  draw();
}
const W = () => cv.width / devicePixelRatio;
const plotW = () => W() - PAD_L - PAD_R;
const xOf = t => PAD_L + (t - view.t0) / (view.t1 - view.t0) * plotW();

function draw(){
  const w = W();
  ctx.clearRect(0,0,w,H);
  ctx.fillStyle = '#1b1b1b'; ctx.fillRect(0,0,w,H);

  // 时间刻度
  const span = view.t1 - view.t0;
  const stepMs = niceStep(span, 8);
  ctx.font = '11px system-ui';
  ctx.textAlign = 'center';
  for (let t = Math.ceil(view.t0/stepMs)*stepMs; t <= view.t1; t += stepMs) {
    const x = xOf(t);
    ctx.strokeStyle = '#2a2a2a'; ctx.beginPath();
    ctx.moveTo(x, PAD_T-6); ctx.lineTo(x, H-PAD_B); ctx.stroke();
    ctx.fillStyle = '#7a7a7a';
    ctx.fillText((t/1000).toFixed(t % 1000 ? 1 : 0) + 's', x, H-PAD_B+15);
  }

  // 并行度曲线（顶部区域）
  const topH = PAD_T - 14;
  const sums = sumPer();
  let sumMax = 0; for (let i=0;i<n;i++) if (sums[i] > sumMax) sumMax = sums[i];
  const coresMax = Math.max(1, DATA.cores * 1.6, sumMax);
  ctx.strokeStyle = 'rgba(78,201,176,.85)'; ctx.lineWidth = 1.4;
  ctx.beginPath();
  for (let i=0;i<n;i++){
    const x = xOf((EDGES[i]+EDGES[i+1])/2);
    const y = PAD_T - 10 - (sums[i]/coresMax) * (topH - 10);
    i ? ctx.lineTo(x,y) : ctx.moveTo(x,y);
  }
  ctx.stroke();
  ctx.fillStyle = 'rgba(78,201,176,.10)';
  ctx.lineTo(xOf(EDGES[n]), PAD_T-10); ctx.lineTo(xOf(0), PAD_T-10);
  ctx.closePath(); ctx.fill();
  ctx.fillStyle = '#4ec9b0'; ctx.textAlign='left';
  ctx.fillText('并行度峰值 ' + sumMax.toFixed(2) + ' 核', PAD_L, 16);

  // 泳道
  lanes.forEach((l, li) => {
    const y0 = PAD_T + li*(LANE_H+LANE_GAP);
    // 名字
    ctx.fillStyle = '#d0d0d0'; ctx.textAlign='right'; ctx.font='12px system-ui';
    ctx.fillText(l.name, PAD_L-10, y0+LANE_H/2-4);
    ctx.fillStyle = '#7f7f7f'; ctx.font='11px system-ui';
    // 合并泳道：util 是整组的合计占用率（可 >1），标签改报线程数与峰值核数
    ctx.fillText(l.anon_count
      ? (l.total_busy_ms/1000).toFixed(2)+'s  峰值 '+l.anon_peak_cores.toFixed(2)+' 核'
      : (l.total_busy_ms/1000).toFixed(2)+'s  ctx '+l.total_ctx,
      PAD_L-10, y0+LANE_H/2+11);
    // 归一化尺度：普通泳道 1 核满格，合并泳道按自身峰值满格
    const uScale = l.anon_count ? Math.max(l.anon_peak_cores, 1) : 1;

    // 底色
    ctx.fillStyle = '#242424';
    ctx.fillRect(PAD_L, y0, plotW(), LANE_H);

    // 每段：状态底色 + 占用柱
    const i0 = laneOf(view.t0);
    const i1 = laneOf(view.t1);
    for (let i=i0;i<=i1;i++){
      const x = xOf(EDGES[i]);
      const bw = Math.max(1, xOf(EDGES[i+1]) - x);
      const u = l.util[i] ?? -1;
      const st = l.state[i] || '';
      // 状态只画"占用率说不出来"的那几种：Ready / Waiting / Gone
      if (st === 'READY') ctx.fillStyle='#1e3a52';
      else if (st === 'WAITING') ctx.fillStyle='#242424';
      else if (st === 'GONE') ctx.fillStyle='#3a2f18';
      else ctx.fillStyle='#1c1c1c';
      ctx.fillRect(x,y0,bw,LANE_H);
      if (u > 0) {
        ctx.fillStyle = COLORS[li % COLORS.length];
        const h = Math.max(1, Math.min(u, uScale) / uScale * (LANE_H-4));
        ctx.fillRect(x, y0+LANE_H-h, Math.max(1,bw-0.4), h);
      }
    }
    ctx.strokeStyle = '#333'; ctx.strokeRect(PAD_L+.5, y0+.5, plotW()-1, LANE_H-1);
  });

  // 打点行：横条就是事件时长，零时长的给 1px 宽，否则看不见
  const floorMs = Math.max(totalMs * 0.0008, 0.01);
  traceRows.forEach((g, gi) => {
    const y0 = TRACE_Y0() + gi * (LANE_H + LANE_GAP);
    ctx.fillStyle = '#242424';
    ctx.fillRect(PAD_L, y0, plotW(), LANE_H);
    ctx.fillStyle = '#4ec9b0'; ctx.textAlign='right'; ctx.font='12px system-ui';
    ctx.fillText(g.name, PAD_L-10, y0+LANE_H/2-4);
    ctx.fillStyle = '#7f7f7f'; ctx.font='11px system-ui';
    ctx.fillText(g.count+' 次  中位 '+g.median_ms.toFixed(2)+' ms', PAD_L-10, y0+LANE_H/2+11);
    // 时长按行高归一化：这一行里最长的事件占满，便于看相对长短
    let dmax = 0;
    for (const e of g.events) dmax = Math.max(dmax, e[1]);
    const hScale = dmax > 0 ? (LANE_H-8)/dmax : 0;
    ctx.fillStyle = 'rgba(78,201,176,.62)';
    for (const [t, d] of g.events){
      const x = xOf(t);
      const w0 = Math.max(1, xOf(t+Math.max(d, 0)) - x);
      const h0 = d > 0 ? Math.max(2, d*hScale) : 3;
      ctx.fillRect(x, y0+LANE_H-h0-4, d > 0 ? Math.max(w0,1) : Math.max(1,floorMs/totalMs*plotW()), h0);
    }
    ctx.strokeStyle = '#333'; ctx.strokeRect(PAD_L+.5, y0+.5, plotW()-1, LANE_H-1);
  });

  document.getElementById('meta').textContent =
    `${DATA.samples} 格 × ${DATA.interval_ms.toFixed(0)} ms = ${(totalMs/1000).toFixed(2)}s · `
    + `并行度均值 ${DATA.cores.toFixed(2)} 核 · pid ${DATA.pid} · TSC ${DATA.ticks_per_ns.toFixed(2)} ticks/ns`;
}

function sumPer(){
  const s = new Float64Array(n);
  for (const l of lanes)
    for (let i=0;i<n;i++) s[i] += Math.max(0, l.util[i] ?? 0);
  return s;
}

function niceStep(span, want){
  const raw = span / want;
  const p = Math.pow(10, Math.floor(Math.log10(raw)));
  for (const m of [1,2,5,10]) if (raw <= m*p) return m*p;
  return 10*p;
}

// ---- 交互 ----
let drag = null;
cv.addEventListener('mousedown', e => { drag = {x:e.clientX, v0:view.t0, v1:view.t1}; });
window.addEventListener('mouseup', () => { drag = null; });
cv.addEventListener('mousemove', e => {
  const r = cv.getBoundingClientRect();
  const px = e.clientX - r.left;
  if (drag){
    const dt = (drag.x - e.clientX) / plotW() * (drag.v1-drag.v0);
    view.t0 = drag.v0 + dt; view.t1 = drag.v1 + dt;
    clampView(); draw(); return;
  }
  if (px < PAD_L || px > W()-PAD_R) { tip.style.display='none'; return; }
  const t = view.t0 + (px-PAD_L)/plotW()*(view.t1-view.t0);
  const i = laneOf(t);
  const li = Math.floor((e.clientY - r.top - PAD_T) / (LANE_H+LANE_GAP));
  tip.style.display = 'block';
  tip.style.left = Math.min(px + 14, W()-260) + 'px';
  tip.style.top = (e.clientY - r.top + 12) + 'px';
  let txt = `t = ${(t/1000).toFixed(3)} s  (第 ${i} 格)\\n总体并行度 ${sumPer()[i].toFixed(2)} 核`;
  const l = lanes[li];
  if (l) txt += `\\n\\n${l.name}\\n  CPU ${((l.util[i]??-1)*100).toFixed(0)}%  `
    + `状态 ${l.state[i]}  等待 ${l.wait[i]||'-'}\\n  切换 ${l.ctx[i]} 次`;
  const g = traceRows[li - lanes.length];
  if (g){
    // 该时间窗内的打点事件：报条数、中位、以及最接近光标的那一条
    const lo = EDGES[i], hi = EDGES[i+1];
    const hit = g.events.filter(e => e[0] >= lo && e[0] < hi);
    txt += `\\n\\n${g.name}（本格 ${hit.length} 条）`;
    for (const e of hit.slice(0, 4))
      txt += `\\n  +${e[0].toFixed(1)} ms  ${e[1].toFixed(2)} ms`;
  }
  tip.textContent = txt;
});
cv.addEventListener('wheel', e => {
  e.preventDefault();
  const r = cv.getBoundingClientRect();
  const px = Math.min(Math.max(e.clientX - r.left, PAD_L), W()-PAD_R);
  const f = e.deltaY > 0 ? 1.25 : 0.8;
  const anchor = view.t0 + (px-PAD_L)/plotW()*(view.t1-view.t0);
  view.t0 = anchor - (anchor-view.t0)*f;
  view.t1 = anchor + (view.t1-anchor)*f;
  clampView(); draw();
}, {passive:false});
cv.addEventListener('dblclick', () => { view={t0:0,t1:totalMs}; draw(); });

function clampView(){
  const span = Math.min(view.t1-view.t0, totalMs);
  if (span < itv*4) { const c=(view.t0+view.t1)/2; view.t0=c-itv*2; view.t1=c+itv*2; }
  const s = view.t1-view.t0;
  if (view.t0 < 0){ view.t0=0; view.t1=s; }
  if (view.t1 > totalMs){ view.t1=totalMs; view.t0=totalMs-s; }
  if (view.t0 < 0) view.t0 = 0;
}

// ---- 表格 ----
(function table(){
  const t = document.getElementById('tbl');
  const maxBusy = Math.max(...lanes.map(l=>l.total_busy_ms), 1);
  const tot = lanes.reduce((a,l)=>a+l.total_busy_ms,0) || 1;
  let h = '<tr><th>线程</th><th>累计 CPU</th><th>占比</th><th></th>'
        + '<th>上下文切换</th><th>主要等待原因</th></tr>';
  for (const l of lanes){
    const wp = Object.entries(l.wait_profile || {}).filter(([k])=>k && k!=='-').slice(0,3)
      .map(([k,v])=>`${k} ${(v*100).toFixed(0)}%`).join(', ') || '-';
    const wpx = (l.total_busy_ms/maxBusy*160).toFixed(0);
    h += `<tr><td>${l.name}</td>`
       + `<td class="num">${(l.total_busy_ms/1000).toFixed(3)}s</td>`
       + `<td class="num">${(l.total_busy_ms/tot*100).toFixed(1)}%</td>`
       + `<td><span class="bar" style="width:${wpx}px"></span></td>`
       + `<td class="num">${l.total_ctx}</td><td>${wp}</td></tr>`;
  }
  t.innerHTML = h;
  if (traceRows.length){
    let h2 = '<tr><th>打点事件</th><th>次数</th><th>中位</th><th></th>'
           + '<th colspan="2">合计</th></tr>';
    const dmax = Math.max(...traceRows.map(g=>g.median_ms), 0.001);
    for (const g of traceRows){
      h2 += `<tr><td>${g.cat} / ${g.name}</td>`
          + `<td class="num">${g.count}</td>`
          + `<td class="num">${g.median_ms.toFixed(2)} ms</td>`
          + `<td><span class="bar" style="width:${(g.median_ms/dmax*160).toFixed(0)}px"></span></td>`
          + `<td colspan="2">${(g.events.reduce((a,e)=>a+e[1],0)/1000).toFixed(3)}s</td></tr>`;
    }
    t.insertAdjacentHTML('afterend', '<table>'+h2+'</table>');
  }
})();

window.addEventListener('resize', resize);
resize();
</script>
</body>
</html>
"""


def render(summary, out_html, title="mpv threads", min_share=0.002):
    lanes = [l for l in summary["lanes"]
             if l["total_busy_ms"] > summary["wall_ms"] * min_share]
    if not lanes:
        lanes = summary["lanes"][:1]
    # 只保留画图需要的字段，减小 HTML 体积
    slim = {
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
    # 插件打点：只带画图需要的字段
    tr = summary.get("trace") or {}
    rows = sorted((tr.get("lanes") or []), key=lambda g: (g["cat"], g["name"]))
    slim["trace"] = [{
        "name": g["name"],
        "cat": g["cat"],
        "count": g["count"],
        "median_ms": round(g["median_ms"], 3),
        "events": [[round(e["t_ms"], 3), round(max(e["dur_ms"], 0.0), 3)]
                   for e in g["events"]],
    } for g in rows] if rows else []
    data = json.dumps(slim, ensure_ascii=False, separators=(",", ":"))
    out = (TEMPLATE
           .replace("__TITLE__", htmllib.escape(title))
           .replace("__DATA__", data))
    with open(out_html, "w", encoding="utf-8") as f:
        f.write(out)
    return out_html
