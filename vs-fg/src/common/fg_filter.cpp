// The per-frame pipeline: one output frame in, one output frame out.
//
// Four things can happen to an output slot, and they share the same shape: the sources for the pair
// are resolved, then the slot is either generated or served from the source frame.
//
//   1. slot 0 is the source frame itself, re-propped for the multi-times timeline;
//   2. a cut, a duplicate pair, a missing partner or an engine refusal all serve the *previous*
//      frame, differing only in the _DLSSGFallback code and where the decision is traced;
//   3. otherwise the engine synthesises the frame from the pair.
//
// ANR needs the pair handed to it one step further along (see kFeedAhead), which is why the pair
// that decides the picture (a, b) is kept apart from the pair that is fed (feedA, feedB).

#include "common/fg_filter.h"
#include "common/fg_log.h"
#include "common/fg_pair.h"

#include "common/fg_props.h"
#include "common/fg_scene.h"
#include "common/fg_schedule.h"

#ifdef FG_RESIDENT_BUILD
#include FG_RESIDENT_STAGE_HEADER
#endif
#if defined(FG_PLUGIN_VDLSSG)
#include "engines/ngx/sr_session.h"
#endif
#include "common/vtrace.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

namespace {

using fg::Config;
using fg::FB_DUPLICATE;
using fg::FB_NONE;
using fg::FB_SCENE_CUT;
using fg::FB_SUPPRESSED;
using fg::FB_TAIL;
using fg::GenerateResult;
using fg::PlaneSink;
using fg::PairDecision;
using fg::PairFrames;
using fg::decidePair;
using fg::fetchPair;
using fg::makeHold;
using fg::releasePair;
using fg::resetHistoryOnHold;
using fg::makeSourceFrame;
using fg::kFeedAhead;
using fg::PlaneView;
using fg::SceneMeasure;
#if defined(FG_PLUGIN_VDLSSG)
using vdlssg::SrSession;
#endif

// Fills the plane views the engine reads and the sink it writes into.
void buildViews(const VSAPI* vsapi, const PairFrames& pair, VSFrame* out, PlaneView& prev,
                PlaneView& cur, PlaneSink& sink, PlaneView& prevMv, PlaneView& curMv) {
  // ANR is handed the pair one step further along than the pair this output frame sits in (see
  // kFeedAhead): a and b decide the picture and stay the base for frame properties and for every
  // hold, while feedA/feedB are the two frames the engine actually interpolates between.
  const VSFrame* feedA = kFeedAhead ? pair.b : pair.a;
  const VSFrame* feedB = kFeedAhead ? pair.c : pair.b;
  for (int plane = 0; plane < 3; ++plane) {
    prev.data[plane] = vsapi->getReadPtr(feedA, plane);
    prev.stride[plane] = vsapi->getStride(feedA, plane);
    cur.data[plane] = vsapi->getReadPtr(feedB, plane);
    cur.stride[plane] = vsapi->getStride(feedB, plane);
    sink.data[plane] = vsapi->getWritePtr(out, plane);
    sink.stride[plane] = vsapi->getStride(out, plane);
  }
  if (pair.mvA) {
    for (int plane = 0; plane < 2; ++plane) {
      prevMv.data[plane] = vsapi->getReadPtr(pair.mvA, plane);
      prevMv.stride[plane] = vsapi->getStride(pair.mvA, plane);
      curMv.data[plane] = vsapi->getReadPtr(pair.mvB, plane);
      curMv.stride[plane] = vsapi->getStride(pair.mvB, plane);
    }
  }
}

// Fills one plane view from a motion frame: plane 0 horizontal, plane 1 vertical. The upscale-only
// mode describes a single picture, so it has no pair to build views for.
void buildPlaneView(const VSAPI* vsapi, const VSFrame* field, PlaneView& view) {
  for (int plane = 0; plane < 2; ++plane) {
    view.data[plane] = vsapi->getReadPtr(field, plane);
    view.stride[plane] = vsapi->getStride(field, plane);
  }
}

#if defined(FG_PLUGIN_VVFG) || defined(FG_PLUGIN_VDLSSG)
// A cut from the corr/mae fallback must be an isolated peak: a fast pan or continuous motion also
// raises mae with low corr, but the neighbouring pairs change about as much. Only checked when the
// cadence request window already asked for the neighbour frames (cadenceThreshold > 0); otherwise
// the single-pair answer stands.
bool confirmFallbackCut(const VSAPI* vsapi, FilterData* data, int pairFirst, const VSFrame* a,
                        const fg::SceneMeasure& cur, VSFrameContext* frameCtx) {
  if (data->cadenceThreshold <= 0.0 || kFeedAhead || cur.mae <= 0.0) return true;
  const int last = data->numFrames - 1;
  const int w = vsapi->getFrameWidth(a, 0);
  const int h = vsapi->getFrameHeight(a, 0);
  const fg::ColorFormat cf = fg::applySourceColor(vsapi, a, data->format);
  auto neighborMae = [&](int first, double& mae) -> bool {
    if (first < 0 || first + 1 > last) return false;
    const VSFrame* f0 = vsapi->getFrameFilter(first, data->node, frameCtx);
    if (!f0) return false;
    const VSFrame* f1 = vsapi->getFrameFilter(first + 1, data->node, frameCtx);
    if (!f1) {
      vsapi->freeFrame(f0);
      return false;
    }
    const fg::SceneMeasure m =
        fg::measureSceneCached(vsapi, data->sceneCache, first, f0, f1, w, h, cf);
    vsapi->freeFrame(f1);
    vsapi->freeFrame(f0);
    mae = m.mae;
    return true;
  };
  double left = 0.0, right = 0.0;
  const bool haveLeft = neighborMae(pairFirst - 1, left);
  const bool haveRight = neighborMae(pairFirst + 1, right);
  if (haveLeft && left >= 0.5 * cur.mae) return false;
  if (haveRight && right >= 0.5 * cur.mae) return false;
  return true;
}
#endif

}  // namespace

