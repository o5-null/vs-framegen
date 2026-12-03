"use strict";
/* 交互：平移、缩放、拖拽重排、悬停浮层分发、快捷关闭。
 *
 * 拖拽重排跟旧版最大的差别——旧版在 mousemove 里当场交换顺序，鼠标一抖
 * 行就乱跳；这里拖动过程只**算插入位置**并画一条指示线，松手才提交顺序，
 * 拖出画布或按 Esc 直接放弃。
 */
(function (TW) {
  "use strict";

  const S = TW.S;
  const DRAG_THRESHOLD = 3;   // 超过 3px 才算拖，否则当点击

  let bound = false;

  // ---- 光标/选区的小工具 ----

  function setDraggingUI(on) {
    if (!S.cv) return;
    S.cv.style.cursor = on ? 'grabbing' : 'default';
    document.body.style.userSelect = on ? 'none' : '';
    if (on) document.body.style.cursor = 'grabbing';
    else document.body.style.cursor = '';
  }

  /** 取消拖拽：恢复选区/光标、丢掉状态、不提交任何顺序 */
  function abortDrag() {
    if (!S.dragUI) return;
    S.dragUI = null;
    setDraggingUI(false);
    TW.draw();
  }

  // ---- 坐标 ----

  function pos(e) {
    const r = S.cv.getBoundingClientRect();
    return { x: e.clientX - r.left, y: e.clientY - r.top, r: r };
  }

  function outside(px, py, r) {
    return px < 0 || py < 0 || px > r.width || py > r.height;
  }

  // ---- 挂载 ----

  TW.bindEvents = function () {
    if (bound) return;
    bound = true;

    const cv = S.cv;
    if (!cv) return;

    cv.addEventListener('mousedown', onDown);
    cv.addEventListener('wheel', onWheel, { passive: false });
    cv.addEventListener('dblclick', onDblClick);
    cv.addEventListener('mouseleave', function () {
      if (!S.dragUI) TW.hoverScheduleHide();
    });
    window.addEventListener('mousemove', onMove);
    window.addEventListener('mouseup', onUp);
    window.addEventListener('resize', function () { TW.resize(); });
    window.addEventListener('keydown', onKey);
  };

  // ---- 按下：决定这次是"折叠/拖组/拖行/平移" ----

  function onDown(e) {
    if (e.button !== 0) return;
    const p = pos(e);
    const h = TW.hit(p.y);

    if (h && h.kind === 'head') {
      if (p.x < TW.TRI_W) {              // 点三角 = 折叠/展开整组
        TW.toggleCollapse(h.group);
        e.preventDefault();
        return;
      }
      startDrag('group', h.group, null, p);
      e.preventDefault();
      return;
    }

    // 左侧标签区里按住某一行 = 在同类内换序
    if (h && p.x < TW.PAD_L && (h.kind === 'bar' || h.kind === 'metric')) {
      startDrag('row', h.row.name, h.kind, p);
      e.preventDefault();
      return;
    }

    // 其余位置：平移时间窗
    S.pan = { x: p.x, v0: S.view.t0, v1: S.view.t1 };
    TW.takeManual();
    TW.hover.clear();
    S.cv.style.cursor = 'grabbing';
    e.preventDefault();
  }

  function startDrag(kind, name, rowKind, p) {
    TW.hover.clear();
    S.dragUI = {
      kind: kind, name: name, rowKind: rowKind,
      px: p.x, py: p.y, startY: p.y, moved: false,
      target: null, cancelled: false,
    };
    S.pan = null;
    S.cv.style.cursor = 'grabbing';
  }

  // ---- 移动：拖拽只算插入位置；否则平移或悬停 ----

  function onMove(e) {
    // 鼠标在浮层里（选文字/滚动）：既不隐藏也不动画面
    if (S.tipEl && e.target && e.target.nodeType === 1 && S.tipEl.contains(e.target)) {
      TW.hoverCancelHide(); return;
    }

    const p = pos(e);
    const d = S.dragUI;

    if (d) {
      if (!d.moved) {
        // 纵向没超过阈值就当手抖（换序只认上下方向）
        if (Math.abs(p.y - d.startY) < DRAG_THRESHOLD) return;
        d.moved = true;
        setDraggingUI(true);
        TW.hoverHide();
      }

      d.px = p.x; d.py = p.y;
      d.cancelled = outside(p.x, p.y, p.r);
      d.target = d.cancelled ? null
        : (d.kind === 'group' ? TW.findGroupDrop(p.y)
                              : TW.findRowDrop(d.rowKind, p.y, d.name));
      TW.draw();
      e.preventDefault();
      return;
    }

    if (S.pan) {
      const plotW = TW.plotW();
      const dt = (p.x - S.pan.x) / plotW * (S.pan.v1 - S.pan.v0);
      S.view.t0 = S.pan.v0 - dt;
      S.view.t1 = S.pan.v1 - dt;
      TW.clampView();
      TW.draw();
      e.preventDefault();
      return;
    }

    // 悬停：标记带里的瞬时事件优先，然后才是组头/泳道
    const m = TW.hitMark(p.x, p.y);
    const h = m || TW.hit(p.y);
    const t = TW.tOf(p.x);
    const i = TW.laneOf(t);
    TW.hover.update(h, p.x, p.y, t, i);

    // 光标提示：能拖的地方给 grab
    if (h && h.kind === 'head') S.cv.style.cursor = p.x < TW.TRI_W ? 'pointer' : 'grab';
    else if (h && p.x < TW.PAD_L && (h.kind === 'bar' || h.kind === 'metric')) S.cv.style.cursor = 'grab';
    else S.cv.style.cursor = 'default';
  }

  // ---- 松开：这时才提交顺序 ----

  function onUp() {
    const d = S.dragUI;
    if (d) {
      if (d.moved && !d.cancelled && d.target) {
        if (d.kind === 'group') TW.commitGroupOrder(d.name, d.target.before);
        else TW.commitRowOrder(d.name, d.rowKind, d.target.before);
      }
      S.dragUI = null;
      setDraggingUI(false);
      TW.resize();      // 顺序变了高度可能变
      return;
    }
    if (S.pan) {
      S.pan = null;
      S.cv.style.cursor = 'default';
      TW.clampView();
      TW.draw();
    }
  }

  // ---- 缩放：锚定指针位置 ----

  function onWheel(e) {
    e.preventDefault();
    TW.hover.clear();
    TW.takeManual();
    const p = pos(e);
    const t = TW.tOf(p.x);
    const span0 = Math.max(1e-6, S.view.t1 - S.view.t0);
    const tm = Math.max(TW.totalMs(), 1);
    const minSpan = Math.max(TW.stepMs() * 4, 1);
    const k = e.deltaY < 0 ? 1 / 1.25 : 1.25;
    const span = TW.clamp(span0 * k, minSpan, Math.max(tm, minSpan));
    const keep = (t - S.view.t0) / span0;      // 指针下的时刻保持在原位置
    S.view.t0 = t - keep * span;
    S.view.t1 = S.view.t0 + span;
    TW.clampView();
    TW.draw();
  }

  // ---- 双击：在实时跟随/播放跟随之间切 ----

  function onDblClick(e) {
    e.preventDefault();
    TW.setProgress(S.progress === 'live' ? 'playback' : 'live');
  }

  // ---- Esc：先取消拖拽，再关浮层 ----

  function onKey(e) {
    if (e.key !== 'Escape' && e.key !== 'Esc') return;
    if (S.dragUI) {
      abortDrag();          // 不提交顺序，指示线随拖拽状态一起消失
      e.preventDefault();
      return;
    }
    if (TW.hover.visible()) { TW.hover.clear(); e.preventDefault(); }
  }
})(window.TW);
