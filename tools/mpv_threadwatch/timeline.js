"use strict";
/* 线程时间线渲染器：静态导出的 HTML 与桌面 GUI 共用同一份代码。
 *
 *   Timeline.mount(DATA)       一次性挂载（静态页，数据全在 DATA 里）
 *   Timeline.push(tick)        增量追加（GUI 实时，每批只带新增格）
 *   Timeline.setTrace(rows)    替换插件打点行
 *   Timeline.setFollow(bool)   是否吸附到最新时刻
 *   Timeline.setProgress(mode) 进度跟谁走：'off' / 'live'（像 Chrome，一直刷新到最新）
 *                              / 'playback'（跟着 mpv 播放位置）
 *   Timeline.setMedia(m)       当前媒体状态 {pos, speed, pause}，playback 模式要用
 *
 * 观感对齐 Chrome DevTools 性能面板：每条线程一条泳道，横向时间，
 * 柱高 = 该格 CPU 占比；底色只标占用率看不出来的状态（Ready/Waiting/Gone）。
 */
const Timeline = (() => {
  const LANE_H = 46, LANE_GAP = 6, ROW = LANE_H + LANE_GAP;
  // 顶部留一条 16px 的事件标记带：切镜/去重这种"瞬时"判定画成竖线，不占泳道
  const MARK_H = 16;
  const PAD_L = 190, PAD_R = 70, PAD_T = 54, PAD_B = 26;
  const COLORS = ['#569cd6', '#4ec9b0', '#ce9178', '#dcdcaa', '#c586c0', '#9cdcfe',
                  '#b5cea8', '#d7ba7d', '#f48771', '#7f9f7f', '#e2b0ff', '#86c691'];

  let D = null;            // 数据模型（静态页直接用传入对象，GUI 里持续增长）
  let cv = null, g = null, tipEl = null;
  let edges = new Float64Array(2);
  let view = { t0: 0, t1: 1 };
  let follow = false;
  let spanMs = 10000;      // 实时模式的可见窗宽
  let drag = null;
  let pendingTable = 0;
  // 进度模式：off 手动；live 吸附最新（Chrome 那样一直刷新）；playback 跟着 mpv 播放位置
  let progress = 'live';
  let media = null;        // {pos, speed, pause, wall_ms, perf}
  let rafId = 0;

  const W = () => cv.width / devicePixelRatio;
  const plotW = () => Math.max(10, W() - PAD_L - PAD_R);
  const xOf = t => PAD_L + (t - view.t0) / Math.max(1e-9, view.t1 - view.t0) * plotW();
  const totalMs = () => (edges.length > 1 ? edges[edges.length - 1] : 0);

  function rebuildEdges() {
    const n = D.samples | 0;
    const dt = D.dt || [];
    const e = new Float64Array(n + 1);
    for (let i = 0; i < n; i++) e[i + 1] = e[i] + (dt[i] || D.interval_ms || 10);
    edges = e;
  }

  /** t(ms) -> 格号 */
  function laneOf(t) {
    let lo = 0, hi = edges.length - 1;
    while (lo < hi) { const m = (lo + hi) >> 1; if (edges[m + 1] <= t) lo = m + 1; else hi = m; }
    return Math.max(0, Math.min(edges.length - 2, lo));
  }

  function height() {
    const rows = D.lanes.length + barRows().length;
    return PAD_T + bandH() + rows * ROW + PAD_B;
  }
  // 打点行放最上面：实时调试时插件阶段比次要线程更值得看，也免受滚动影响。
  // 瞬时事件（cut/dup）不占行，统一画在曲线下面那条 16 px 的标记带里。
  const barRows = () => D.trace.filter(isBarRow);
  const markRows = () => D.trace.filter(r => !isBarRow(r));
  function isBarRow(row) { return !row.instant; }
  const bandH = () => (markRows().length ? MARK_H : 0);
  const traceY = (gi) => PAD_T + bandH() + gi * ROW;
  const laneY = (li) => PAD_T + bandH() + (barRows().length + li) * ROW;

  function niceStep(span, want) {
    const raw = span / want;
    const p = Math.pow(10, Math.floor(Math.log10(Math.max(raw, 1e-9))));
    for (const m of [1, 2, 5, 10]) if (raw <= m * p) return m * p;
    return 10 * p;
  }

  function sumPer() {
    const n = D.samples | 0;
    const s = new Float64Array(n);
    for (const l of D.lanes)
      for (let i = 0; i < n; i++) {
        const u = l.util[i];
        if (u > 0) s[i] += u;
      }
    return s;
  }

  // ---- 画 ----

  function resize() {
    cv.width = Math.floor(cv.clientWidth * devicePixelRatio);
    cv.height = Math.floor(height() * devicePixelRatio);
    cv.style.height = height() + 'px';
    g.setTransform(devicePixelRatio, 0, 0, devicePixelRatio, 0, 0);
    draw();
  }

  function draw() {
    if (!D) return;
    const w = W(), H = height(), tm = totalMs();
    g.clearRect(0, 0, w, H);
    g.fillStyle = '#1b1b1b'; g.fillRect(0, 0, w, H);

    // 时间刻度
    const span = Math.max(1e-6, view.t1 - view.t0);
    const stepMs = niceStep(span, 8);
    g.font = '11px system-ui'; g.textAlign = 'center';
    for (let t = Math.ceil(view.t0 / stepMs) * stepMs; t <= view.t1; t += stepMs) {
      const x = xOf(t);
      if (x < PAD_L - 1 || x > w - PAD_R + 1) continue;
      g.strokeStyle = '#2a2a2a'; g.beginPath();
      g.moveTo(x, PAD_T - 6); g.lineTo(x, H - PAD_B); g.stroke();
      g.fillStyle = '#7a7a7a';
      g.fillText((t / 1000).toFixed(t % 1000 ? 1 : 0) + 's', x, H - PAD_B + 15);
    }

    // 顶部并行度曲线
    const sums = sumPer();
    let sumMax = 0;
    for (let i = 0; i < sums.length; i++) if (sums[i] > sumMax) sumMax = sums[i];
    const coresMax = Math.max(1, (D.cores || 0) * 1.6, sumMax);
    const topH = PAD_T - 14;
    g.beginPath();
    for (let i = 0; i < sums.length; i++) {
      const x = xOf((edges[i] + edges[i + 1]) / 2);
      const y = PAD_T - 10 - (sums[i] / coresMax) * (topH - 10);
      i ? g.lineTo(x, y) : g.moveTo(x, y);
    }
    g.strokeStyle = 'rgba(78,201,176,.85)'; g.lineWidth = 1.4; g.stroke();
    g.lineTo(xOf(tm), PAD_T - 10); g.lineTo(xOf(0), PAD_T - 10); g.closePath();
    g.fillStyle = 'rgba(78,201,176,.10)'; g.fill();
    g.fillStyle = '#4ec9b0'; g.textAlign = 'left'; g.font = '11px system-ui';
    g.fillText('并行度峰值 ' + sumMax.toFixed(2) + ' 核', PAD_L, 16);

    // 事件标记带：切镜/去重是瞬时判定，画成竖线比塞进泳道清楚，也不会被 4 px 柱子淹掉
    const mr = markRows();
    if (mr.length) {
      const bandY = PAD_T;
      g.fillStyle = '#1f1f1f'; g.fillRect(PAD_L, bandY, plotW(), MARK_H);
      const cols = { cut: '#f48771', dup: '#d7ba7d' };
      let i = 0;
      for (const row of mr) {
        const col = cols[row.name] || '#9cdcfe';
        g.strokeStyle = col; g.fillStyle = col;
        for (const ev of row.events) {
          const t = ev[0];
          if (t < view.t0 || t > view.t1) continue;
          const x = Math.round(xOf(t)) + 0.5;
          g.globalAlpha = row.name === 'dup' ? 0.55 : 0.9;
          g.beginPath(); g.moveTo(x, bandY + 2); g.lineTo(x, bandY + MARK_H - 2); g.stroke();
          g.globalAlpha = 1;
        }
        // 图例：每类一条，按行号错开一点，避免重叠
        g.globalAlpha = 0.95;
        g.fillRect(PAD_L + 6 + i * 78, bandY + 5, 2, MARK_H - 10);
        g.font = '10px system-ui'; g.textAlign = 'left';
        g.fillText(row.name + ' ' + row.count, PAD_L + 12 + i * 78, bandY + MARK_H - 4);
        g.globalAlpha = 1;
        i++;
      }
      g.strokeStyle = '#333'; g.strokeRect(PAD_L + .5, bandY + .5, plotW() - 1, MARK_H - 1);
    }

    // 线程泳道
    const i0 = laneOf(view.t0), i1 = laneOf(view.t1);
    D.lanes.forEach((l, li) => {
      const y0 = laneY(li);
      g.textAlign = 'right'; g.font = '12px system-ui'; g.fillStyle = '#d0d0d0';
      g.fillText(l.name, PAD_L - 10, y0 + LANE_H / 2 - 4);
      g.font = '11px system-ui'; g.fillStyle = '#7f7f7f';
      g.fillText(l.anon_count
        ? (l.total_busy_ms / 1000).toFixed(2) + 's  峰值 ' + (l.anon_peak_cores || 0).toFixed(2) + ' 核'
        : (l.total_busy_ms / 1000).toFixed(2) + 's  ctx ' + Math.round(l.total_ctx || 0),
        PAD_L - 10, y0 + LANE_H / 2 + 11);

      g.fillStyle = '#242424';
      g.fillRect(PAD_L, y0, plotW(), LANE_H);

      // 合并泳道的 util 是整组合计（可 >1），按自身峰值归一化
      const uScale = l.anon_count ? Math.max(l.anon_peak_cores || 1, 1) : 1;
      for (let i = i0; i <= i1; i++) {
        const x = xOf(edges[i]);
        const bw = Math.max(1, xOf(edges[i + 1]) - x);
        const u = l.util[i];
        const st = l.state[i] || '';
        if (st === 'READY') g.fillStyle = '#1e3a52';
        else if (st === 'WAITING') g.fillStyle = '#242424';
        else if (st === 'GONE') g.fillStyle = '#3a2f18';
        else g.fillStyle = '#1c1c1c';
        g.fillRect(x, y0, bw, LANE_H);
        if (u > 0) {
          g.fillStyle = COLORS[li % COLORS.length];
          const h = Math.max(1, Math.min(u, uScale) / uScale * (LANE_H - 4));
          g.fillRect(x, y0 + LANE_H - h, Math.max(1, bw - 0.4), h);
        }
      }
      g.strokeStyle = '#333';
      g.strokeRect(PAD_L + .5, y0 + .5, plotW() - 1, LANE_H - 1);
    });

    // 插件打点行（只画有时长的；瞬时的已经在上面的标记带里）
    const floorPx = 2;
    barRows().forEach((row, gi) => {
      const y0 = traceY(gi);
      g.fillStyle = '#242424';
      g.fillRect(PAD_L, y0, plotW(), LANE_H);
      g.textAlign = 'right'; g.font = '12px system-ui'; g.fillStyle = '#4ec9b0';
      g.fillText(row.name, PAD_L - 10, y0 + LANE_H / 2 - 4);
      g.font = '11px system-ui'; g.fillStyle = '#7f7f7f';
      g.fillText(row.count + ' 次  中位 ' + (row.median_ms || 0).toFixed(2) + ' ms',
        PAD_L - 10, y0 + LANE_H / 2 + 11);

      let dmax = 0;
      for (const e of row.events) if (e[1] > dmax) dmax = e[1];
      const hs = dmax > 0 ? (LANE_H - 8) / dmax : 0;
      g.fillStyle = 'rgba(78,201,176,.62)';
      for (const ev of row.events) {
        const t = ev[0], d = ev[1];
        if (t + d < view.t0 || t > view.t1) continue;
        const x = xOf(t);
        const wpx = d > 0 ? Math.max(1, xOf(t + d) - x) : floorPx;
        const h = d > 0 ? Math.max(2, d * hs) : 3;
        g.fillRect(x, y0 + LANE_H - h - 4, wpx, h);
      }
      g.strokeStyle = '#333';
      g.strokeRect(PAD_L + .5, y0 + .5, plotW() - 1, LANE_H - 1);
    });

    // 播放游标：playback 模式下把"现在播到哪里"画成一条竖线
    const ph = playhead();
    if (ph != null && ph >= view.t0 && ph <= view.t1) {
      const x = Math.round(xOf(ph)) + 0.5;
      g.strokeStyle = 'rgba(220,220,220,.55)'; g.lineWidth = 1;
      g.beginPath(); g.moveTo(x, PAD_T); g.lineTo(x, H - PAD_B); g.stroke();
      g.lineWidth = 1;
    }

    const meta = document.getElementById('meta');
    if (meta) meta.textContent =
      `${D.samples} 格 × ${(D.interval_ms || 10).toFixed(0)} ms = ${(tm / 1000).toFixed(2)}s · `
      + `并行度均值 ${(D.cores || 0).toFixed(2)} 核 · pid ${D.pid}`
      + (D.ticks_per_ns ? ` · TSC ${D.ticks_per_ns.toFixed(2)} ticks/ns` : '')
      + (D.dropped ? ` · 另有 ${D.dropped} 条线程占比过低未画` : '');
  }

  // ---- 表格 ----

  function buildTables() {
    const tbl = document.getElementById('tbl');
    if (!tbl) return;
    const lanes = D.lanes;
    let maxBusy = 1, tot = 0;
    for (const l of lanes) { if (l.total_busy_ms > maxBusy) maxBusy = l.total_busy_ms; tot += l.total_busy_ms; }
    tot = tot || 1;
    let h = '<tr><th>线程</th><th>累计 CPU</th><th>占比</th><th></th>'
          + '<th>上下文切换</th><th>主要等待原因</th></tr>';
    for (const l of lanes) {
      const wp = Object.entries(l.wait_profile || {})
        .filter(([k]) => k && k !== '-').slice(0, 3)
        .map(([k, v]) => `${k} ${(v * 100).toFixed(0)}%`).join(', ') || '-';
      const wpx = (l.total_busy_ms / maxBusy * 160).toFixed(0);
      h += `<tr><td>${l.name}</td>`
         + `<td class="num">${(l.total_busy_ms / 1000).toFixed(3)}s</td>`
         + `<td class="num">${(l.total_busy_ms / tot * 100).toFixed(1)}%</td>`
         + `<td><span class="bar" style="width:${wpx}px"></span></td>`
         + `<td class="num">${Math.round(l.total_ctx)}</td><td>${wp}</td></tr>`;
    }
    tbl.innerHTML = h;

    // 打点表：只在有数据时出现，位置固定
    let t2 = document.getElementById('tbl2');
    if (!D.trace.length) { if (t2) t2.remove(); return; }
    if (!t2) {
      t2 = document.createElement('table');
      t2.id = 'tbl2';
      tbl.after(t2);
    }
    let dmax = 0.001;
    for (const r of D.trace) if (r.median_ms > dmax) dmax = r.median_ms;
    let h2 = '<tr><th>打点事件</th><th>次数</th><th>中位</th><th></th>'
           + '<th colspan="2">合计</th><th>最近一条</th></tr>';
    for (const r of D.trace) {
      let sum = 0;
      for (const e of r.events) sum += e[1];
      // 瞬时事件没有时长，改显示最近一条的判定依据（切镜：hog/来源；去重：block_max）
      const last = r.events[r.events.length - 1];
      const note = r.instant && last && last[2]
        ? describeArgs(r.name, last[2])
        : '';
      h2 += `<tr><td>${r.cat} / ${r.name}</td>`
          + `<td class="num">${r.count}</td>`
          + `<td class="num">${r.instant ? '—' : r.median_ms.toFixed(2) + ' ms'}</td>`
          + `<td><span class="bar" style="width:${(r.median_ms / dmax * 160).toFixed(0)}px"></span></td>`
          + `<td colspan="2">${r.instant ? `${sum.toFixed(0)} ms` : (sum / 1000).toFixed(3) + 's'}</td>`
          + `<td>${note}</td></tr>`;
    }
    t2.innerHTML = h2;
  }

  /** 把 cut / dup 的 args 说成一句人话 */
  function describeArgs(name, a) {
    const at = (a.n != null && a.slot != null) ? `帧 ${a.n}（源 ${a.src} 槽 ${a.slot}）` : '';
    if (name === 'cut') {
      const by = a.by === 'ext' ? '外部检测器' : '内置检测器';
      const v = a.by === 'ext'
        ? `next=${a.next} prev=${a.prev}`
        : `hog=${(a.hog ?? 0).toFixed(3)}`;
      return `${at} ${by} ${v}`;
    }
    if (name === 'dup') {
      return `${at} ${a.all ? '阈值=1 全部视为重复' : 'block_max=' + (a.block_max ?? 0).toFixed(4)}`;
    }
    return at;
  }

  // ---- 视窗 ----

  function clampView() {
    const tm = totalMs();
    if (tm <= 0) { view.t0 = 0; view.t1 = 1; return; }
    let span = Math.min(view.t1 - view.t0, tm);
    const minSpan = Math.max((D.interval_ms || 10) * 4, 1);
    if (span < minSpan) span = minSpan;
    if (view.t0 < 0) view.t0 = 0;
    view.t1 = view.t0 + span;
    if (view.t1 > tm) { view.t1 = tm; view.t0 = Math.max(0, tm - span); }
  }

  function applyFollow() {
    if (!follow) return;
    const tm = totalMs();
    const span = Math.min(spanMs, Math.max(tm, (D.interval_ms || 10) * 10));
    view.t1 = tm; view.t0 = Math.max(0, tm - span);
  }

  // ---- 进度模式 ----
  //
  // 两种进度来源，横轴始终是"采样起点之后的墙钟毫秒"：
  //   live     吸附最新，像 Chrome 的录制面板，边采边往右走；
  //   playback 吸附 mpv 的播放位置，先把媒体时间换算成墙钟再定位。
  // 换算靠锚点对：每收到一次 time-pos 就记下"那一刻的墙钟"，seek 会让序列跳
  // 一下，分段线性插值就自动跟上了，不需要识别 seek。

  const MAX_ANCHORS = 240;
  let anchors = [];        // [{pos, wall, speed}]

  /** 把媒体时间换算成采样横轴上的墙钟毫秒；找不到锚点返回 null */
  function mediaToWall(pos) {
    if (!anchors.length) return null;
    let i = anchors.length - 1;
    while (i > 0 && anchors[i].pos > pos) i--;
    const a = anchors[i];
    const b = anchors[i + 1];
    if (b && b.pos !== a.pos) {
      const k = (pos - a.pos) / (b.pos - a.pos);
      if (k >= 0 && k <= 1) return a.wall + k * (b.wall - a.wall);
    }
    const sp = a.speed > 0 ? a.speed : 1;
    return a.wall + (pos - a.pos) * 1000 / sp;
  }

  /** 当前播放位置（估算到 now）：暂停时不动，播放时按 speed 前进 */
  function currentMediaPos() {
    if (!media || media.pos == null) return null;
    if (media.pause) return media.pos;
    const sp = media.speed > 0 ? media.speed : 1;
    return media.pos + (performance.now() - media.perf) / 1000 * sp;
  }

  function applyPlayback() {
    const pos = currentMediaPos();
    if (pos == null) { applyFollow(); return; }
    const wall = mediaToWall(pos);
    if (wall == null) { applyFollow(); return; }
    const tm = totalMs();
    const span = Math.min(spanMs, Math.max(tm, (D.interval_ms || 10) * 10));
    // 和 clampView 一样把视窗压在已有数据范围内：起播那几百毫秒不至于一半空着
    view.t0 = Math.max(0, Math.min(wall - span, Math.max(0, tm - span)));
    view.t1 = view.t0 + span;
  }

  function tickPlayback() {
    if (progress !== 'playback') { rafId = 0; return; }
    applyPlayback();
    draw();
    rafId = requestAnimationFrame(tickPlayback);
  }

  function startPlaybackLoop() {
    if (!rafId) rafId = requestAnimationFrame(tickPlayback);
  }

  function stopPlaybackLoop() {
    if (rafId) { cancelAnimationFrame(rafId); rafId = 0; }
  }

  /** 按当前进度模式定位视窗 */
  function applyProgress() {
    if (progress === 'playback') applyPlayback();
    else if (progress === 'live') { follow = true; applyFollow(); }
  }

  /** 用户拖/滚/缩放时退出自动进度，否则下一帧又被拽回去 */
  function takeManual() {
    follow = false;
    if (progress !== 'off') { progress = 'off'; stopPlaybackLoop(); }
  }


  // ---- 交互 ----

  function bindEvents() {
    cv.addEventListener('mousedown', e => {
      takeManual();
      drag = { x: e.clientX, v0: view.t0, v1: view.t1 };
    });
    window.addEventListener('mouseup', () => { drag = null; });

    cv.addEventListener('mousemove', e => {
      const r = cv.getBoundingClientRect();
      const px = e.clientX - r.left;
      if (drag) {
        follow = false;
        const dt = (drag.x - e.clientX) / plotW() * (drag.v1 - drag.v0);
        view.t0 = drag.v0 + dt; view.t1 = drag.v1 + dt;
        clampView(); draw(); return;
      }
      if (px < PAD_L || px > W() - PAD_R) { tipEl.style.display = 'none'; return; }
      const t = view.t0 + (px - PAD_L) / plotW() * (view.t1 - view.t0);
      const i = laneOf(t);
      const relY = e.clientY - r.top - PAD_T;
      tipEl.style.display = 'block';
      tipEl.style.left = Math.min(px + 14, W() - 260) + 'px';
      tipEl.style.top = (e.clientY - r.top + 12) + 'px';
      if (relY >= 0 && relY < bandH()) {
        // 标记带：找最近的一条瞬时事件
        const rows = markRows();
        const lo2 = t - (view.t1 - view.t0) * 0.02, hi2 = t + (view.t1 - view.t0) * 0.02;
        let best = null, bd = 1e18;
        for (const row of rows)
          for (const ev of row.events) {
            const d = Math.abs(ev[0] - t);
            if (d < bd) { bd = d; best = { row, ev }; }
          }
        let txt = `t = ${(t / 1000).toFixed(3)} s`;
        if (best && best.ev[0] >= lo2 && best.ev[0] <= hi2) {
          // 瞬时行没有时长，别把时间戳印成 "+…ms"（看着像耗时）
          txt += best.row.instant
            ? `\n\n${best.row.name}\n${describeArgs(best.row.name, best.ev[2] || {})}`
            : `\n\n${best.row.name}  ${best.ev[1].toFixed(2)} ms`
              + `\n${describeArgs(best.row.name, best.ev[2] || {})}`;
        } else {
          txt += '\n\n（附近没有切镜/去重标记）';
        }
        tipEl.textContent = txt;
        return;
      }
      const li = Math.floor((relY - bandH()) / ROW);
      const sums = sumPer();
      let txt = `t = ${(t / 1000).toFixed(3)} s  (第 ${i} 格)\n总体并行度 ${(sums[i] || 0).toFixed(2)} 核`;
      const bars = barRows();
      const l = D.lanes[li - bars.length];
      if (l) {
        const u = l.util[i];
        txt += `\n\n${l.name}\n  CPU ${u > 0 ? (u * 100).toFixed(0) + '%' : '-'}  `
             + `状态 ${l.state[i] || '-'}  等待 ${l.wait[i] || '-'}\n  切换 ${(l.ctx[i] || 0).toFixed(1)} 次`;
      }
      const row = bars[li];
      if (row) {
        const lo = edges[i], hi = edges[i + 1];
        const hit = row.events.filter(ev => ev[0] >= lo && ev[0] < hi);
        txt += `\n\n${row.name}（本格 ${hit.length} 条）`;
        for (const ev of hit.slice(0, 5)) txt += `\n  +${ev[0].toFixed(1)} ms  ${ev[1].toFixed(2)} ms`;
      }
      tipEl.textContent = txt;
    });

    cv.addEventListener('wheel', e => {
      e.preventDefault();
      takeManual();
      const r = cv.getBoundingClientRect();
      const px = Math.min(Math.max(e.clientX - r.left, PAD_L), W() - PAD_R);
      const f = e.deltaY > 0 ? 1.25 : 0.8;
      const anchor = view.t0 + (px - PAD_L) / plotW() * (view.t1 - view.t0);
      view.t0 = anchor - (anchor - view.t0) * f;
      view.t1 = anchor + (view.t1 - anchor) * f;
      clampView(); draw();
    }, { passive: false });

    cv.addEventListener('dblclick', () => {
      // 双击回到自动进度：跟播放的回到播放位置，否则吸附最新
      progress = media && media.pos != null && progress === 'off' ? 'playback' : 'live';
      follow = progress === 'live';
      if (progress === 'playback') startPlaybackLoop(); else applyFollow();
      draw();
    });
    window.addEventListener('resize', resize);
  }

  // ---- 数据 ----

  /** 静态挂载：DATA 必须已经是完整的 samples/lanes/trace */
  function mount(data) {
    D = data;
    D.lanes = D.lanes || [];
    D.trace = D.trace || [];
    D.dt = D.dt || [];
    for (const l of D.lanes) {
      l.util = l.util || []; l.state = l.state || [];
      l.wait = l.wait || []; l.ctx = l.ctx || [];
      l.total_ctx = l.total_ctx || 0;
    }
    if (!cv) {
      cv = document.getElementById('cv');
      g = cv.getContext('2d');
      tipEl = document.getElementById('tip');
      bindEvents();
    }
    rebuildEdges();
    follow = false;
    anchors = [];            // 新的一次采样：旧的播放锚点不再适用
    view = { t0: 0, t1: Math.max(1, totalMs()) };
    resize();
    buildTables();
    return D;
  }

  /** 实时模式：先建空模型，之���靠 push 长出来 */
  function live(meta) {
    return mount(Object.assign({
      pid: '?', samples: 0, interval_ms: 10, dt: [], wall_ms: 0,
      ticks_per_ns: 0, cores: 0, lanes: [], trace: [],
    }, meta || {}));
  }

  function ensureLane(tid, name) {
    let l = D.lanes.find(x => x.tid === tid);
    if (l) return l;
    l = {
      tid, name, util: [], state: [], wait: [], ctx: [],
      total_busy_ms: 0, total_ctx: 0,
      anon_count: 0, anon_peak_cores: 0, wait_profile: {},
      _waitHist: {},
    };
    D.lanes.push(l);
    return l;
  }

  /** tick = {dt:[ms...], samples, lanes:[{tid,name,u,s,w,c,b}]} */
  function push(tick) {
    if (!D) return;
    const first = D.samples | 0;
    const dtArr = tick.dt || [];
    const k = dtArr.length;
    if (!k) return;
    for (const d of dtArr) D.dt.push(d);
    D.samples = first + k;
    if (tick.dropped != null) D.dropped = tick.dropped;

    const recs = new Map();
    for (const r of (tick.lanes || [])) recs.set(r.tid, r);

    // 已有泳道补这一批；新线程先补空，再填这一批
    for (const r of (tick.lanes || [])) {
      let l = D.lanes.find(x => x.tid === r.tid);
      if (!l) l = ensureLane(r.tid, r.name);
      if (r.anon_count) { l.anon_count = r.anon_count; l.anon_peak_cores = r.anon_peak_cores; }
      if (r.tctx != null) l.total_ctx = r.tctx;
      // 对齐到本批起点（中途出现的线程，前面全是 0）
      while (l.util.length < first) {
        l.util.push(0); l.state.push(''); l.wait.push(''); l.ctx.push(0);
      }
      for (let i = 0; i < k; i++) {
        const idx = first + i;
        l.util[idx] = r.u[i] ?? 0;
        l.state[idx] = r.s ? r.s[i] : '';
        l.wait[idx] = r.w ? r.w[i] : '';
        l.ctx[idx] = r.c ? (r.c[i] || 0) : 0;
        const wv = l.wait[idx];
        if (wv && wv !== '-') l._waitHist[wv] = (l._waitHist[wv] || 0) + 1;
      }
      l.total_busy_ms += r.b || 0;
      l.total_ctx += (r.c || []).reduce((a, v) => a + (v || 0), 0);
    }
    // 不在本批里出现的泳道（已退出 / 本批没采到）补 0
    for (const l of D.lanes) {
      while (l.util.length < D.samples) {
        l.util.push(0); l.state.push(''); l.wait.push(''); l.ctx.push(0);
      }
    }

    // 排序：泳道顺序别每批都跳，隔一段时间才重排
    if (D.samples % 50 === 0) D.lanes.sort((a, b) => b.total_busy_ms - a.total_busy_ms);

    // 派生量
    let busy = 0;
    for (const l of D.lanes) busy += l.total_busy_ms;
    const tm = totalMs();
    D.cores = tm > 0 ? busy / tm : 0;
    for (const l of D.lanes) {
      const keys = Object.keys(l._waitHist || {});
      if (!keys.length) continue;
      let sum = 0;
      for (const kk of keys) sum += l._waitHist[kk];
      l.wait_profile = {};
      for (const kk of keys) l.wait_profile[kk] = l._waitHist[kk] / (sum || 1);
    }

    rebuildEdges();
    applyProgress();
    resize();
    if (performance.now() - pendingTable > 500) { pendingTable = performance.now(); buildTables(); }
  }

  /** 打点行整体替换（行数少，直接重画） */
  function setTrace(rows) {
    if (!D) return;
    D.trace = rows || [];
    resize();
    buildTables();
  }

  function setFollow(on) { follow = !!on; applyFollow(); draw(); }
  function isFollow() { return follow; }
  function setSpan(ms) { spanMs = Math.max(100, ms || 1000); applyFollow(); draw(); }
  function data() { return D; }

  /** 进度模式：'off' | 'live' | 'playback' */
  function setProgress(mode) {
    progress = (mode === 'playback' || mode === 'off') ? mode : 'live';
    follow = progress === 'live';
    if (progress === 'playback') { applyPlayback(); startPlaybackLoop(); }
    else { stopPlaybackLoop(); applyFollow(); }
    draw();
  }

  /**
   * 喂一次媒体状态。pos 是 mpv 的 time-pos，wall 是采到它的那一刻在采样横轴上的
   * 位置（毫秒，由 Python 侧算好，见 mpvipc + 采样起始时刻）。
   */
  function setMedia(m) {
    if (!m || m.pos == null) { media = null; return; }
    media = { pos: m.pos, speed: m.speed || 1, pause: !!m.pause, perf: performance.now() };
    if (m.wall != null) {
      anchors.push({ pos: m.pos, wall: m.wall, speed: media.speed });
      if (anchors.length > MAX_ANCHORS) anchors.shift();
    }
  }

  /** 播放位置在当前视窗里的墙钟毫秒（画游标用），没有就 null */
  function playhead() {
    if (progress !== 'playback') return null;
    const pos = currentMediaPos();
    if (pos == null) return null;
    return mediaToWall(pos);
  }

  return { mount, live, push, setTrace, setFollow, isFollow, setSpan, data, draw, resize,
           setProgress, setMedia, playhead };
})();