// Upscales one finished frame through the SR session. sr_order 1 interpolates at the clip size and
// upscales every output frame afterwards, so this is the only path that sees a generated picture
// here. multi=1 (upscale only) reaches it with `src` being a source frame and slot 0, so that mode
// needs no other path to the runtime. `mv` is the field of the frame before this picture and
// `nextMv` the one after it (frame k points back at k-1); the caller owns the result, and on
// failure the filter error is already set.
#if !defined(FG_PLUGIN_VDLSSG)
// Only the vdlssg build carries the DLSS SR runtime; fg_create.cpp already refuses `sr` on the
// other engines, so this body is unreachable there and only exists to keep the shared filter core
// free of a link-time dependency on sr_session.cpp.
VSFrame* upscaleFrame(const VSAPI*, FilterData*, const VSFrame*, const VSFrame*, int,
                      VSFrameContext*, VSCore*, const PlaneView*, const PlaneView*, int, int) {
  return nullptr;  // never reached: sr is rejected before a frame is requested
}
#else
VSFrame* upscaleFrame(const VSAPI* vsapi, FilterData* data, const VSFrame* src,
                      const VSFrame* propSrc, int slot, VSFrameContext* frameCtx, VSCore* core,
                      const PlaneView* mv, const PlaneView* nextMv, int mvWidth, int mvHeight) {
  // The filter's own session is the frame generator's; the SR session is a second, separately sized
  // one, shared process-wide like it is. acquire() is reference counted and rebuilds only when the
  // size, layout or [SuperResolution] preset changes, so this costs a lock and a compare per frame.
  std::string error;
  auto config = data->srConfig;
  // The preset lives in the engine pack's ini and is read by the proxy while it loads, so an idle
  // session built for another letter cannot be nudged: it is destroyed here and acquire() below
  // rebuilds against the new value. That is what makes sr_preset apply on a filter rebuild.
  if (auto* live = SrSession::acquire(config, error)) {
    const bool same = live->srPreset() == config.srPreset;
    SrSession::release(live);
    if (!same) SrSession::reset();
  }
  error.clear();
  auto* session = data->srDlaa ? SrSession::acquireDlaa(config, data->srSharpness, error)
                               : SrSession::acquire(config, error);
  if (!session) {
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }
  // DLAA has no target: the output keeps the picture's size, so only an sr_order 1 pass (or a DLAA
  // node) allocates a frame of its own; sr_order 0 delivers clip-sized frames either way.
  const bool rescale = data->srWidth != 0;
  VSFrame* out = rescale ? vsapi->newVideoFrame(vsapi->getVideoFrameFormat(src), data->srWidth,
                                                data->srHeight, propSrc, core)
                         : nullptr;
  if (rescale && !out) {
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to allocate the upscaled frame");
    return nullptr;
  }
  PlaneView view{};
  PlaneSink sink{};
  for (int plane = 0; plane < 3; ++plane) {
    view.data[plane] = vsapi->getReadPtr(src, plane);
    view.stride[plane] = vsapi->getStride(src, plane);
    // DLAA writes in place: the SR result is copied straight back over the picture being delivered.
    sink.data[plane] = out ? vsapi->getWritePtr(out, plane) : const_cast<uint8_t*>(view.data[plane]);
    sink.stride[plane] = out ? vsapi->getStride(out, plane) : view.stride[plane];
  }
  // One stream id for both orders, so a seek resets them together and sr_order 1 does not blend the
  // previous shot into the first frame after the seek.
  const fg::ColorFormat format = fg::applySourceColor(vsapi, propSrc, data->format);
  GenerateResult result{};
  // `mv` is the field of the source frame the interpolated picture was made from, pointing back at
  // the frame before it: that is the temporal history DLSS SR asks for. Without a motion clip it is
  // null and the runtime keeps its zero-motion plane, exactly as before.
  (void)nextMv;
  bool ok = session->evaluate(view, mv, uint32_t(mvWidth), uint32_t(mvHeight), data->streamId, false,
                              format, result, error);
  if (ok) ok = session->readback(sink, data->streamId, format, result, error);
  SrSession::release(session);
  if (!ok) {
    // A DLAA pass writes into the caller's frame: with nothing to hand back, the picture is
    // dropped rather than delivered without the sharpening it asked for.
    if (out) vsapi->freeFrame(out);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }
  // DLAA leaves the picture where it already is (see the sink above); there is no frame of its own
  // to describe.
  if (!out) return const_cast<VSFrame*>(src);
  fg::Timeline timeline = data->timeline;
  timeline.slot = slot;
  fg::applyTimelineProps(vsapi, out, propSrc, timeline);
  fg::markFrame(out, vsapi, 1, FB_NONE, 0, slot);
  return out;
}
#endif

