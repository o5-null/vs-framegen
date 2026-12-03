"use strict";
/* 数据模型与时间窗：mount/push/setTrace/setMetrics，以及播放进度、缩放窗口。
 *
 * 上游（Python 采样器）只往这里塞原始字段，画什么、怎么排是 layout/draw 的事；
 * 这里顺带放"媒体时间 -> 采样墙钟"的锚点换算，播放模式的游标靠它对齐。
 */
(function (TW) {
  "use strict";

  const S = TW.S;
  const MAX_ANCHORS = 240;

  // ---- 挂载与增量 ----

  function normalize(D) {
    D.lanes = D.lanes || [];
    D.trace = D.trace || [];
    D.metrics = D.metrics || [];
    D.dt = D.dt || [];
    for (const l of D.lanes) {
      l.util = l.util || []; l.state = l.state || [];
      l.wait = l.wait || []; l.ctx = l.ctx || [];
      l.total_ctx = l.total_ctx || 0;
    }
    return D;
  }

  /** 一次性挂载：静态导出页直接给全量数据 */
  TW.mount = function (data) {
    S.D = normalize(data);
    if (!S.cv) {
      S.cv = document.getElementById('cv');
      S.g = S.cv ? S.cv.getContext('2d') : null;
      S.tipEl = document.getElementById('tip');
      TW.hoverBindCard(S.tipEl);   // 把宿主的 #tip 改造成卡片容器（注入卡片样式）
      // 顺序/合并/折叠/窗宽都从设置里恢复（bridge 模式由宿主注入）
      TW.persist.load();
      TW.bindEvents();
    }
    TW.rebuildEdges();
    S.follow = false;
    S.anchors = [];
    S.view = { t0: 0, t1: Math.max(1, TW.totalMs()) };
    TW.resize();
    TW.buildTables();
    return S.D;
  };

  /** GUI 实时视图的起点：先挂一个空模型，之后靠 push 长出来 */
  TW.live = function (meta) {
    return TW.mount(Object.assign({
      pid: '?', samples: 0, interval_ms: 10, dt: [], wall_ms: 0,
      ticks_per_ns: 0, cores: 0, lanes: [], trace: [], metrics: [],
    }, meta || {}));
  };

  function ensureLane(D, tid, name) {
    let l = D.lanes.find(function (x) { return x.tid === tid; });
    if (l) return l;
    l = {
      tid: tid, name: name, util: [], state: [], wait: [], ctx: [],
      total_busy_ms: 0, total_ctx: 0,
      anon_count: 0, anon_peak_cores: 0, wait_profile: {},
      _waitHist: {},
    };
    D.lanes.push(l);
    return l;
  }

  /** 增量追加一批格（GUI 实时） */
  TW.push = function (tick) {
    const D = S.D;
    if (!D) return;
    const first = D.samples | 0;
    const dtArr = tick.dt || [];
    const k = dtArr.length;
    if (!k) return;
    for (const d of dtArr) D.dt.push(d);
    D.samples = first + k;
    if (tick.dropped != null) D.dropped = tick.dropped;

    for (const r of (tick.lanes || [])) {
      let l = D.lanes.find(function (x) { return x.tid === r.tid; });
      if (!l) l = ensureLane(D, r.tid, r.name);
      l._seen = D.samples;          // 后端这一批还带着它
      if (r.anon_count) { l.anon_count = r.anon_count; l.anon_peak_cores = r.anon_peak_cores; }
      if (r.tctx != null) l.total_ctx = r.tctx;
      while (l.util.length < first) {
        l.util.push(0); l.state.push(''); l.wait.push(''); l.ctx.push(0);
      }
      for (let i = 0; i < k; i++) {
        const idx = first + i;
        l.util[idx] = r.u[i] != null ? r.u[i] : 0;
        l.state[idx] = r.s ? r.s[i] : '';
        l.wait[idx] = r.w ? r.w[i] : '';
        l.ctx[idx] = r.c ? (r.c[i] || 0) : 0;
        const wv = l.wait[idx];
        if (wv && wv !== '-') l._waitHist[wv] = (l._waitHist[wv] || 0) + 1;
      }
      l.total_busy_ms += r.b || 0;
      l.total_ctx += (r.c || []).reduce(function (a, v) { return a + (v || 0); }, 0);
    }
    for (const l of D.lanes) {
      while (l.util.length < D.samples) {
        l.util.push(0); l.state.push(''); l.wait.push(''); l.ctx.push(0);
      }
    }

    // 实测格间隔：采样线程受调度影响，真实间隔往往远大于名义 10 ms。
    // 时间轴、指标横坐标、最小窗宽都以它为准。
    const tmNow = TW.totalMs();
    const realMs = D.samples > 0 ? Math.max(tmNow / D.samples, 0.001) : (D.interval_ms || 10);
    D.real_ms = realMs;

    // 回收陈旧泳道：后端每批只发最近活跃的线程，长时间没被发到说明它已经退出
    // （或整个窗口内都没占用），留着只会变成一条永远空白的行。留 1.5 倍窗宽。
    const keepMs = Math.max(10000, (S.spanMs || 10000) * 1.5);
    const maxGap = Math.max(20, Math.ceil(keepMs / realMs));
    D.lanes = D.lanes.filter(function (l) {
      return (D.samples - (l._seen || 0)) <= maxGap;
    });

    // 采样侧每 50 格重排一次线程顺序（按累计 CPU），跟 DevTools 的习惯一致
    if (D.samples % 50 === 0) D.lanes.sort(function (a, b) { return b.total_busy_ms - a.total_busy_ms; });

    let busy = 0;
    for (const l of D.lanes) busy += l.total_busy_ms;
    const tm = TW.totalMs();
    D.cores = tm > 0 ? busy / tm : 0;
    for (const l of D.lanes) {
      const keys = Object.keys(l._waitHist || {});
      if (!keys.length) continue;
      let sum = 0;
      for (const kk of keys) sum += l._waitHist[kk];
      l.wait_profile = {};
      for (const kk of keys) l.wait_profile[kk] = l._waitHist[kk] / (sum || 1);
    }

    TW.rebuildEdges();
    TW.applyProgress();
    TW.resize();
    if (TW.now() - S.pendingTable > 500) { S.pendingTable = TW.now(); TW.buildTables(); }
  };

  /** 替换打点行（带 group/label/base/adj） */
  TW.setTrace = function (rows) {
    if (!S.D) return;
    S.D.trace = rows || [];
    TW.resize();
    TW.buildTables();
  };

  /** 指标行：整批替换（采样侧每次都带全量 track，量很小） */
  TW.setMetrics = function (rows) {
    const D = S.D;
    if (!D) return;
    const prev = new Map((D.metrics || []).map(function (r) { return [r.name, r]; }));
    D.metrics = (rows || []).map(function (r) {
      // 进程 CPU 这类逐格指标是单点 track，要累积起来才成曲线
      const old = prev.get(r.name);
      if (old && r.track && r.track.length === 1) {
        const t = old.track || [];
        const last = t.length ? t[t.length - 1][0] : -1;
        if (r.track[0][0] > last) t.push(r.track[0]);
        return Object.assign({}, r, { track: t });
      }
      return r;
    });
    TW.resize();
  };

  TW.setMergeParallel = function (on) {
    S.mergeParallel = !!on;
    TW.persist.touch();
    if (S.D) { TW.resize(); TW.buildTables(); }
  };

  TW.setOrder = function (o) {
    if (o) {
      S.order = Object.assign({}, S.order, o);
      TW.persist.touch();
    }
    TW.resize();
  };

  TW.data = function () { return S.D; };

  // ---- 时间窗 ----

  /** 一格的实测毫秒数（未推送前退回名义值） */
  function stepMs() {
    const D = S.D;
    return Math.max((D && (D.real_ms || D.interval_ms)) || 10, 0.001);
  }
  TW.stepMs = stepMs;

  TW.clampView = function () {
    const v = S.view, D = S.D;
    const tm = TW.totalMs();
    if (tm <= 0) { v.t0 = 0; v.t1 = 1; return; }
    let span = Math.min(v.t1 - v.t0, tm);
    const minSpan = Math.max(stepMs() * 4, 1);
    if (span < minSpan) span = minSpan;
    if (v.t0 < 0) v.t0 = 0;
    v.t1 = v.t0 + span;
    if (v.t1 > tm) { v.t1 = tm; v.t0 = Math.max(0, tm - span); }
  };

  TW.applyFollow = function () {
    if (!S.follow || !S.D) return;
    const tm = TW.totalMs();
    const span = Math.min(S.spanMs, Math.max(tm, stepMs() * 10));
    S.view.t1 = tm;
    S.view.t0 = Math.max(0, tm - span);
  };

  /** 用户一动手（缩放/平移/拖拽）就退出跟随，跟老版一致 */
  TW.takeManual = function () {
    S.follow = false;
    if (S.progress !== 'off') { S.progress = 'off'; TW.stopPlaybackLoop(); }
  };

  TW.setFollow = function (on) {
    S.follow = !!on;
    TW.applyFollow();
    TW.draw();
  };

  TW.isFollow = function () { return S.follow; };

  TW.setSpan = function (ms) {
    S.spanMs = Math.max(100, ms || 1000);
    TW.applyFollow();
    TW.draw();
    TW.persist.touch();
  };

  // ---- 媒体进度 -> 采样墙钟 ----

  TW.mediaToWall = function (pos) {
    const anchors = S.anchors;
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
  };

  TW.currentMediaPos = function () {
    const m = S.media;
    if (!m || m.pos == null) return null;
    if (m.pause) return m.pos;
    const sp = m.speed > 0 ? m.speed : 1;
    return m.pos + (TW.now() - m.perf) / 1000 * sp;
  };

  TW.applyPlayback = function () {
    const pos = TW.currentMediaPos();
    // 播放模式依赖 IPC 拿 time-pos；没接上 IPC（用户手动启动/没补 --input-ipc-server）
    // 时不应该停在"整段全览"，那会把所有柱子压成一条线，看起来全是空泳道。
    if (pos == null || !S.D) { S.follow = true; TW.applyFollow(); return; }
    const wall = TW.mediaToWall(pos);
    if (wall == null) { S.follow = true; TW.applyFollow(); return; }
    const tm = TW.totalMs();
    const span = Math.min(S.spanMs, Math.max(tm, stepMs() * 10));
    S.view.t0 = Math.max(0, Math.min(wall - span, Math.max(0, tm - span)));
    S.view.t1 = S.view.t0 + span;
  };

  function tickPlayback() {
    if (S.progress !== 'playback') { S.rafId = 0; return; }
    TW.applyPlayback();
    TW.draw();
    S.rafId = requestAnimationFrame(tickPlayback);
  }

  TW.startPlaybackLoop = function () {
    if (!S.rafId) S.rafId = requestAnimationFrame(tickPlayback);
  };

  TW.stopPlaybackLoop = function () {
    if (S.rafId) { cancelAnimationFrame(S.rafId); S.rafId = 0; }
  };

  /** push 之后、切换模式时统一调一次，把当前模式对应的窗位摆好 */
  TW.applyProgress = function () {
    if (S.progress === 'playback') TW.applyPlayback();
    else if (S.progress === 'live') { S.follow = true; TW.applyFollow(); }
  };

  TW.setProgress = function (mode) {
    S.progress = (mode === 'playback' || mode === 'off') ? mode : 'live';
    S.follow = S.progress === 'live';
    if (S.progress === 'playback') { TW.applyPlayback(); TW.startPlaybackLoop(); }
    else { TW.stopPlaybackLoop(); TW.applyFollow(); }
    TW.draw();
    TW.persist.touch();
  };

  TW.setMedia = function (m) {
    if (!m || m.pos == null) { S.media = null; return; }
    S.media = { pos: m.pos, speed: m.speed || 1, pause: !!m.pause, perf: TW.now() };
    if (m.wall != null) {
      S.anchors.push({ pos: m.pos, wall: m.wall, speed: S.media.speed });
      if (S.anchors.length > MAX_ANCHORS) S.anchors.shift();
    }
  };

  TW.playhead = function () {
    if (S.progress !== 'playback') return null;
    const pos = TW.currentMediaPos();
    if (pos == null) return null;
    return TW.mediaToWall(pos);
  };

  // ---- 派生数据 ----

  /** 每格的线程占用总和（顶部并行度曲线） */
  TW.sumPer = function () {
    const D = S.D;
    const n = (D && D.samples) | 0;
    const s = new Float64Array(n);
    if (!D) return s;
    for (const l of D.lanes)
      for (let i = 0; i < n; i++) {
        const u = l.util[i];
        if (u > 0) s[i] += u;
      }
    return s;
  };

  /** 把 cut / dup / pop / wait / submit / generate 的 args 说成一句人话 */
  TW.describeArgs = function (name, a) {
    if (!a) return '';
    const at = (a.n != null && a.slot != null) ? '帧 ' + a.n + '（源 ' + a.src + ' 槽 ' + a.slot + '）' : '';
    if (name === 'cut') {
      const by = a.by === 'ext' ? '外部检测器' : '内置检测器';
      const v = a.by === 'ext'
        ? 'next=' + a.next + ' prev=' + a.prev
        : 'hog=' + Number(a.hog != null ? a.hog : 0).toFixed(3);
      return (at + ' ' + by + ' ' + v).trim();
    }
    if (name === 'dup') {
      return (at + ' ' + (a.all ? '阈值=1 全部视为重复' : 'block_max=' + Number(a.block_max != null ? a.block_max : 0).toFixed(4))).trim();
    }
    if (name === 'pop' || name === 'wait') {
      // 主线程等待：wall 与 gpu 之差就是"这一对里主线程干等 GPU 的时间"
      const w = a.wall_ms, gp = a.gpu_ms;
      const idle = (w != null && gp != null) ? Math.max(0, w - gp) : null;
      return '对 ' + a.pair + '  槽 ' + a.slot + '  wall ' + Number(w != null ? w : 0).toFixed(2)
        + '  gpu ' + Number(gp != null ? gp : 0).toFixed(2)
        + (idle != null ? '  主线程等 ' + idle.toFixed(2) + ' ms' : '')
        + (a.frames != null ? '  帧 ' + a.frames : '')
        + (a.inflight != null ? '  在飞 ' + a.inflight : '');
    }
    if (name === 'submit') {
      return '对 ' + a.pair + '  槽 ' + a.slot + '  在飞 ' + a.inflight;
    }
    if (name === 'generate') {
      return '槽 ' + a.slot + '  源 ' + a.src
        + '  eval ' + Number(a.eval_ms != null ? a.eval_ms : 0).toFixed(2)
        + '  upload ' + Number(a.upload_ms != null ? a.upload_ms : 0).toFixed(2)
        + '  readback ' + Number(a.readback_ms != null ? a.readback_ms : 0).toFixed(2)
        + '  gpu ' + Number(a.gpu_ms != null ? a.gpu_ms : 0).toFixed(2);
    }
    return at;
  };

  /** 打点行的事件合计（ms） */
  TW.sumDur = function (row) {
    let s = 0;
    for (const e of (row.events || [])) s += (e[1] || 0);
    return s;
  };

  /** 指标行在指定时刻最近的一个采样点 */
  TW.nearestPoint = function (row, t) {
    const pts = row.track || [];
    let near = null;
    for (const p of pts) if (!near || Math.abs(p[0] - t) < Math.abs(near[0] - t)) near = p;
    return near;
  };

  /** 指标行的峰值（整条 track） */
  TW.peakOf = function (row) {
    let vmax = 0;
    for (const p of (row.track || [])) if (p[1] > vmax) vmax = p[1];
    return vmax;
  };
})(window.TW);
