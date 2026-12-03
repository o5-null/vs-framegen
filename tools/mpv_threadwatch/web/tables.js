"use strict";
/* 底部表格：线程累计 CPU 表 + 按组列出的打点/指标表。
 *
 * 作用是"不靠鼠标也能读数"，所以表格跟泳道共用同一套分组与排序，
 * 但**不跟着折叠**（折叠是画布上的视觉收纳，表格仍然是完整清单）。
 */
(function (TW) {
  "use strict";

  const S = TW.S;

  TW.buildTables = function () {
    const D = S.D;
    if (!D) return;
    buildThreadTable(D);
    buildTraceTable(D);
  };

  function buildThreadTable(D) {
    const tbl = document.getElementById('tbl');
    if (!tbl) return;
    const lanes = D.lanes || [];
    let maxBusy = 1, tot = 0;
    for (const l of lanes) {
      if (l.total_busy_ms > maxBusy) maxBusy = l.total_busy_ms;
      tot += l.total_busy_ms;
    }
    tot = tot || 1;
    let h = '<tr><th>线程</th><th>累计 CPU</th><th>占比</th><th></th>'
          + '<th>上下文切换</th><th>主要等待原因</th></tr>';
    for (const l of lanes) {
      const wp = Object.entries(l.wait_profile || {})
        .filter(function (e) { return e[0] && e[0] !== '-'; })
        .slice(0, 3)
        .map(function (e) { return e[0] + ' ' + (e[1] * 100).toFixed(0) + '%'; })
        .join(', ') || '-';
      const wpx = (l.total_busy_ms / maxBusy * 160).toFixed(0);
      h += '<tr><td>' + TW.esc(l.name) + '</td>'
         + '<td class="num">' + (l.total_busy_ms / 1000).toFixed(3) + 's</td>'
         + '<td class="num">' + (l.total_busy_ms / tot * 100).toFixed(1) + '%</td>'
         + '<td><span class="bar" style="width:' + wpx + 'px"></span></td>'
         + '<td class="num">' + Math.round(l.total_ctx) + '</td>'
         + '<td>' + TW.esc(wp) + '</td></tr>';
    }
    tbl.innerHTML = h;
  }

  function buildTraceTable(D) {
    const tbl = document.getElementById('tbl');
    if (!tbl) return;
    let wrap = document.getElementById('tbl2wrap');
    const hasRows = (D.trace || []).length > 0 || (D.metrics || []).length > 0;
    if (!hasRows) { if (wrap) wrap.remove(); return; }
    if (!wrap) {
      wrap = document.createElement('div');
      wrap.id = 'tbl2wrap';
      tbl.after(wrap);
    }

    let dmax = 0.001;
    for (const r of D.trace) if (r.median_ms > dmax) dmax = r.median_ms;

    let h2 = '<table id="tbl2"><tr><th>泳道</th><th>打点事件</th><th>次数</th><th>中位</th>'
           + '<th></th><th colspan="2">合计</th><th>最近一条</th></tr>';
    let lastGroup = null;
    for (const gname of TW.groupSeq()) {
      // 指标行混在同组的打点行前面，跟画布上的顺序一致
      const rows = TW.sortRows((D.metrics || []).filter(function (r) { return r.group === gname; }), 'metric')
        .concat(TW.sortRows(D.trace.filter(function (r) { return r.group === gname; }), 'trace'));
      for (const r of rows) {
        if (gname !== lastGroup) {
          h2 += '<tr><th colspan="8" style="color:#8a8a8a">' + TW.esc(TW.groupLabel(gname)) + '</th></tr>';
          lastGroup = gname;
        }
        if (r.track) {
          const pts = r.track || [];
          const last = pts.length ? pts[pts.length - 1][1] : 0;
          const vmax = TW.peakOf(r);
          h2 += '<tr><td>' + TW.esc(r.name) + '</td><td>—</td><td class="num">—</td><td class="num">—</td>'
             + '<td></td><td colspan="2" class="num">' + TW.fmtVal(last, r.unit) + '</td>'
             + '<td>峰 ' + TW.fmtVal(vmax, r.unit) + (r.info ? ' · ' + TW.esc(r.info) : '') + '</td></tr>';
          continue;
        }
        const sum = TW.sumDur(r);
        const last = r.events[r.events.length - 1];
        const note = r.instant && last && last[2]
          ? TW.describeArgs(r.name, last[2])
          : (r.detail ? JSON.stringify(r.detail) : '');
        h2 += '<tr><td>' + TW.esc(r.name) + '</td><td>' + TW.esc(r.cat) + ' / ' + TW.esc(r.base || r.name) + '</td>'
           + '<td class="num">' + r.count + '</td>'
           + '<td class="num">' + (r.instant ? '—' : (r.median_ms || 0).toFixed(2) + ' ms') + '</td>'
           + '<td><span class="bar" style="width:' + (((r.median_ms || 0) / dmax * 160).toFixed(0)) + 'px"></span></td>'
           + '<td colspan="2" class="num">' + (r.instant ? sum.toFixed(0) + ' ms' : (sum / 1000).toFixed(3) + 's') + '</td>'
           + '<td>' + TW.esc(note) + '</td></tr>';
      }
    }
    h2 += '</table>';
    wrap.innerHTML = h2;
  }
})(window.TW);