const VSFrame* VS_CC getFrame(int n, int activationReason, void* instanceData, void** frameData,
                              VSFrameContext* frameCtx, VSCore* core, const VSAPI* vsapi) {
  auto* data = static_cast<FilterData*>(instanceData);
  const int mult = data->multi;
  // mult == 1 is the upscale-only mode: one output frame per source frame, nothing interpolated.
  // n is then the source frame's own number, and every frame takes the same path.
  const bool upscaleOnly = mult == 1;
  const int srcA = n / mult;
  const int slot = n % mult;

  if (activationReason == arInitial) {
    vsapi->requestFrameFilter(srcA, data->node, frameCtx);
    if (upscaleOnly && data->mvNode) {
      // The picture being upscaled is the source frame itself, so its own field is the history
      // DLSS SR asks for. One frame, one field: no pair and no look-ahead.
      vsapi->requestFrameFilter(srcA, data->mvNode, frameCtx);
    }
    // DLAA sharpens every delivered frame, interpolated or not: the sr_order 1 branch below walks
    // one pair for its fields, and the upscale-only branch is always slot 0. A DLAA pass that was
    // refused at creation (YUV source, or next to a frame generator) asks for no field.
    if (data->srDlaa && !upscaleOnly) {
      const int mvOff = kFeedAhead ? 1 : 0;
      vsapi->requestFrameFilter(srcA + mvOff, data->mvNode ? data->mvNode : data->node, frameCtx);
      if (srcA + 1 + mvOff < data->numFrames) {
        vsapi->requestFrameFilter(srcA + 1 + mvOff,
                                  data->mvNode ? data->mvNode : data->node, frameCtx);
      }
    }
    if (slot != 0 && srcA + 1 < data->numFrames) {
      vsapi->requestFrameFilter(srcA + 1, data->node, frameCtx);
    }
#if defined(FG_SESSION_LOOKAHEAD)
    // 流水线化提示：本对最后一帧 in-between 需要下一对的 cur（srcA+2）及其光流，提前请求。
    if (slot != 0 && slot == mult - 1 && srcA + 2 < data->numFrames) {
      vsapi->requestFrameFilter(srcA + 2, data->node, frameCtx);
      if (data->mvNode) vsapi->requestFrameFilter(srcA + 2, data->mvNode, frameCtx);
    }
#endif
    // ANR hands the engine one pair further along than the pair this output frame sits in, because
    // the provider answers with the interpolation of whatever pair its history already held. That
    // needs one more source frame past the pair.
    if (kFeedAhead && slot != 0 && srcA + 2 < data->numFrames) {
      vsapi->requestFrameFilter(srcA + 2, data->node, frameCtx);
    }
    // The motion clip matches the source frame for frame: pass 1 needs the field of the previous
    // frame handed to the engine, pass 2 the field of the current one (mvec_curr2prev).
    if (data->mvNode && !upscaleOnly && slot != 0) {
      const int mvOff = kFeedAhead ? 1 : 0;
      vsapi->requestFrameFilter(srcA + mvOff, data->mvNode, frameCtx);
      if (srcA + 1 + mvOff < data->numFrames) {
        vsapi->requestFrameFilter(srcA + 1 + mvOff, data->mvNode, frameCtx);
      }
    }
#if defined(FG_PLUGIN_VVFG) || defined(FG_PLUGIN_VDLSSG)
    // 非驻留节奏检测：组首与组后的下一张可能在 srcA 前后两帧内。
    if (data->cadenceThreshold > 0.0 && !upscaleOnly) {
      // 一次给帧上下文（a / 组首），一次给测量与配对，一次给回退切镜的邻域确认。
      fg::requestCadenceWindow(vsapi, data, frameCtx, srcA, 3, data->mvNode != nullptr);
    }
#endif
    return nullptr;
  }
  if (activationReason != arAllFramesReady) return nullptr;

  // 帧缓存调试点：设 VFG_FRAME_TRACE=1 时每 50 帧向 stderr 打印 VS 的帧缓存占用（usedFramebufferSize）。
  // 这是观测 core.used_cache_size 的 C 侧等价物，用来验证 vvfg 不再让源帧引用泄漏。
  if (std::getenv("VFG_FRAME_TRACE")) {
    static std::atomic<long long> traceCalls{0};
    const long long c = ++traceCalls;
    if (c == 1 || c % 50 == 0) {
      VSCoreInfo2 info{};
      vsapi->getCoreInfo2(core, &info);
      std::fprintf(stderr, "[vfg-trace] call=%lld used_cache=%.1fMB\n", c,
                   info.usedFramebufferSize / (1024.0 * 1024.0));
      std::fflush(stderr);
    }
  }

  // One span for the whole pair: it is the box the scene/generate spans sit inside, and on the
  // reader's timeline it is the width of the work this call did, however it exits. With multi=1
  // there is no group, so n is reported as both the output and the source frame.
  char pairArgs[96];
  std::snprintf(pairArgs, sizeof(pairArgs), "{\"n\":%d,\"slot\":%d,\"mult\":%d}", n, slot, mult);
  const vtrace::Span pairSpan("vfg", "pair", pairArgs);

  const auto tFetch0 = std::chrono::steady_clock::now();
  const VSFrame* a = vsapi->getFrameFilter(srcA, data->node, frameCtx);
  if (!a) {
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the source frame");
    return nullptr;
  }

  // Upscale only: the source frame goes through the SR session and straight out. No pair, no scene
  // or duplicate test, and no engine call -- there is nothing to interpolate against. This has to
  // come before the slot test below: with mult == 1 every frame is slot 0, and that branch hands
  // the picture on untouched, which is exactly what this mode must not do.
  if (upscaleOnly) {
    if (data->srUnavailable) {
      // The SR pass cannot run on this clip at all: pass the picture through untouched instead of
      // failing every frame. `a` is the frame already fetched above.
      return const_cast<VSFrame*>(a);
    }
    const VSFrame* field = nullptr;
    PlaneView mv{};
    if (data->mvNode) {
      field = vsapi->getFrameFilter(srcA, data->mvNode, frameCtx);
      if (!field) {
        vsapi->freeFrame(a);
        fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the motion frame");
        return nullptr;
      }
      buildPlaneView(vsapi, field, mv);
    }
    VSFrame* out = upscaleFrame(vsapi, data, a, a, 0, frameCtx, core, field ? &mv : nullptr, nullptr,
                                data->mvWidth, data->mvHeight);
    if (field) vsapi->freeFrame(field);
    vsapi->freeFrame(a);
    return out;  // nullptr already carries the filter error
  }

#if defined(FG_PLUGIN_VVFG) || defined(FG_PLUGIN_VDLSSG)
  // 一拍二 / 一拍三（非驻留）：与 GPU 路径同一个公式——组 [g, g+run-1] 只留 g，用
  // g→g+run 拉长插值，每个位置重复 run 次。run=1 时与原逐对路径完全一致，落到下面。
  if (data->cadenceThreshold > 0.0 && !kFeedAhead) {
    const int last = data->numFrames - 1;
    const fg::ColorFormat cf = fg::applySourceColor(vsapi, a, data->format);
    const int mw = vsapi->getFrameWidth(a, 0);
    const int mh = vsapi->getFrameHeight(a, 0);
    // 本次调用的取帧集合：每个下标只取一次，作用域结束时统一释放。
    struct FrameBag {
      const VSAPI* v;
      std::map<int, const VSFrame*> m;
      ~FrameBag() {
        for (auto& kv : m) v->freeFrame(kv.second);
      }
      const VSFrame* get(int i, VSNode* node, VSFrameContext* ctx) {
        auto it = m.find(i);
        if (it != m.end()) return it->second;
        const VSFrame* f = v->getFrameFilter(i, node, ctx);
        if (f) m[i] = f;
        return f;
      }
    } bag{vsapi};
    auto repeatAt = [&](int i) -> int {
      if (i <= 0) return 0;
      const VSFrame* f0 = bag.get(i - 1, data->node, frameCtx);
      const VSFrame* f1 = bag.get(i, data->node, frameCtx);
      if (!f0 || !f1) return -1;
      // 测量按「首帧号 i-1」走共享缓存：窗口内相邻对和 cutEnd 的重测都命中同一条。
      const fg::SceneMeasure m =
          fg::measureSceneCached(vsapi, data->sceneCache, i - 1, f0, f1, mw, mh, cf);
      return m.blockMax < data->cadenceThreshold ? 1 : 0;
    };

    int g = srcA;
    while (g > 0 && srcA - g < 2) {
      if (repeatAt(g) != 1) break;
      --g;
    }
    int run = 1;
    while (run < 3 && g + run <= last) {
      if (repeatAt(g + run) != 1) break;
      ++run;
    }
    if (run > 1 && g + run <= last) {
      const long long j = (long long)n - (long long)g * mult;
      const int pos = int(j / run);
      if (pos == 0) {
        const VSFrame* gf = (g == srcA) ? a : bag.get(g, data->node, frameCtx);
        if (!gf) {
          vsapi->freeFrame(a);
          fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the group head");
          return nullptr;
        }
        VSFrame* out = makeSourceFrame(vsapi, core, data, gf, frameCtx);
        vsapi->freeFrame(a);
        return out;
      }

      // 组尾是切镜：不复用跨组插值。
      bool cutEnd = false;
      {
        const VSFrame* e0 = bag.get(g + run - 1, data->node, frameCtx);
        const VSFrame* e1 = bag.get(g + run, data->node, frameCtx);
        if (!e0 || !e1) {
          vsapi->freeFrame(a);
          fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the group end frames");
          return nullptr;
        }
        const fg::SceneMeasure cm =
            fg::measureSceneCached(vsapi, data->sceneCache, g + run - 1, e0, e1, mw, mh, cf);
        cutEnd = fg::sceneCutFromMeasure(cm, data->sceneThreshold);
        if (cutEnd && cm.hog < data->sceneThreshold) {
          cutEnd = confirmFallbackCut(vsapi, data, g + run - 1, e0, cm, frameCtx);
        }
      }
      if (cutEnd) {
        resetHistoryOnHold(data);
        VSFrame* held = makeHold(vsapi, core, data, a, slot, frameCtx, "held");
        vsapi->freeFrame(a);
        if (!held) return nullptr;
        fg::markFrame(held, vsapi, 1, FB_SCENE_CUT, 1, slot);
        return held;
      }

      PairFrames pair;
      if (!fg::fetchPairAt(vsapi, data, g, g + run, frameCtx, pair)) {
        vsapi->freeFrame(a);
        return nullptr;
      }
      const fg::ColorFormat pf = fg::applySourceColor(vsapi, pair.a, data->format);
      if (pf.dolbyVision) {
        resetHistoryOnHold(data);
        VSFrame* held = makeHold(vsapi, core, data, pair.a, slot, frameCtx, "dolby-vision");
        releasePair(vsapi, pair);
        vsapi->freeFrame(a);
        if (!held) return nullptr;
        fg::markFrame(held, vsapi, 1, FB_SUPPRESSED, 0, slot);
        return held;
      }

      const int ow =
          data->srWidth && data->srOrder == 0 ? data->srWidth : vsapi->getFrameWidth(pair.a, 0);
      const int oh =
          data->srWidth && data->srOrder == 0 ? data->srHeight : vsapi->getFrameHeight(pair.a, 0);
      VSFrame* out = vsapi->newVideoFrame(vsapi->getVideoFrameFormat(pair.a), ow, oh, pair.a, core);
      if (!out) {
        releasePair(vsapi, pair);
        vsapi->freeFrame(a);
        fgFrameError(vsapi, frameCtx, FG_NS ": failed to allocate the output frame");
        return nullptr;
      }
      PlaneView prev{};
      PlaneView cur{};
      PlaneSink sink{};
      PlaneView prevMv{};
      PlaneView curMv{};
      buildViews(vsapi, pair, out, prev, cur, sink, prevMv, curMv);
      GenerateResult result{};
      std::string error;
      if (!data->session->generate(prev, cur, pair.mvA ? &prevMv : nullptr,
                                   pair.mvA ? &curMv : nullptr, data->streamId, g,
                                   uint32_t(mult - 1), uint32_t(pos), pf, sink, result, error)) {
        vsapi->freeFrame(out);
        releasePair(vsapi, pair);
        vsapi->freeFrame(a);
        fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
        return nullptr;
      }
      if (result.suppressed) {
        resetHistoryOnHold(data);
        VSFrame* held = makeHold(vsapi, core, data, pair.a, slot, frameCtx, "held");
        vsapi->freeFrame(out);
        releasePair(vsapi, pair);
        vsapi->freeFrame(a);
        if (!held) return nullptr;
        fg::markFrame(held, vsapi, 1, FB_SUPPRESSED, 0, slot);
        return held;
      }
      fg::Timeline tl = data->timeline;
      tl.slot = slot;
      fg::applyTimelineProps(vsapi, out, pair.a, tl);
      fg::markFrame(out, vsapi, 1, FB_NONE, 0, slot);
      releasePair(vsapi, pair);
      vsapi->freeFrame(a);
      return out;
    }
  }
#endif

  // Slot 0 is the source frame itself, handed on as a frame that shares its planes: no pixel is
  // copied, but the output frame gets its own properties, because the timeline doubled and the
  // source's own duration no longer describes it. Editing the source frame's properties in place
  // would instead rewrite what every other consumer of that clip sees.
  if (slot == 0) {
    VSFrame* out = makeSourceFrame(vsapi, core, data, a, frameCtx);
    if (!out) {
      vsapi->freeFrame(a);
      return nullptr;
    }
    if (std::getenv("VFG_TIMING")) {
      const double total =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tFetch0).count();
      FGLOG_I(FG_NS, "frame: slot=0 fetch_ms=%.2f alloc_ms=0.00 gen_ms=0.00 tail_ms=0.00 total_ms=%.2f",
              total, total);
    }
    vsapi->freeFrame(a);
    return out;
  }
  // needs two frames of runway past the pair it interpolates, so its last *feedable* pair ends one
  // frame earlier.
  if (srcA + 1 >= data->numFrames || (kFeedAhead && srcA + 2 >= data->numFrames)) {
    resetHistoryOnHold(data);
    VSFrame* held = makeHold(vsapi, core, data, a, slot, frameCtx, "held");
    if (!held) {
      vsapi->freeFrame(a);
      return nullptr;
    }
    fg::finishOutputFrame(vsapi, data, held, a, slot, 1, FB_TAIL, 0);
    vsapi->freeFrame(a);
    return held;
  }

  // fetchPair 会再取 pair.a（同一个 srcA 的第二次 getFrameFilter，引用 +1），
  // 所以开头这份 a 到这里不再需要：先释放它，后面的分支（sceneCut/duplicate/suppressed/
  // sr/dlaa/正常返回）只使用 pair.a。此前漏了这一行，每个 pair 多持有一份源帧引用，
  // 源帧永远无法回收（4K YUV420 约 9.4MB/pair）——即 usedFramebufferSize 线性上涨的来源。
  vsapi->freeFrame(a);

  PairFrames pair;
  if (!fetchPair(vsapi, data, srcA, frameCtx, pair)) return nullptr;

  // Dolby Vision needs the RPU/enhancement layer to be reconstructed and tone mapped by the
  // renderer. This filter only has the base YUV planes, so interpolating would produce frames that
  // look wrong (and, for P5, treats IPTPQc2 samples as ordinary YCbCr). Keep the real source frame
  // and let the normal playback path handle DV metadata.
  const fg::ColorFormat format = fg::applySourceColor(vsapi, pair.a, data->format);
  if (format.dolbyVision) {
    resetHistoryOnHold(data);
    VSFrame* held = makeHold(vsapi, core, data, pair.a, slot, frameCtx, "dolby-vision");
    if (!held) {
      releasePair(vsapi, pair);
      return nullptr;
    }
    fg::finishOutputFrame(vsapi, data, held, pair.a, slot, 1, FB_SUPPRESSED, 0);
    releasePair(vsapi, pair);
    return held;
  }

  // The frame the engine generates is the size its session runs at. With sr_order 0 that is the
  // target (the session was built at it), and the source frames handed in are upscaled inside the
  // pass; with sr_order 1 it is the clip size and the picture is upscaled afterwards.
  const int outWidth = data->srWidth && data->srOrder == 0 ? data->srWidth
                                                           : vsapi->getFrameWidth(pair.a, 0);
  const int outHeight = data->srWidth && data->srOrder == 0 ? data->srHeight
                                                            : vsapi->getFrameHeight(pair.a, 0);
  // The scene measurement reads the source frames, so it must walk them at their own size: the
  // output size above can be larger than the pair, which would read past the end of the plane.
  PairDecision decision = decidePair(vsapi, data, pair.a, pair.b,
                                     vsapi->getFrameWidth(pair.a, 0),
                                     vsapi->getFrameHeight(pair.a, 0), core, srcA);
