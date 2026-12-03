"use strict";
/* 装配：把各模块的实现挂成对外的 window.Timeline。
 *
 * 名字和签名必须和旧的单文件版本一致（app/main.py 用 runJavaScript 直接调
 * 这些方法），只新增 flushSettings / applySettings 两个设置相关的口子。
 */
(function (TW) {
  "use strict";

  window.Timeline = {
    // ---- 数据 ----
    mount: TW.mount,
    live: TW.live,
    push: TW.push,
    setTrace: TW.setTrace,
    setMetrics: TW.setMetrics,
    setMergeParallel: TW.setMergeParallel,
    setOrder: TW.setOrder,
    data: TW.data,
    // ---- 视图 ----
    draw: TW.draw,
    resize: TW.resize,
    setSpan: TW.setSpan,
    setFollow: TW.setFollow,
    isFollow: TW.isFollow,
    setProgress: TW.setProgress,
    setMedia: TW.setMedia,
    playhead: TW.playhead,
    // ---- 设置（新增）----
    // 宿主轮询它，拿到非 null 就写盘；静态页自己写 localStorage，恒为 null
    flushSettings: function () { return TW.persist.flush(); },
    applySettings: function (obj) { return TW.persist.apply(obj); },
  };
})(window.TW);
