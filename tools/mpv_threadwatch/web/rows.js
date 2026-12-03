"use strict";
/* 单行绘制：打点泳道 / 指标折线 / 线程占用。视觉语言与旧版一致。
 *
 * 调用方（draw.js）负责背景、组头、悬停高亮和"被拖行半透明"，
 * 这里只管把一行画对。
 */
(function (TW) {
  "use strict";

  const S = TW.S;

  // 合并行里每个打点名的固定颜色（按第一次出现的顺序分配，重绘不跳色）
  function partColor(name) {
    const m = S.partColMap;
    if (!m.has(name)) m.set(name, TW.PART_COLS[m.size % TW.PART_COLS.length]);
    return m.get(name);
  }
  TW.partColor = partColor;

  /**
   * 打点行：横条长度 = 时长，柱高也按时长归一化（一眼看出长的有多长）。
   * 标签在左侧：名字 + "次数 / 中位"。
   */
  TW.drawTrace = function (row, y0, isCodec) {
    const g = S.g;
    g.fillStyle = '#202020';
    g.fillRect(TW.PAD_L, y0, TW.plotW(), TW.LANE_H);

    const col = isCodec ? '#dcdcaa' : TW.barColor(row);
    g.textAlign = 'right'; g.font = '12px system-ui'; g.fillStyle = col;
    g.fillText(row.name, TW.PAD_L - 10, y0 + TW.LANE_H / 2 - 4);
    g.font = '11px system-ui'; g.fillStyle = '#7f7f7f';
    const note = row.merged
      ? (row.parts.length > 1
          ? row.parts.length + ' 种 · ' + row.count + ' 次'
          : row.count + ' 次  中位 ' + (row.median_ms || 0).toFixed(2) + ' ms')
      : isCodec
        ? (row.detail && row.detail.fps ? row.detail.fps.toFixed(2) + ' fps  单帧 ' : '')
          + (row.median_ms || 0).toFixed(2) + ' ms'
        : row.count + ' 次  中位 ' + (row.median_ms || 0).toFixed(2) + ' ms';
    g.fillText(note, TW.PAD_L - 10, y0 + TW.LANE_H / 2 + 11);

    let dmax = 0;
    for (const e of row.events) if (e[1] > dmax) dmax = e[1];
    const hs = dmax > 0 ? (TW.LANE_H - 8) / dmax : 0;
    // 合并行按打点名分段上色，一眼分出 submit / wait / pop / emit
    const sources = row.parts || [{ name: row.name, events: row.events }];
    for (const part of sources) {
      g.fillStyle = row.merged
        ? partColor(part.name)
        : (isCodec ? 'rgba(220,220,170,.55)' : 'rgba(78,201,176,.62)');
      for (const ev of part.events) {
        const t = ev[0], d = ev[1];
        if (t + d < S.view.t0 || t > S.view.t1) continue;
        const x = TW.xOf(t);
        const wpx = d > 0 ? Math.max(1.5, TW.xOf(t + d) - x) : 2;
        const h = d > 0 ? Math.max(2, d * hs) : 3;
        g.fillRect(x, y0 + TW.LANE_H - h - 4, wpx, h);
      }
    }
    g.strokeStyle = '#333';
    g.strokeRect(TW.PAD_L + .5, y0 + .5, TW.plotW() - 1, TW.LANE_H - 1);
  };

  /**
   * 指标行：一条折线 + 当前值；按整条 track 的最大值归一化。
   * 颜色按种类区分：pcie 紫、显存蓝、其它用的强调色。
   */
  TW.drawMetric = function (row, y0) {
    const g = S.g;
    g.fillStyle = '#1d1d1d';
    g.fillRect(TW.PAD_L, y0, TW.plotW(), TW.LANE_H);

    const pts = row.track || [];
    const vmax = TW.peakOf(row);
    const col = TW.metricColor(row);
    g.textAlign = 'right'; g.font = '12px system-ui'; g.fillStyle = col;
    g.fillText(row.name, TW.PAD_L - 10, y0 + TW.LANE_H / 2 - 4);
    // 当前值：取最后一个点；info 是采样侧附带的说明（如编解码的 fps）
    const last = pts.length ? pts[pts.length - 1][1] : null;
    g.font = '11px system-ui'; g.fillStyle = '#7f7f7f';
    g.fillText((last == null ? '—' : TW.fmtVal(last, row.unit))
      + (row.unit ? ' / 峰 ' + TW.fmtVal(vmax, row.unit) : '') + (row.info ? '  ' + row.info : ''),
      TW.PAD_L - 10, y0 + TW.LANE_H / 2 + 11);

    if (pts.length > 1 && vmax > 0) {
      g.beginPath();
      let started = false;
      for (const p of pts) {
        if (p[0] < S.view.t0 * 0.999 || p[0] > S.view.t1) continue;
        const x = TW.xOf(p[0]);
        const y = y0 + TW.LANE_H - 5 - (p[1] / vmax) * (TW.LANE_H - 12);
        started ? g.lineTo(x, y) : g.moveTo(x, y);
        started = true;
      }
      g.strokeStyle = col; g.lineWidth = 1.4; g.stroke(); g.lineWidth = 1;
    }
    g.strokeStyle = '#333';
    g.strokeRect(TW.PAD_L + .5, y0 + .5, TW.plotW() - 1, TW.LANE_H - 1);
  };

  /**
   * 线程泳道：底色标状态（Ready/Waiting/Gone），彩色柱子标占用率。
   * 柱子高 = 该格 CPU 占比；匿名线程按峰值核数归一化。
   */
  TW.drawThread = function (l, y0, li) {
    const g = S.g;
    g.textAlign = 'right'; g.font = '12px system-ui'; g.fillStyle = '#d0d0d0';
    g.fillText(l.name, TW.PAD_L - 10, y0 + TW.LANE_H / 2 - 4);
    g.font = '11px system-ui'; g.fillStyle = '#7f7f7f';
    g.fillText(l.anon_count
      ? (l.total_busy_ms / 1000).toFixed(2) + 's  峰值 ' + (l.anon_peak_cores || 0).toFixed(2) + ' 核'
      : (l.total_busy_ms / 1000).toFixed(2) + 's  ctx ' + Math.round(l.total_ctx || 0),
      TW.PAD_L - 10, y0 + TW.LANE_H / 2 + 11);

    g.fillStyle = '#242424';
    g.fillRect(TW.PAD_L, y0, TW.plotW(), TW.LANE_H);

    const i0 = TW.laneOf(S.view.t0), i1 = TW.laneOf(S.view.t1);
    const uScale = l.anon_count ? Math.max(l.anon_peak_cores || 1, 1) : 1;
    for (let i = i0; i <= i1; i++) {
      const x = TW.xOf(S.edges[i]);
      const bw = Math.max(1, TW.xOf(S.edges[i + 1]) - x);
      const u = l.util[i];
      const st = l.state[i] || '';
      if (st === 'READY') g.fillStyle = '#1e3a52';
      else if (st === 'WAITING') g.fillStyle = '#242424';
      else if (st === 'GONE') g.fillStyle = '#3a2f18';
      else g.fillStyle = '#1c1c1c';
      g.fillRect(x, y0, bw, TW.LANE_H);
      if (u > 0) {
        g.fillStyle = TW.COLORS[li % TW.COLORS.length];
        const h = Math.max(1, Math.min(u, uScale) / uScale * (TW.LANE_H - 4));
        g.fillRect(x, y0 + TW.LANE_H - h, Math.max(1, bw - 0.4), h);
      }
    }
    g.strokeStyle = '#333';
    g.strokeRect(TW.PAD_L + .5, y0 + .5, TW.plotW() - 1, TW.LANE_H - 1);
  };
})(window.TW);