#if defined(FG_PLUGIN_VVFG) || defined(FG_PLUGIN_VDLSSG)
  if (decision.sceneCut && decision.cutByFallback) {
    decision.sceneCut = confirmFallbackCut(vsapi, data, srcA, pair.a, decision.measure, frameCtx);
  }
#endif

  if (decision.sceneCut) {
    // Between two unrelated shots the honest answer is the frame before the cut. The decision comes
    // before the output allocation so a cut costs no extra allocation.
    fg::traceCut("vfg", n, srcA, slot, decision);
    resetHistoryOnHold(data);
    VSFrame* held = makeHold(vsapi, core, data, pair.a, slot, frameCtx, "held");
    if (!held) {
      releasePair(vsapi, pair);
      return nullptr;
    }
    fg::finishOutputFrame(vsapi, data, held, pair.a, slot, 1, FB_SCENE_CUT, 1);
    releasePair(vsapi, pair);
    return held;
  }

  // kFeedAhead 的引擎（ANR）不能在这里 hold：它每压进一帧才给出“此前两帧之间”的插值，跳过一个组
  // 会让引擎历史与请求的 pair 永久错位——一拍二的动画里两者交替出现，于是每一对都触发 reset，
  // 永远走不到 primed，整段等于不插帧（work/anr_ontwos.py 实测 0 帧插值）。把重复帧照常喂进去，
  // 引擎自己插出来的就是同一张画面，代价只是一次无意义的 evaluate。
  if (decision.duplicate && !kFeedAhead) {
    // Two frames a code value or two apart everywhere: an interpolated frame would be the same
    // picture, so skip the runtime and copy. Cheap way to serve 24fps holds in 60/120fps output.
    fg::traceDuplicate("vfg", n, srcA, slot, decision);
    resetHistoryOnHold(data);
    VSFrame* held = makeHold(vsapi, core, data, pair.a, slot, frameCtx, "duplicate");
    if (!held) {
      releasePair(vsapi, pair);
      return nullptr;
    }
    fg::finishOutputFrame(vsapi, data, held, pair.a, slot, 1, FB_DUPLICATE, 0);
    releasePair(vsapi, pair);
    return held;
  }

  // The pair is real and not a duplicate: hand it to the engine.
  const auto tAlloc0 = std::chrono::steady_clock::now();
  VSFrame* out =
      vsapi->newVideoFrame(vsapi->getVideoFrameFormat(pair.a), outWidth, outHeight, pair.a, core);
  if (!out) {
    releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to allocate the output frame");
    return nullptr;
  }

  PlaneView prev{};
  PlaneView cur{};
  PlaneSink sink{};
  PlaneView prevMv{};
  PlaneView curMv{};
  buildViews(vsapi, pair, out, prev, cur, sink, prevMv, curMv);

  // The colour encoding is a frame property: take it from the source frame so a YUV clip converts
  // with the same matrix, range and chroma siting its producer declared. (format was resolved above,
  // before the Dolby Vision bypass.)

  GenerateResult result{};
  std::string error;
  const auto tGen0 = std::chrono::steady_clock::now();
