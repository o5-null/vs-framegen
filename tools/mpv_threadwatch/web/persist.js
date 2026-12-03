"use strict";
/* 设置持久化：bridge 模式交给 Python 写 %APPDATA%，静态页退回 localStorage。
 *
 * 一份设置长这样（Python 侧按这个结构写文件）：
 *   {"version":1,"groups":["codec","vpy",...],"order":{"trace":[],"metric":[]},
 *    "merge":false,"collapsed":[],"spanMs":10000,"progress":"live",
 *    "panel":{"detailDelayMs":120}}
 *
 * bridge 模式下：改动只进内存并置 dirty，flushSettings() 取走 JSON 并清标记；
 * 静态页（没错就是 file:// 双击打开那个）直接写 localStorage 的 mpvtw.settings，
 * 读的时候兼容并迁移旧的 mpvtw.laneOrder / mpvtw.mergeParallel。
 */
(function (TW) {
  "use strict";

  const S = TW.S;

  // ---- localStorage 小包装（静态页可能禁用，全部吞掉异常）----

  function lsGetRaw(key) {
    try { return window.localStorage.getItem(key); } catch (e) { return null; }
  }

  function lsGetJSON(key) {
    const raw = lsGetRaw(key);
    if (!raw) return null;
    try { return JSON.parse(raw); } catch (e) { return null; }
  }

  function lsSet(key, val) {
    try { window.localStorage.setItem(key, val); } catch (e) { /* 禁用就只留内存 */ }
  }

  // ---- 快照 ----

  TW.persist = TW.persist || {};

  TW.persist.snapshot = function () {
    const order = S.order || {};
    return {
      version: 1,
      groups: (order.groups || []).slice(),
      order: {
        trace: (order.trace || []).slice(),
        metric: (order.metric || []).slice(),
      },
      merge: !!S.mergeParallel,
      collapsed: Array.from(S.collapsed),
      spanMs: S.spanMs,
      progress: S.progress,
      panel: { detailDelayMs: S.detailDelayMs },
    };
  };

  // ---- 归一化 ----

  function strList(v) {
    if (!Array.isArray(v)) return null;
    return v.filter(function (x) { return typeof x === 'string' && x; });
  }

  /** 只接受认识的字段，坏值一律当"没给"，免得一份脏设置把界面搞坏 */
  function normalize(o) {
    o = o || {};
    const ord = o.order || {};
    const panel = o.panel || {};
    const prog = o.progress;
    return {
      groups: strList(o.groups),
      order: { trace: strList(ord.trace), metric: strList(ord.metric) },
      merge: typeof o.merge === 'boolean' ? o.merge : null,
      collapsed: strList(o.collapsed),
      spanMs: (typeof o.spanMs === 'number' && isFinite(o.spanMs)) ? o.spanMs : null,
      progress: (prog === 'off' || prog === 'live' || prog === 'playback') ? prog : null,
      detailDelayMs: (typeof panel.detailDelayMs === 'number' && isFinite(panel.detailDelayMs))
        ? panel.detailDelayMs : null,
    };
  }

  // ---- 应用 ----

  TW.persist.apply = function (obj) {
    const n = normalize(obj);
    if (n.groups) S.order.groups = n.groups;
    if (n.order.trace) S.order.trace = n.order.trace;
    if (n.order.metric) S.order.metric = n.order.metric;
    if (n.merge != null) S.mergeParallel = n.merge;
    if (n.collapsed) S.collapsed = new Set(n.collapsed);
    if (n.spanMs != null) S.spanMs = Math.max(100, n.spanMs);
    if (n.progress) S.progress = n.progress;
    if (n.detailDelayMs != null) S.detailDelayMs = Math.max(0, n.detailDelayMs);
    S.dirty = false;   // 刚应用进来的就是"已落盘"的状态

    if (S.D) {
      TW.applyProgress();
      if (S.progress === 'playback') TW.startPlaybackLoop();
      TW.resize();
      TW.buildTables();
    }
    return n;
  };

  // ---- 读取（含旧键迁移）----

  function migrateLegacy() {
    const raw = lsGetRaw(TW.LEGACY_ORDER_KEY);
    const mrg = lsGetRaw(TW.LEGACY_MERGE_KEY);
    if (!raw && mrg == null) return null;
    let old = null;
    if (raw) { try { old = JSON.parse(raw); } catch (e) { old = null; } }
    old = old || {};
    return {
      version: 1,
      groups: old.groups || [],
      order: { trace: old.trace || [], metric: old.metric || [] },
      merge: mrg === '1',
      collapsed: [],
      spanMs: S.spanMs,
      progress: S.progress,
      panel: { detailDelayMs: S.detailDelayMs },
    };
  }

  /**
   * 启动时读一次。bridge 模式优先用宿主注入的 window.TW_SETTINGS；
   * 静态页读 localStorage，读不到旧键就顺手迁移（并立刻写回新键）。
   */
  TW.persist.load = function () {
    let obj = null, migrated = false;
    if (S.bridge) {
      obj = (typeof window.TW_SETTINGS === 'object' && window.TW_SETTINGS) || null;
    } else {
      obj = lsGetJSON(TW.SETTINGS_KEY);
      if (!obj) {
        const legacy = migrateLegacy();
        if (legacy) { obj = legacy; migrated = true; }
      }
    }
    if (obj) TW.persist.apply(obj);
    if (migrated) TW.persist.touch();
    return obj;
  };

  // ---- 写入 ----

  function writeLocal() {
    lsSet(TW.SETTINGS_KEY, JSON.stringify(TW.persist.snapshot()));
    S.dirty = false;
  }

  /** 任何设置改动都走这里：静态页立刻落盘，bridge 模式只置 dirty */
  TW.persist.touch = function () {
    S.dirty = true;
    if (!S.bridge) writeLocal();
  };

  /** 取走待写盘设置：bridge 下返回 JSON 字符串并清 dirty；静态页返回 null */
  TW.persist.flush = function () {
    if (!S.dirty) return null;
    if (!S.bridge) { writeLocal(); return null; }
    S.dirty = false;
    return JSON.stringify(TW.persist.snapshot());
  };

  TW.persist.hasDirty = function () { return !!S.dirty; };
})(window.TW);
