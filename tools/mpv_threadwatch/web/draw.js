"use strict";
/* 画布骨架：时间刻度、顶部并行度曲线、瞬时事件标记带、组头与泳道、
 * 播放游标，以及拖拽时的插入指示线与"浮起"小标签。
 */
(function (TW) {
  "use strict";

  const S = TW.S;

  TW.resize = function () {
    const cv = S.cv;
    if (!cv || !S.g) return;
    const dpr = window.devicePixelRatio || 1;
    const h = TW.height();
    cv.width = Math.floor(cv.clientWidth * dpr);
    cv.height = Math.floor(h * dpr);
    cv.style.height = h + 'px';
    S.g.setTransform(dpr, 0, 0, dpr, 0, 0);
    TW.draw();
  };

  TW.draw = function () {
    const D = S.D, g = S.g;
    if (!D || !g) return;
    const w = TW.W(), H = TW.height(), tm = TW.totalMs();
    g.clearRect(0, 0, w, H);
    g.fillStyle = '#1b1b1b'; g.fillRect(0, 0, w, H);
    drawTimeAxis(w, H);
    drawPerf(w);
    drawBand();
    drawGroups(w);
    drawPlayhead(H);
    TW.drawDragOverlay(w);
    updateMeta(tm);
  };

  // ---- 时间刻度 ----

  /** 1/2/5/10 × 10^n 的"整"步长 */
  function niceStep(span, want) {
    const raw = span / want;
    const p = Math.pow(10, Math.floor(Math.log10(Math.max(raw, 1e-9))));
    for (const m of [1, 2, 5, 10]) if (raw <= m * p) return m * p;
    return 10 * p;
  }

  function drawTimeAxis(w, H) {
    const g = S.g;
    const span = Math.max(1e-6, S.view.t1 - S.view.t0);
    const stepMs = niceStep(span, 8);
    const contentTop = TW.PAD_T + TW.bandH();
    g.font = '11px system-ui'; g.textAlign = 'center';
    for (let t = Math.ceil(S.view.t0 / stepMs) * stepMs; t <= S.view.t1; t += stepMs) {
      const x = TW.xOf(t);
      if (x < TW.PAD_L - 1 || x > w - TW.PAD_R + 1) continue;
      g.strokeStyle = '#2a2a2a'; g.beginPath();
      g.moveTo(x, contentTop - 4); g.lineTo(x, H - TW.PAD_B); g.stroke();
      g.fillStyle = '#7a7a7a';
      g.fillText((t / 1000).toFixed(t % 1000 ? 1 : 0) + 's', x, H - TW.PAD_B + 15);
    }
  }

  // ---- 顶部并行度曲线（线程视角；没有线程数据时不画）----

  function drawPerf(w) {
    const g = S.g;
    const sums = TW.sumPer();
    let sumMax = 0;
    for (let i = 0; i < sums.length; i++) if (sums[i] > sumMax) sumMax = sums[i];
    if (sums.length <= 1) return;
    const coresMax = Math.max(1, sumMax * 1.15);
    const yBot = TW.PAD_T - 6, yTop = 18;
    const yOf = function (v) { return yBot - (v / coresMax) * (yBot - yTop); };
    g.beginPath();
    for (let i = 0; i < sums.length; i++) {
      const x = TW.xOf((S.edges[i] + S.edges[i + 1]) / 2);
      const y = yOf(sums[i]);
      i ? g.lineTo(x, y) : g.moveTo(x, y);
    }
    g.strokeStyle = 'rgba(78,201,176,.85)'; g.lineWidth = 1.4; g.stroke();
    g.lineTo(TW.xOf(TW.totalMs()), yBot); g.lineTo(TW.xOf(0), yBot); g.closePath();
    g.fillStyle = 'rgba(78,201,176,.10)'; g.fill();
    g.strokeStyle = '#2f2f2f'; g.lineWidth = 1; g.beginPath();
    g.moveTo(TW.PAD_L, yBot + .5); g.lineTo(w - TW.PAD_R, yBot + .5); g.stroke();
    g.fillStyle = '#4ec9b0'; g.textAlign = 'left'; g.font = '11px system-ui';
    g.fillText('并行度峰值 ' + sumMax.toFixed(2) + ' 核', TW.PAD_L, 12);
  }

  // ---- 瞬时事件标记带 ----

  function drawBand() {
    const g = S.g;
    const mr = TW.markRows();
    if (!mr.length) return;
    const bandY = TW.PAD_T;
    const hover = S.hover && S.hover.kind === 'mark' ? S.hover.ev : null;
    g.fillStyle = '#1f1f1f'; g.fillRect(TW.PAD_L, bandY, TW.plotW(), TW.MARK_H);
    let i = 0;
    for (const row of mr) {
      const col = TW.markColor(row);
      g.strokeStyle = col;
      for (const ev of row.events) {
        const t = ev[0];
        if (t < S.view.t0 || t > S.view.t1) continue;
        const x = Math.round(TW.xOf(t)) + 0.5;
        const isHot = hover === ev;
        g.globalAlpha = isHot ? 1 : (row.name === 'dup' ? 0.55 : 0.9);
        g.lineWidth = isHot ? 2 : 1;
        g.beginPath(); g.moveTo(x, bandY + 2); g.lineTo(x, bandY + TW.MARK_H - 2); g.stroke();
        g.globalAlpha = 1;
        g.lineWidth = 1;
      }
      g.globalAlpha = 0.95;
      g.fillStyle = col;
      g.fillRect(TW.PAD_L + 6 + i * 78, bandY + 5, 2, TW.MARK_H - 10);
      g.font = '10px system-ui'; g.textAlign = 'left';
      g.fillText(row.name + ' ' + row.count, TW.PAD_L + 12 + i * 78, bandY + TW.MARK_H - 4);
      g.globalAlpha = 1;
      i++;
    }
    g.strokeStyle = '#333'; g.strokeRect(TW.PAD_L + .5, bandY + .5, TW.plotW() - 1, TW.MARK_H - 1);
  }

  // ---- 组与泳道 ----

  /**
   * 组头：左侧 ▾/▸ 三角（点击折叠）、⋮⋮ 拖动把手、组名。
   * 折叠后组内行不画，只留一行提示。
   */
  function drawGroupHead(grp, w, dragging, hot) {
    const g = S.g;
    g.fillStyle = hot ? '#2a2a2a' : '#232323';
    g.fillRect(0, grp.y, w, grp.h);
    g.font = '10px system-ui'; g.textAlign = 'left';

    const open = !grp.collapsed;
    g.fillStyle = hot ? '#9de6d8' : '#8a8a8a';
    // 三角单独加粗放大一点：10px 的普通字重在这个底色上几乎看不出开合状态
    g.font = 'bold 11px system-ui';
    g.fillText(open ? '▾' : '▸', 8, grp.y + grp.h - 6);
    g.font = '10px system-ui';
    g.fillStyle = dragging ? '#4ec9b0' : '#6f6f6f';
    g.fillText('⋮⋮', 22, grp.y + grp.h - 6);
    g.fillStyle = dragging ? '#9de6d8' : '#8a8a8a';
    g.fillText(grp.title, 40, grp.y + grp.h - 6);
    if (!open) {
      const tw = g.measureText(grp.title).width;
      g.fillStyle = '#5f5f5f';
      g.fillText('（' + grp.count + ' 行已折叠）', 40 + tw + 8, grp.y + grp.h - 6);
    }
    g.strokeStyle = '#2f2f2f'; g.beginPath();
    g.moveTo(0, grp.y + grp.h + .5); g.lineTo(w, grp.y + grp.h + .5); g.stroke();
  }

  function drawGroups(w) {
    const g = S.g;
    const d = S.dragUI;
    const dragKind = (d && d.moved) ? d.kind : null;
    const dragName = dragKind ? d.name : null;
    const hv = S.hover;

    for (const grp of TW.layout()) {
      const fadedGroup = dragKind === 'group' && grp.group === dragName;
      drawGroupHead(grp, w, fadedGroup,
                    !!hv && hv.kind === 'head' && hv.group === grp.group);
      if (fadedGroup) g.globalAlpha = 0.35;   // 被拖的组原地半透明，"浮起来"的那份在指针上

      for (const it of grp.rows) {
        const fadedRow = dragKind === 'row' && it.kind === d.rowKind && it.row.name === dragName;
        if (fadedRow) g.globalAlpha = 0.35;

        if (it.kind === 'thread') TW.drawThread(it.row, it.y, it.idx || 0);
        else if (it.kind === 'metric') TW.drawMetric(it.row, it.y);
        else TW.drawTrace(it.row, it.y, false);

        if (fadedRow) g.globalAlpha = 1;
        // 悬停行描个边，告诉用户"浮层说的是这一行"
        if (hv && hv.y === it.y && hv.kind === it.kind) {
          g.strokeStyle = 'rgba(157,230,216,.85)'; g.lineWidth = 2;
          g.strokeRect(TW.PAD_L + 1, it.y + 1, TW.plotW() - 2, TW.LANE_H - 2);
          g.lineWidth = 1;
        }
      }
      if (fadedGroup) g.globalAlpha = 1;
    }
  }

  function drawPlayhead(H) {
    const g = S.g;
    const ph = TW.playhead();
    if (ph == null || ph < S.view.t0 || ph > S.view.t1) return;
    const x = Math.round(TW.xOf(ph)) + 0.5;
    g.strokeStyle = 'rgba(220,220,220,.55)'; g.lineWidth = 1;
    g.beginPath(); g.moveTo(x, TW.PAD_T); g.lineTo(x, H - TW.PAD_B); g.stroke();
  }

  // ---- 拖拽反馈 ----

  /** 插入位置水平指示线 + 跟着指针的"浮起"小标签 */
  TW.drawDragOverlay = function (w) {
    const g = S.g, d = S.dragUI;
    if (!d || !d.moved) return;

    if (d.target && d.target.y != null && !d.cancelled) {
      const y = Math.round(d.target.y) + 0.5;
      g.strokeStyle = '#4ec9b0'; g.lineWidth = 2;
      g.beginPath(); g.moveTo(0, y); g.lineTo(w, y); g.stroke();
      g.fillStyle = '#4ec9b0';
      g.beginPath(); g.moveTo(0, y - 4); g.lineTo(6, y); g.lineTo(0, y + 4); g.closePath(); g.fill();
      g.beginPath(); g.moveTo(w, y - 4); g.lineTo(w - 6, y); g.lineTo(w, y + 4); g.closePath(); g.fill();
      g.lineWidth = 1;
    }

    const label = d.kind === 'group' ? TW.groupLabel(d.name) : d.name;
    const text = d.cancelled ? label + '（松开取消）' : label;
    g.font = '11px system-ui'; g.textAlign = 'left';
    const tw = g.measureText(text).width + 16;
    let x = d.px + 14;
    const y2 = d.py - 10;
    if (x + tw > w - 4) x = d.px - tw - 14;

    g.globalAlpha = 0.96;
    g.fillStyle = d.cancelled ? '#3a2424' : '#28423d';
    TW.roundRect(g, x, y2, tw, 19, 4); g.fill();
    g.strokeStyle = d.cancelled ? '#7a4a4a' : '#4ec9b0'; g.stroke();
    g.fillStyle = d.cancelled ? '#e0a0a0' : '#c8f3e9';
    g.fillText(text, x + 8, y2 + 13);
    g.globalAlpha = 1;
  };

  // ---- 顶部摘要 ----

  function updateMeta(tm) {
    const D = S.D;
    const meta = document.getElementById('meta');
    if (!meta || !D) return;
    const stepMs = TW.stepMs();
    meta.textContent =
      D.samples + ' 格 × ' + stepMs.toFixed(stepMs >= 10 ? 0 : 1) + ' ms = ' + (tm / 1000).toFixed(2) + 's · '
      + '并行度均值 ' + (D.cores || 0).toFixed(2) + ' 核 · pid ' + D.pid
      + (D.ticks_per_ns ? ' · TSC ' + D.ticks_per_ns.toFixed(2) + ' ticks/ns' : '')
      + (D.dropped ? ' · 另有 ' + D.dropped + ' 条线程占比过低未画' : '')
      + (S.mergeParallel ? ' · 同类合并' : '');
  }
})(window.TW);
