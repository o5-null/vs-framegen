"use strict";
/* 线程 + 泳道时间线 · 共享核心：常量、几何换算、小工具、全局状态。
 *
 * 这个目录里的每个文件都是一个 IIFE，只往 window.TW 上挂东西，不用
 * import/export；按 MANIFEST 的顺序用换行拼起来，就是原来那份单文件
 * timeline.js 的等价物（静态导出页要能双击 file:// 打开，所以不能拆成
 * ES module，也不能有构建步骤）。
 */
window.TW = window.TW || {};
(function (TW) {
  "use strict";

  // ---- 画布几何 ----

  TW.LANE_H = 46;                  // 单条泳道高度
  TW.LANE_GAP = 6;                 // 泳道之间的空隙
  TW.ROW = TW.LANE_H + TW.LANE_GAP;
  // 顶部留一条 16px 的事件标记带：切镜/去重这种"瞬时"判定画成竖线，不占泳道
  TW.MARK_H = 16;
  // 左侧标签宽度要容得下"原生滤镜 / pop  中位 12.34 ms"
  TW.PAD_L = 210;
  TW.PAD_R = 70;
  TW.PAD_T = 64;
  TW.PAD_B = 26;
  // 组头：可整块拖动、点三角折叠的小标题条
  TW.HEAD_H = 20;
  // 组头左侧三角的点击热区宽度（超过它才是"拖整组"）
  TW.TRI_W = 26;

  // 线程泳道柱子的配色（按泳道序号轮转）
  TW.COLORS = ['#569cd6', '#4ec9b0', '#ce9178', '#dcdcaa', '#c586c0', '#9cdcfe',
               '#b5cea8', '#d7ba7d', '#f48771', '#7f9f7f', '#e2b0ff', '#86c691'];
  // 瞬时事件（标记带）的颜色
  TW.TRACE_COLS = { cut: '#f48771', dup: '#d7ba7d' };
  // 合并行里每个打点名的固定颜色（按第一次出现的顺序分配，重绘不跳色）
  TW.PART_COLS = ['#4ec9b0', '#dcdcaa', '#c586c0', '#9cdcfe',
                  '#f48771', '#d7ba7d', '#b5cea8', '#ce9178'];

  // 同一行在泳道/标记带/浮层里必须同色：颜色规则只留这一份
  TW.barColor = function (row) {
    return TW.TRACE_COLS[row.base || row.name] || '#4ec9b0';
  };
  TW.markColor = function (row) {
    return TW.TRACE_COLS[row.name] || '#9cdcfe';
  };
  TW.metricColor = function (row) {
    if (row.cat === 'pcie') return '#c586c0';
    return row.unit === 'MiB' ? '#9cdcfe' : '#4ec9b0';
  };

  // 组的默认顺序与显示名（组键是 lanes_model.py 里的既有契约，不能改）
  TW.GROUP_DEFAULT = ['codec', 'vpy', 'vfg', 'vsr', 'native', 'other', 'metric', 'thread'];
  TW.GROUP_LABEL = {
    codec: '编解码', vpy: 'VS 脚本', vfg: 'VS 帧生成', vsr: 'VS 超分',
    native: '原生滤镜', other: '其它打点', metric: 'GPU/显存/PCIe', thread: '线程',
  };

  // ---- 设置持久化的键名 ----

  TW.SETTINGS_KEY = 'mpvtw.settings';      // 新的统一键（JSON，schema 见 persist.js）
  TW.LEGACY_ORDER_KEY = 'mpvtw.laneOrder'; // 旧键：只读一次，读到就迁到新键
  TW.LEGACY_MERGE_KEY = 'mpvtw.mergeParallel';

  // ---- 运行时状态 ----
  // 拆分之后没有模块级闭包了，所有可变状态集中挂在 TW.S 上，各模块共享。
  TW.S = {
    D: null,                       // 数据模型（静态页直接用它，GUI 里持续增长）
    cv: null, g: null, tipEl: null,
    edges: new Float64Array(2),    // 每格结束时刻（ms），长度 = samples + 1
    view: { t0: 0, t1: 1 },        // 当前可见时间窗（ms）
    follow: false,                 // 是否吸附到最新时刻
    spanMs: 10000,                 // 实时/播放模式的可见窗宽
    progress: 'live',              // 'off' / 'live' / 'playback'
    media: null,                   // {pos, speed, pause, perf}
    mergeParallel: false,          // 同类合并开关（数据侧已合并，这里只影响文案）
    order: {},                     // 用户拖出来的顺序 {groups:[], trace:[], metric:[]}
    collapsed: new Set(),          // 折叠起来的组名
    anchors: [],                   // 媒体时间 -> 采样墙钟的锚点（播放进度对齐用）
    rafId: 0,                      // 播放模式的重绘循环
    pendingTable: 0,               // 底部表格的节流时间戳
    pan: null,                     // 平移拖拽 {x, v0, v1}
    dragUI: null,                  // 顺序拖拽的状态（见 interact.js）
    hover: null,                   // 当前悬停目标（只用来描边高亮）
    hideTimer: 0,                  // 浮层延迟隐藏的定时器
    detailDelayMs: 120,            // 鼠标离开浮层后延迟多久隐藏（可被设置覆盖）
    partColMap: new Map(),
    // bridge 模式：Python 宿主会先置 window.TW_BRIDGE = true，设置改内存等 flush
    bridge: (typeof window !== 'undefined' && window.TW_BRIDGE === true),
    dirty: false,                  // 有还没 flush 出去的设置
  };

  const S = TW.S;

  // ---- 几何换算 ----

  /** 画布 CSS 宽度（绘制坐标全用 CSS 像素） */
  TW.W = function () {
    const cv = S.cv;
    return cv ? cv.width / (window.devicePixelRatio || 1) : 0;
  };

  TW.plotW = function () {
    return Math.max(10, TW.W() - TW.PAD_L - TW.PAD_R);
  };

  /** 时间(ms) -> 画布 x */
  TW.xOf = function (t) {
    const v = S.view;
    return TW.PAD_L + (t - v.t0) / Math.max(1e-9, v.t1 - v.t0) * TW.plotW();
  };

  /** x -> 时间(ms)；与 TW.xOf 互逆，交互里到处要用 */
  TW.tOf = function (x) {
    const v = S.view;
    return v.t0 + (x - TW.PAD_L) / TW.plotW() * (v.t1 - v.t0);
  };

  TW.totalMs = function () {
    const e = S.edges;
    return e.length > 1 ? e[e.length - 1] : 0;
  };

  /** 用 dt 重建"每格结束时刻"表 */
  TW.rebuildEdges = function () {
    const D = S.D;
    if (!D) return;
    const n = D.samples | 0;
    const dt = D.dt || [];
    const e = new Float64Array(n + 1);
    for (let i = 0; i < n; i++) e[i + 1] = e[i] + (dt[i] || D.interval_ms || 10);
    S.edges = e;
  };

  /** t(ms) -> 格号（二分） */
  TW.laneOf = function (t) {
    const e = S.edges;
    let lo = 0, hi = e.length - 1;
    while (lo < hi) { const m = (lo + hi) >> 1; if (e[m + 1] <= t) lo = m + 1; else hi = m; }
    return Math.max(0, Math.min(e.length - 2, lo));
  };

  // ---- 小工具 ----

  TW.clamp = function (v, a, b) { return v < a ? a : v > b ? b : v; };

  TW.now = function () { return window.performance ? performance.now() : Date.now(); };

  /** 数值 + 单位，按量级选小数位（与原实现一致） */
  TW.fmtVal = function (v, unit) {
    const a = Math.abs(v);
    const t = a >= 1000 ? v.toFixed(0) : a >= 100 ? v.toFixed(1) : a >= 10 ? v.toFixed(1) : v.toFixed(2);
    return t + (unit ? ' ' + unit : '');
  };

  /** 浮层里展示参数值：整数原样，小数保留 3 位 */
  TW.fmtArg = function (v) {
    if (v == null) return '—';
    if (typeof v === 'number') {
      if (!isFinite(v)) return String(v);
      return Number.isInteger(v) ? String(v) : String(Math.round(v * 1000) / 1000);
    }
    if (typeof v === 'boolean') return v ? '是' : '否';
    if (typeof v === 'object') { try { return JSON.stringify(v); } catch (e) { return String(v); } }
    return String(v);
  };

  TW.esc = function (s) {
    return String(s == null ? '' : s).replace(/[&<>"]/g, function (c) {
      return c === '&' ? '&amp;' : c === '<' ? '&lt;' : c === '>' ? '&gt;' : '&quot;';
    });
  };

  /** 圆角矩形（Qt 自带的 WebEngine 版本较旧，不依赖 ctx.roundRect） */
  TW.roundRect = function (g, x, y, w, h, r) {
    const rr = Math.min(r, h / 2, w / 2);
    g.beginPath();
    g.moveTo(x + rr, y);
    g.lineTo(x + w - rr, y);
    g.arcTo(x + w, y, x + w, y + rr, rr);
    g.lineTo(x + w, y + h - rr);
    g.arcTo(x + w, y + h, x + w - rr, y + h, rr);
    g.lineTo(x + rr, y + h);
    g.arcTo(x, y + h, x, y + h - rr, rr);
    g.lineTo(x, y + rr);
    g.arcTo(x, y, x + rr, y, rr);
    g.closePath();
  };

  /** 组名 -> 显示名 */
  TW.groupLabel = function (gname) {
    return TW.GROUP_LABEL[gname] || gname;
  };
})(window.TW);