#if defined(FG_SESSION_LOOKAHEAD)
  // 流水线化提示：把下一对的 cur（srcA+2）与其光流交给会话，供 mfg Vulkan 通道在本次 generate()
  // 内投机提交下一对；会话只在本对最后一帧 in-between 时使用，generate() 返回后立即释放。
  const VSFrame* hintCur = nullptr;
  const VSFrame* hintMv = nullptr;
  if (uint32_t(slot) == uint32_t(mult - 1) && srcA + 2 < data->numFrames) {
    hintCur = vsapi->getFrameFilter(srcA + 2, data->node, frameCtx);
    if (hintCur && data->mvNode) hintMv = vsapi->getFrameFilter(srcA + 2, data->mvNode, frameCtx);
    PlaneView hintCurView{};
    PlaneView hintMvView{};
    if (hintCur) {
      // 彩色帧三个平面都要填（buildPlaneView 只填光流场的两个平面）。
      for (int plane = 0; plane < 3; ++plane) {
        hintCurView.data[plane] = vsapi->getReadPtr(hintCur, plane);
        hintCurView.stride[plane] = vsapi->getStride(hintCur, plane);
      }
    }
    if (hintMv) buildPlaneView(vsapi, hintMv, hintMvView);
    if (hintCur) {
      data->session->setNextPairHint(data->streamId, srcA + 1, &hintCurView,
                                     hintMv ? &hintMvView : nullptr);
    }
  }
