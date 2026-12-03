"use strict";
/* 分组布局与顺序：谁先谁后、每行摆在哪个 y、拖拽时的插入位置计算。
 *
 * 组键（codec/vpy/vfg/vsr/native/other/metric/thread）与默认顺序是
 * lanes_model.py 里的既有契约，这里只负责"按用户拖过的顺序摆出来"。
 */
(function (TW) {
  "use strict";

  const S = TW.S;

  // ---- 行集合 ----

  /** 桶型打点行（带时长的），按顺序排好 */
  TW.barRows = function () {
    const D = S.D;
    return TW.sortRows(((D && D.trace) || []).filter(function (r) { return !r.instant; }), 'trace');
  };

  /** 瞬时事件行（cut/dup），永远待在标记带里 */
  TW.markRows = function () {
    const D = S.D;
    return ((D && D.trace) || []).filter(function (r) { return r.instant; });
  };

  TW.metricRows = function () {
    const D = S.D;
    return TW.sortRows((D && D.metrics) || [], 'metric');
  };

  // ---- 排序 ----

  /**
   * 用户拖过的顺序优先；没拖过的按"组序 + 基线名 + 并行度序号"，
   * 这样合并后的 pop / pop 2 / pop 3 不会被字母序打乱。
   */
  TW.sortRows = function (rows, kind) {
    const D = S.D;
    const rank = S.order[kind] || [];
    const at = function (r) {
      const i = rank.indexOf(r.name);
      return i < 0 ? 1e6 : i;
    };
    const baseGroups = (D && D.groups && D.groups.length) ? D.groups : TW.GROUP_DEFAULT;
    return rows.slice().sort(function (a, b) {
      const d = at(a) - at(b);
      if (d) return d;
      const ag = baseGroups.indexOf(a.group);
      const bg = baseGroups.indexOf(b.group);
      if (ag !== bg) return ag - bg;
      if ((a.base || a.name) !== (b.base || b.name))
        return (a.base || a.name) < (b.base || b.name) ? -1 : 1;
      return (a.adj || 0) - (b.adj || 0);
    });
  };

  /** 有数据且顺序未指定的组按默认顺序补齐；用户拖过的组保持原位 */
  TW.groupSeq = function () {
    const D = S.D;
    const present = new Set();
    for (const r of ((D && D.trace) || [])) present.add(r.group);
    for (const r of ((D && D.metrics) || [])) present.add(r.group);
    if (((D && D.lanes) || []).length) present.add('thread');
    const seq = (S.order.groups || []).filter(function (x) { return present.has(x); });
    const base = (D && D.groups && D.groups.length) ? D.groups : TW.GROUP_DEFAULT;
    for (const gname of base) if (present.has(gname) && seq.indexOf(gname) < 0) seq.push(gname);
    // 未在 base 里出现的组（插件新加的类别）接在最后
    for (const gname of present) if (seq.indexOf(gname) < 0) seq.push(gname);
    // 线程组永远垫底：它只是"主线程在等谁"的背景，排在前面会把 vfg/超分
    // 推到首屏之外（旧设置里存过 ["thread","metric"]，正好造成这个现象）
    const ti = seq.indexOf('thread');
    if (ti >= 0 && ti !== seq.length - 1) { seq.splice(ti, 1); seq.push('thread'); }
    return seq;
  };

  // ---- 布局 ----

  TW.bandH = function () { return TW.markRows().length ? TW.MARK_H : 0; };

  /**
   * 组头 + 组内容。返回 [{group, title, y, h, count, collapsed, rows:[{kind,row,y,group}]}]
   * 折叠的组只留组头（count 仍然是折叠前的工作量，供"（N 行）"提示用）。
   */
  TW.layout = function () {
    const D = S.D;
    const out = [];
    if (!D) return out;
    let y = TW.PAD_T + TW.bandH();
    const metrics = TW.metricRows();
    const bars = TW.barRows();
    for (const gname of TW.groupSeq()) {
      const items = [];
      if (gname === 'thread') {
        (D.lanes || []).forEach(function (l, i) { items.push({ kind: 'thread', row: l, idx: i }); });
      } else {
        for (const r of metrics) if (r.group === gname) items.push({ kind: 'metric', row: r });
        for (const r of bars) if (r.group === gname) items.push({ kind: 'bar', row: r });
      }
      if (!items.length) continue;
      const collapsed = S.collapsed.has(gname);
      const head = {
        group: gname, title: TW.groupLabel(gname), y: y, h: TW.HEAD_H,
        count: items.length, collapsed: collapsed, rows: [],
      };
      y += TW.HEAD_H;
      if (!collapsed) {
        for (const it of items) {
          it.y = y; it.group = gname;
          head.rows.push(it);
          y += TW.ROW;
        }
      }
      out.push(head);
    }
    return out;
  };

  TW.height = function () {
    const top = TW.PAD_T + TW.bandH();
    let h = top + TW.PAD_B;
    for (const grp of TW.layout()) h += grp.h + grp.rows.length * TW.ROW;
    return Math.max(h, top + TW.PAD_B);
  };

  // ---- 顺序提交（松手时才调，拖动过程只算插入位置）----

  /** 把泳道移到目标位置：同类内换序（kind 用 'bar'/'metric'，落盘键是 trace/metric）*/
  TW.commitRowOrder = function (name, kind, beforeName) {
    const D = S.D;
    const key = kind === 'metric' ? 'metric' : 'trace';
    const list = (S.order[key] || []).slice();
    if (list.indexOf(name) < 0) {
      // 首次拖动：以当前视觉顺序初始化，之后就在这份数组上换位
      const cur = key === 'trace'
        ? TW.sortRows((D.trace || []).filter(function (r) { return !r.instant; }), 'trace')
            .map(function (r) { return r.name; })
        : TW.sortRows(D.metrics || [], 'metric').map(function (r) { return r.name; });
      list.length = 0;
      for (const n of cur) list.push(n);
    }
    const from = list.indexOf(name);
    if (from >= 0) list.splice(from, 1);
    let to = beforeName == null ? list.length : list.indexOf(beforeName);
    if (to < 0) to = list.length;
    list.splice(to, 0, name);
    S.order[key] = list;
    TW.persist.touch();
  };

  /** 整组移动：插到 beforeGroup 前面（null = 末尾） */
  TW.commitGroupOrder = function (gname, beforeGroup) {
    const seq = TW.groupSeq().slice();
    const from = seq.indexOf(gname);
    if (from >= 0) seq.splice(from, 1);
    let to = beforeGroup == null ? seq.length : seq.indexOf(beforeGroup);
    if (to < 0) to = seq.length;
    seq.splice(to, 0, gname);
    S.order.groups = seq;
    TW.persist.touch();
  };

  // ---- 拖拽时的插入位置 ----

  /** 组拖拽：按"块中点"决定插到哪个组前面 */
  TW.findGroupDrop = function (y) {
    const groups = TW.layout();
    if (!groups.length) return null;
    for (const grp of groups) {
      const h = grp.h + grp.rows.length * TW.ROW;
      if (y < grp.y + h / 2) return { before: grp.group, y: grp.y };
    }
    const last = groups[groups.length - 1];
    const h = last.h + last.rows.length * TW.ROW;
    return { before: null, y: last.y + h };
  };

  /** 行拖拽：只在同类型（trace/metric）内找插入点，排除自己 */
  TW.findRowDrop = function (kind, y, excludeName) {
    const rows = [];
    for (const grp of TW.layout())
      for (const it of grp.rows)
        if (it.kind === kind && it.row.name !== excludeName) rows.push(it);
    if (!rows.length) return null;
    for (const it of rows) {
      if (y < it.y + TW.ROW / 2) return { before: it.row.name, y: it.y + TW.LANE_GAP / 2 };
    }
    const last = rows[rows.length - 1];
    return { before: null, y: last.y + TW.ROW - TW.LANE_GAP / 2 };
  };

  // ---- 折叠 ----

  TW.isCollapsed = function (gname) { return S.collapsed.has(gname); };

  TW.toggleCollapse = function (gname) {
    if (S.collapsed.has(gname)) S.collapsed.delete(gname);
    else S.collapsed.add(gname);
    TW.hover.clear();
    TW.persist.touch();
    TW.resize();
  };
})(window.TW);
