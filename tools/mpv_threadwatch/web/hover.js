"use strict";
/* 悬停浮层：卡片式详情（泳道 / 瞬时事件 / 指标 / 线程）。
 *
 * 和旧版最大的差别：不再是 #tip.textContent 的纯文本，而是能选中复制的小卡片；
 * 鼠标离开后延迟 ~120ms 才隐藏（可以移进浮层里复制文字），Esc 立刻关闭；
 * 靠近右/下边缘时自动翻到另一侧，不溢出视口。
 */
(function (TW) {
  "use strict";

  TW.hover = TW.hover || {};   // 留给 layout/interact 调的小接口（.update/.clear/...）
  const S = TW.S;
  const STYLE_ID = 'tw-card-style';
  let cardKey = null;      // 当前卡片的内容指纹，避免每次都重建 innerHTML

  const CSS = [
    '.twc{background:#252526;border:1px solid #3a3a3a;border-radius:6px;',
    'box-shadow:0 10px 28px rgba(0,0,0,.55);color:#d0d0d0;max-width:340px;min-width:212px;',
    'font:12px/1.55 "Microsoft YaHei",system-ui,sans-serif;overflow:hidden}',
    '.twc-h{display:flex;align-items:center;gap:6px;padding:6px 9px;background:#2d2d2d;',
    'border-bottom:1px solid #3a3a3a;font-weight:600;color:#e6e6e6}',
    '.twc-dot{width:7px;height:7px;border-radius:50%;flex:none;box-shadow:0 0 0 1px #0006}',
    '.twc-sub{color:#8a8a8a;font-weight:400;font-size:11px}',
    '.twc-b{padding:6px 9px}',
    '.twc-kv{display:flex;justify-content:space-between;gap:16px;white-space:nowrap}',
    '.twc-kv span{color:#8f8f8f}',
    '.twc-kv b{font-weight:500;font-variant-numeric:tabular-nums;color:#dcdcdc}',
    '.twc-note{margin-top:6px;padding-top:5px;border-top:1px dashed #3a3a3a;color:#b9b9b9}',
    '.twc-args{margin-top:5px;padding-top:4px;border-top:1px dashed #3a3a3a}',
    '.twc-args .k{color:#7f9f7f;flex:none;padding-right:12px}',
    '.twc-args .v{color:#dcdcaa;font-weight:400;text-align:right;word-break:break-all;}',
    '.twc-tags{margin-top:5px;display:flex;flex-wrap:wrap;gap:4px}',
    '.twc-tag{padding:0 5px;border-radius:3px;background:#333;color:#9cdcfe;font-size:10px}',
  ].join('');

  function ensureStyle() {
    if (document.getElementById(STYLE_ID)) return;
    const st = document.createElement('style');
    st.id = STYLE_ID;
    st.textContent = CSS;
    document.head.appendChild(st);
  }

  /** #tip 是宿主 PAGE 里的元素，把它的旧样式改成"卡片的容器" */
  TW.hoverBindCard = function (el) {
    if (!el) return;
    ensureStyle();
    el.style.background = 'transparent';
    el.style.border = '0';
    el.style.padding = '0';
    el.style.boxShadow = 'none';
    el.style.whiteSpace = 'normal';
    el.style.pointerEvents = 'auto';   // 允许移进浮层里选文字
    el.style.zIndex = '20';
    el.addEventListener('mouseenter', function () { TW.hoverCancelHide(); });
    el.addEventListener('mouseleave', function () { TW.hoverScheduleHide(); });
  };

  // ---- 命中测试 ----

  /** 鼠标 y -> 该位置上的组头 / 泳道 */
  TW.hit = function (y) {
    for (const grp of TW.layout()) {
      if (y >= grp.y && y < grp.y + grp.h) return { kind: 'head', grp: grp, group: grp.group, y: grp.y };
      for (const it of grp.rows) {
        if (y >= it.y && y < it.y + TW.ROW)
          return { kind: it.kind, grp: grp, group: grp.group, row: it.row, y: it.y };
      }
    }
    return null;
  };

  /** 标记带里的瞬时事件：取水平 5px 内最近的一条 */
  TW.hitMark = function (px, py) {
    if (!TW.bandH()) return null;
    const top = TW.PAD_T;
    if (py < top || py > top + TW.MARK_H) return null;
    if (px < TW.PAD_L || px > TW.W() - TW.PAD_R) return null;
    let best = null, bestDx = 5;
    for (const row of TW.markRows()) {
      for (const ev of row.events) {
        const dx = Math.abs(TW.xOf(ev[0]) - px);
        if (dx <= bestDx) { bestDx = dx; best = { kind: 'mark', row: row, ev: ev, y: top }; }
      }
    }
    return best;
  };

  // ---- 卡片内容 ----

  function kv(k, v) {
    return '<div class="twc-kv"><span>' + TW.esc(k) + '</span><b>' + v + '</b></div>';
  }

  function head(dot, title, sub) {
    return '<div class="twc-h">'
      + (dot ? '<i class="twc-dot" style="background:' + dot + '"></i>' : '')
      + '<span>' + TW.esc(title) + '</span>'
      + (sub ? '<span class="twc-sub">' + TW.esc(sub) + '</span>' : '')
      + '</div>';
  }

  /** args 字段表：一行一个字段，值右对齐（用 flex 行画，跟上面的 kv 对齐） */
  function argsTable(args) {
    const keys = args ? Object.keys(args) : [];
    if (!keys.length) return '';
    let h = '<div class="twc-args">';
    for (const k of keys)
      h += '<div class="twc-kv"><span class="k">' + TW.esc(k) + '</span>'
        + '<b class="v">' + TW.esc(TW.fmtArg(args[k])) + '</b></div>';
    return h + '</div>';
  }

  /** 打点泳道：名字/组、次数、中位、合计、本格事件、args 表 */
  function laneCard(h, i) {
    const row = h.row;
    const sum = TW.sumDur(row);
    const lo = S.edges[i] || 0, hi = S.edges[i + 1] || lo;
    const inCell = row.events.filter(function (ev) { return ev[0] >= lo && ev[0] < hi; });
    const ref = inCell.length ? inCell[inCell.length - 1]
                              : row.events[row.events.length - 1];
    const col = TW.barColor(row);

    let body = kv('次数', row.count + ' 次')
      + kv('中位耗时', (row.median_ms || 0).toFixed(2) + ' ms')
      + kv('合计', (sum / 1000).toFixed(3) + ' s')
      + kv('本格', '第 ' + i + ' 格 · ' + inCell.length + ' 条');

    // 合并行：把这一段里的打点种类列出来
    if (row.merged && row.parts && row.parts.length > 1) {
      let tags = '';
      for (const p of row.parts)
        tags += '<span class="twc-tag" style="color:' + TW.partColor(p.name) + '">'
          + TW.esc(p.name) + ' ×' + p.events.length + '</span>';
      body += '<div class="twc-tags">' + tags + '</div>';
    }

    if (ref) {
      const sentence = TW.describeArgs(row.base || row.name, ref[2]);
      body += '<div class="twc-note">'
        + (sentence ? TW.esc(sentence) + '<br>' : '')
        + '最近一条 t=' + (ref[0] / 1000).toFixed(3) + ' s'
        + ' · ' + (ref[1] || 0).toFixed(2) + ' ms</div>'
        + argsTable(ref[2]);
    }
    return head(col, row.name, TW.groupLabel(h.group || row.group) + ' · ' + (row.cat || ''))
      + '<div class="twc-b">' + body + '</div>';
  }

  /** 瞬时事件（cut/dup）：判定详情 */
  function markCard(h) {
    const row = h.row, ev = h.ev, a = ev[2] || {};
    const col = TW.markColor(row);
    const sentence = TW.describeArgs(row.name, a);
    const body = kv('时刻', (ev[0] / 1000).toFixed(3) + ' s')
      + (a.n != null ? kv('帧号', TW.esc(a.n)) : '')
      + (a.src != null ? kv('源槽', TW.esc(a.src)) : '')
      + (a.slot != null ? kv('目标槽', TW.esc(a.slot)) : '')
      + (row.name === 'cut' && a.by ? kv('判定来源', a.by === 'ext' ? '外部检测器' : '内置 HOG') : '')
      + (row.name === 'cut' && a.hog != null ? kv('hog 距离', Number(a.hog).toFixed(3)) : '')
      + (row.name === 'dup' && a.block_max != null ? kv('块内最大差', Number(a.block_max).toFixed(4)) : '')
      + (row.name === 'dup' && a.all ? kv('阈值', '1（全部视为重复）') : '')
      + (sentence ? '<div class="twc-note">' + TW.esc(sentence) + '</div>' : '')
      + argsTable(a);
    return head(col, row.name === 'dup' ? 'dup 去重' : 'cut 切镜', '共 ' + row.count + ' 条')
      + '<div class="twc-b">' + body + '</div>';
  }

  /** 指标行：当前值、单位、峰值 */
  function metricCard(h, t) {
    const row = h.row;
    const near = TW.nearestPoint(row, t);
    const vmax = TW.peakOf(row);
    const col = TW.metricColor(row);
    const body = kv('当前值', near ? TW.fmtVal(near[1], row.unit) : '—')
      + kv('单位', row.unit || '—')
      + kv('峰值', TW.fmtVal(vmax, row.unit))
      + kv('采样点', (row.track || []).length + ' 个')
      + (near ? kv('最近采样', (near[0] / 1000).toFixed(3) + ' s') : '')
      + (row.info ? '<div class="twc-note">' + TW.esc(row.info) + '</div>' : '');
    return head(col, row.name, TW.groupLabel(h.group || row.group) + (row.cat ? ' · ' + row.cat : ''))
      + '<div class="twc-b">' + body + '</div>';
  }

  /** 线程泳道：这一格的 CPU / 状态 / 等待原因 */
  function threadCard(h, i) {
    const l = h.row;
    const u = (l.util || [])[i];
    const body = kv('CPU', u > 0 ? (u * 100).toFixed(0) + '%' : '—')
      + kv('状态', TW.esc((l.state || [])[i] || '—'))
      + kv('等待原因', TW.esc((l.wait || [])[i] || '—'))
      + kv('本格切换', (((l.ctx || [])[i]) || 0).toFixed(1) + ' 次')
      + kv('累计 CPU', (l.total_busy_ms / 1000).toFixed(2) + ' s');
    return head('#569cd6', l.name, '线程 · tid ' + l.tid)
      + '<div class="twc-b">' + body + '</div>';
  }

  // ---- 显示 / 隐藏 ----

  function show(px, py, html, key) {
    const el = S.tipEl;
    if (!el) return;
    if (cardKey !== key) { el.innerHTML = '<div class="twc">' + html + '</div>'; cardKey = key; }
    el.style.display = 'block';

    // 先量尺寸，再决定摆哪边：右/下边缘不够就翻到左侧/上方
    const w = el.offsetWidth, h = el.offsetHeight;
    const rect = S.cv.getBoundingClientRect();
    const vx = rect.left + px, vy = rect.top + py;   // 视口坐标
    let x = px + 16, y = py + 14;
    if (vx + 16 + w > window.innerWidth - 6) x = px - w - 16;
    if (vy + 14 + h > window.innerHeight - 6) y = py - h - 14;
    const maxX = Math.max(4, TW.W() - w - 4);
    const maxY = Math.max(4, TW.height() - h - 4);
    el.style.left = TW.clamp(x, 4, maxX) + 'px';
    el.style.top = TW.clamp(y, 4, maxY) + 'px';
  }

  TW.hoverHide = function () {
    const el = S.tipEl;
    if (!el) return;
    el.style.display = 'none';
    cardKey = null;
    if (S.hover) { S.hover = null; TW.draw(); }
  };

  TW.hoverCancelHide = function () {
    if (S.hideTimer) { clearTimeout(S.hideTimer); S.hideTimer = 0; }
  };

  TW.hoverScheduleHide = function () {
    if (!S.tipEl) return;
    TW.hoverCancelHide();
    S.hideTimer = setTimeout(function () {
      S.hideTimer = 0;
      TW.hoverHide();
    }, Math.max(0, S.detailDelayMs));
  };

  /** 折叠/重排后目标可能失效，立刻收起 */
  TW.hover.update = function (h, px, py, t, i) {
    if (!S.tipEl) return;
    if (!h) { TW.hoverScheduleHide(); return; }
    if (h.kind === 'head') {
      // 组头不弹卡片，只做高亮（提示"这行能拖、三角能折叠"）
      TW.hoverScheduleHide();
      markHover(h);
      return;
    }
    let key, html;
    if (h.kind === 'mark') { key = 'm|' + h.row.name + '|' + h.ev[0]; html = markCard(h); }
    else if (h.kind === 'metric') { key = 'g|' + h.row.name; html = metricCard(h, t); }
    else if (h.kind === 'thread') { key = 't|' + h.row.name + '|' + i; html = threadCard(h, i); }
    else if (h.kind === 'bar') {
      key = 'b|' + h.row.name + '|' + i + '|' + h.row.events.length;
      html = laneCard(h, i);
    } else return;
    show(px, py, html, key);
    markHover(h);
  };

  /** 只在悬停目标变了才重绘（描边），避免每次 mousemove 都重画整个画布 */
  function markHover(h) {
    const old = S.hover;
    const same = old && old.kind === h.kind && old.y === h.y
      && old.group === h.group
      && (!h.ev || old.ev === h.ev);
    if (same) return;
    S.hover = h;
    TW.draw();
  }

  TW.hover.clear = function () {
    TW.hoverCancelHide();
    TW.hoverHide();
  };

  /** 给预览页/调试用：当前卡片是否显示 */
  TW.hover.visible = function () {
    return !!(S.tipEl && S.tipEl.style.display === 'block');
  };
})(window.TW);