#endif
  // The trace span covers generate() alone; the split inside it comes from GenerateResult below,
  // which the engine fills from its own probes.
  const unsigned long long qpGen0 = vtrace::enabled() ? vtrace::nowQpc() : 0;
  const bool genOk = data->session->generate(prev, cur, pair.mvA ? &prevMv : nullptr,
                                             pair.mvA ? &curMv : nullptr, data->streamId, srcA,
                                             uint32_t(mult - 1), uint32_t(slot), format, sink,
                                             result, error);
#if defined(FG_SESSION_LOOKAHEAD)
  data->session->setNextPairHint(0, -1, nullptr, nullptr);
  if (hintMv) vsapi->freeFrame(hintMv);
  if (hintCur) vsapi->freeFrame(hintCur);
#endif
  if (!genOk) {
    vsapi->freeFrame(out);
    releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }
  const auto tGen1 = std::chrono::steady_clock::now();
  if (qpGen0) {
    // One instant carrying the host/GPU split: the span above says when, these say where.
    char args[320];
    std::snprintf(args, sizeof(args),
                  "{\"slot\":%d,\"src\":%d,\"eval_ms\":%.3f,\"upload_ms\":%.3f,"
                  "\"readback_ms\":%.3f,\"gpu_ms\":%.3f,\"copy_ms\":%.3f,\"wall_ms\":%.3f,"
                  "\"suppressed\":%d,\"scene_cut\":%d}",
                  slot, srcA, result.evaluateMs, result.uploadMs, result.readbackMs, result.gpuMs,
                  result.copyMs, result.wallMs, result.suppressed ? 1 : 0,
                  result.sceneCut ? 1 : 0);
    vtrace::emit("vfg", "generate", qpGen0, vtrace::nowQpc(), args);
  }

  if (result.suppressed) {
    // The runtime decided interpolation would look worse here; keep the previous frame.
    VSFrame* held = makeHold(vsapi, core, data, pair.a, slot, frameCtx, "held");
    vsapi->freeFrame(out);
    if (!held) {
      releasePair(vsapi, pair);
      return nullptr;
    }
    fg::finishOutputFrame(vsapi, data, held, pair.a, slot, 1, FB_SUPPRESSED, 0);
    releasePair(vsapi, pair);
    return held;
  }

  // SR side pass: an explicit `sr` with no target is DLAA, and `sr_order 1` upscales every output
  // frame after interpolation. Both run the SR session on the frame being delivered; only the first
  // changes the size (and marks itself), the second copies across to a target-sized frame. sr_order 0
  // needs nothing here: its engine already ran at the target. srUnavailable means the SR pass was
  // refused at creation (YUV source), so the frame is delivered as it is.
  if (data->srUnavailable) {
    fg::finishOutputFrame(vsapi, data, out, pair.a, slot, 1, FB_NONE, 0);
    releasePair(vsapi, pair);
    return out;
  }
  if (data->srDlaa || (data->srWidth && data->srOrder == 1)) {
    // The field has to describe the picture being upscaled. Without kFeedAhead the picture is the
    // pair's own interpolation, between a and b, so a's field is its backward history. With kFeedAhead
    // it is the interpolation between b and c, and only b's field says where that picture came from.
    const PlaneView* mvForPicture = pair.mvA ? (kFeedAhead ? &curMv : &prevMv) : nullptr;
    VSFrame* upscaled = upscaleFrame(vsapi, data, out, pair.a, slot, frameCtx, core, mvForPicture,
                                     nullptr, data->mvWidth, data->mvHeight);
    vsapi->freeFrame(out);
    releasePair(vsapi, pair);
    return upscaled;  // nullptr already carries the filter error
  }

  fg::finishOutputFrame(vsapi, data, out, pair.a, slot, 1, FB_NONE, 0);
  if (std::getenv("VFG_TIMING")) {
    const auto tEnd = std::chrono::steady_clock::now();
    const auto ms = [](auto t1, auto t2) {
      return std::chrono::duration<double, std::milli>(t2 - t1).count();
    };
    FGLOG_I(FG_NS,
            "frame: slot=%d fetch_ms=%.2f alloc_ms=%.2f gen_ms=%.2f tail_ms=%.2f total_ms=%.2f",
            slot, ms(tFetch0, tAlloc0), ms(tAlloc0, tGen0), ms(tGen0, tGen1), ms(tGen1, tEnd),
            ms(tFetch0, tEnd));
  }
  if (data->log) {
    FGLOG_I(FG_NS,
            "frame: n=%d src=%d/%d slot=%d/%d eval_ms=%.2f up_ms=%.2f rb_ms=%.2f gpu_ms=%.2f "
            "cp_ms=%.2f wall_ms=%.2f",
            n, srcA, srcA + 1, slot, mult - 1, result.evaluateMs, result.uploadMs,
            result.readbackMs, result.gpuMs, result.copyMs, result.wallMs);
  }
  releasePair(vsapi, pair);
  return out;
}

void VS_CC freeFilter(void* instanceData, VSCore* core, const VSAPI* vsapi) {
  auto* data = static_cast<FilterData*>(instanceData);
  (void)core;  // the CPU builds need no core here; the GPU stage uses it below
  // The GPU stage runs in a context of the engine's own (CUDA for both bridges), so it goes first:
  // releasing the session under it would leave the context gone.
#ifdef FG_RESIDENT_BUILD
  if (data->gpuStage) {
    FG_RESIDENT_NS::destroyStage(static_cast<FG_RESIDENT_NS::Stage*>(data->gpuStage), core);
    data->gpuStage = nullptr;
  }
#endif
  // Null in the multi=1 (upscale only) mode, which never acquires a frame generator.
  const bool traceFree = std::getenv("VDLSSG_TRACE_FREE") != nullptr;
  if (traceFree) FGLOG_I(FG_NS, "free: session=release");
  if (data->session) Session::release(data->session);
  if (traceFree) FGLOG_I(FG_NS, "free: nodes=release");
  if (data->mvNode) vsapi->freeNode(data->mvNode);
  if (data->node) vsapi->freeNode(data->node);
  if (traceFree) FGLOG_I(FG_NS, "free: data=delete");
  delete data;
  if (traceFree) FGLOG_I(FG_NS, "free: done");
}
