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

#include "fg_filter.h"

#include "fg_props.h"
#include "fg_scene.h"

#ifdef FG_GPU_RESIDENT
#include "vfg_gpu_stage.h"
#endif
#if defined(FG_PLUGIN_VDLSSG)
#include "sr_session.h"
#endif
#include "vtrace.h"

#include <algorithm>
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
using fg::PlaneView;
using fg::SceneMeasure;
#if defined(FG_PLUGIN_VDLSSG)
using vdlssg::SrSession;
#endif

// ANR's provider answers with the interpolation of the pair its history already held when the
// evaluate arrived, so every output frame would show the previous pair. Feeding the engine one
// pair further along cancels that exactly: output frame n sits between srcA and srcA+1, and the
// engine is handed srcA+1 and srcA+2. Measured with a binary step clip (5 frames, one 0->1 edge):
// without this the mid slot of pair (3,4) came back as 0.0 instead of 0.5.
#ifdef FG_PLUGIN_VANR
constexpr bool kFeedAhead = true;
#else
constexpr bool kFeedAhead = false;
#endif

// A held pair (tail / cut / duplicate) never reaches session->generate(), so a session that keeps
// a rolling history of fed pairs would still interpolate the next real pair against a stale one.
// Only ANR declares FG_SESSION_RESET_ON_HOLD; for the other engines this is a no-op that compiles
// away, since Session is a compile-time alias with no virtual base (profiles.h, fg_filter.h).
inline void resetHistoryOnHold(FilterData* data) {
#ifdef FG_SESSION_RESET_ON_HOLD
  if (data->session) data->session->resetHistory();
#else
  (void)data;
#endif
}

// The input frames one output frame needs, in the order they were requested.
struct PairFrames {
  const VSFrame* a = nullptr;      // the frame the output group belongs to; also the hold source
  const VSFrame* b = nullptr;      // its partner; may be null at the tail of the clip
  const VSFrame* c = nullptr;      // the second frame past a, only when kFeedAhead
  const VSFrame* mvA = nullptr;    // motion field for the first fed frame
  const VSFrame* mvB = nullptr;    // motion field for the second fed frame
};

// Releases every frame a pair holds and clears it, so the release is safe to call twice and every
// exit path below can be a plain `return` after one call.
void releasePair(const VSAPI* vsapi, PairFrames& pair) {
  const VSFrame* held[5] = {pair.a, pair.b, pair.c, pair.mvA, pair.mvB};
  for (const VSFrame* frame : held) {
    if (frame) vsapi->freeFrame(frame);
  }
  pair = PairFrames{};
}


// The source frame repeated as slot 0 of its group: same picture, at the node size, with properties
// of its own because the timeline changed.
VSFrame* makeSourceFrame(const VSAPI* vsapi, VSCore* core, const FilterData* data,
                         const VSFrame* a, VSFrameContext* frameCtx) {
  VSFrame* out = nullptr;
  if (data->srWidth == 0) {
    // Untouched path: one frame holding the source own planes, so no pixel is copied.
    const VSFrame* planes[3] = {a, a, a};
    const int indices[3] = {0, 1, 2};
    out = vsapi->newVideoFrame2(vsapi->getVideoFrameFormat(a), vsapi->getFrameWidth(a, 0),
                                vsapi->getFrameHeight(a, 0), planes, indices, a, core);
  } else {
    // With super resolution the node is at the target size in either order, so the repeat is scaled
    // here. sr_order 0 could upscale it inside the engine pass instead, but that costs a full SR
    // evaluation to recreate a picture the source already holds.
    out = fg::copyScaled(vsapi, a, data->srWidth, data->srHeight, core);
  }
  if (!out) {
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to allocate the source frame");
    return nullptr;
  }
  fg::Timeline timeline = data->timeline;
  timeline.slot = 0;
  fg::applyTimelineProps(vsapi, out, a, timeline);
  fg::markFrame(out, vsapi, 0, FB_NONE, 0, 0);
  return out;
}

// The output frame that shows the source frame instead of a generated one. Callers own the result;
// on failure the filter error is already set and nullptr is returned. The source is upscaled on the
// CPU when the node is at the target size: the picture is a repeat of a frame the runtime already
// evaluated, so a second engine pass would only recreate it.
VSFrame* makeHold(const VSAPI* vsapi, VSCore* frameCtxCore, const FilterData* data,
                  const VSFrame* src, int slot, VSFrameContext* frameCtx, const char* what) {
  const bool scale = data->srWidth != 0;
  // With super resolution the repeat has to line up with the size the node reports, so it is scaled on
  // the CPU instead of upscaled again by the runtime.
  VSFrame* held = scale ? fg::copyScaled(vsapi, src, data->srWidth, data->srHeight, frameCtxCore)
                        : fg::copyFrameWithProps(vsapi, src, src, frameCtxCore);
  if (held) {
    fg::Timeline timeline = data->timeline;
    timeline.slot = slot;
    fg::applyTimelineProps(vsapi, held, src, timeline);
    return held;
  }
  fgFrameError(vsapi, frameCtx,
               (FG_NS ": failed to allocate the " + std::string(what) + " frame").c_str());
  return nullptr;
}

// Fetches the frames one generated slot needs: the pair, the look-ahead frame when the engine asks
// for one, and the motion fields. On failure the pair is already released and the error is set.
bool fetchPair(const VSAPI* vsapi, const FilterData* data, int srcA, VSFrameContext* frameCtx,
               PairFrames& pair) {
  pair.a = vsapi->getFrameFilter(srcA, data->node, frameCtx);
  if (!pair.a) {
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the source frame");
    return false;
  }
  pair.b = vsapi->getFrameFilter(srcA + 1, data->node, frameCtx);
  if (!pair.b) {
    releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the next source frame");
    return false;
  }
  if (kFeedAhead && srcA + 2 < data->numFrames) {
    pair.c = vsapi->getFrameFilter(srcA + 2, data->node, frameCtx);
    if (!pair.c) {
      releasePair(vsapi, pair);
      fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the second next source frame");
      return false;
    }
  }
  if (data->mvNode) {
    // The motion field belongs to the frame it describes, so it follows the fed pair, not a/b.
    const int mvOff = kFeedAhead ? 1 : 0;
    pair.mvA = vsapi->getFrameFilter(srcA + mvOff, data->mvNode, frameCtx);
    pair.mvB = vsapi->getFrameFilter(srcA + 1 + mvOff, data->mvNode, frameCtx);
    if (!pair.mvA || !pair.mvB) {
      releasePair(vsapi, pair);
      fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the motion frame");
      return false;
    }
  }
  return true;
}

// The decision for one pair: whether it is a cut, whether it is a duplicate, and the measurement
// both answers came from (for the traces below).
struct PairDecision {
  bool sceneCut = false;
  bool duplicate = false;
  bool external = false;   // the caller's own flags decided the cut
  bool duplicateAll = false;
  int64_t cutNext = 0;     // -1 when the frame carried no _SceneChangeNext
  int64_t cutPrev = 0;     // -1 when the frame carried no _SceneChangePrev
  SceneMeasure measure;
};

PairDecision decidePair(const VSAPI* vsapi, FilterData* data, const VSFrame* a, const VSFrame* b,
                        int width, int height, VSCore* core) {
  PairDecision decision;
  decision.cutNext = -1;
  decision.cutPrev = -1;

  // An outside detector owns the decision: K7sfunc's SCENE_DETECT, std.SCDetect and friends write
  // _SceneChangeNext on the last frame of a shot and _SceneChangePrev on the frame that opens the
  // next one, so either flag on this pair means the cut falls between a and b. From the first
  // flagged pair on, a pair without flags means "no cut here" - the caller picked the detector and
  // its threshold, and a second opinion would silently override both.
  int64_t cutNext = 0;
  int64_t cutPrev = 0;
  const bool haveCutNext = fg::framePropInt(vsapi, a, "_SceneChangeNext", cutNext);
  const bool haveCutPrev = fg::framePropInt(vsapi, b, "_SceneChangePrev", cutPrev);
  if (haveCutNext) decision.cutNext = cutNext;
  if (haveCutPrev) decision.cutPrev = cutPrev;
  if (haveCutNext || haveCutPrev) data->sceneMode.store(1);
  decision.external = data->sceneMode.load() == 1;

  const bool runBuiltin = !decision.external && data->sceneThreshold > 0.0;
  const bool checkDuplicate = data->duplicateThreshold > 0.0;
  // 1.0 is the top of the block-max scale, so it asks for "every pair is a duplicate". Answering
  // that without measuring keeps the promise even where blockMax itself can exceed 1.0 (superwhite
  // codes in limited range scale past the nominal top), which a strict `<` would not catch.
  decision.duplicateAll = checkDuplicate && data->duplicateThreshold >= 1.0;
  const bool measure = runBuiltin || (checkDuplicate && !decision.duplicateAll);
  // One measurement serves both questions: the orientation distance for a cut, the block-max
  // difference for a duplicate pair.
  if (measure) {
    // The built-in detector is the one host-side cost that runs on every visible pair, so it gets
    // its own span: a cut decision that costs 2 ms is worth seeing next to the engine's own time.
    const vtrace::Span span("vfg", "scene");
    decision.measure = fg::measureScene(vsapi, a, b, width, height, data->format);
  }

  if (decision.external) {
    decision.sceneCut = (haveCutNext && cutNext != 0) || (haveCutPrev && cutPrev != 0);
  } else if (runBuiltin) {
    // Nobody marked the clip so far: measure the pair ourselves and say so once, so a quality
    // problem can be traced to the detector instead of the runtime.
    if (data->sceneMode.exchange(2) == 0) {
      vsapi->logMessage(mtWarning,
                        FG_NS ": source frames carry no _SceneChangePrev/_SceneChangeNext; "
                               "falling back to the built-in scene detector (scene_threshold)",
                        core);
    }
    decision.sceneCut = decision.measure.hog >= data->sceneThreshold;
  }
  decision.duplicate = decision.duplicateAll ||
                       (checkDuplicate && decision.measure.blockMax < data->duplicateThreshold);
  return decision;
}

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
  // size or layout changes, so this costs a lock and a compare per frame.
  std::string error;
  auto config = data->srConfig;
  auto* session = SrSession::acquire(config, error);
  if (!session) {
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }
  VSFrame* out = vsapi->newVideoFrame(vsapi->getVideoFrameFormat(src), data->srWidth,
                                      data->srHeight, propSrc, core);
  if (!out) {
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to allocate the upscaled frame");
    return nullptr;
  }
  PlaneView view{};
  PlaneSink sink{};
  for (int plane = 0; plane < 3; ++plane) {
    view.data[plane] = vsapi->getReadPtr(src, plane);
    view.stride[plane] = vsapi->getStride(src, plane);
    sink.data[plane] = vsapi->getWritePtr(out, plane);
    sink.stride[plane] = vsapi->getStride(out, plane);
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
    vsapi->freeFrame(out);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }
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
    if (slot != 0 && srcA + 1 < data->numFrames) {
      vsapi->requestFrameFilter(srcA + 1, data->node, frameCtx);
    }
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
    return nullptr;
  }
  if (activationReason != arAllFramesReady) return nullptr;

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
      std::fprintf(stderr, "[vvfg] frame slot=0 fetch=%.2f alloc=0.00 gen=0.00 tail=0.00 total=%.2f ms\n",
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
    vsapi->freeFrame(a);
    if (!held) return nullptr;
    fg::markFrame(held, vsapi, 1, FB_TAIL, 0, slot);
    return held;
  }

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
    releasePair(vsapi, pair);
    if (!held) return nullptr;
    fg::markFrame(held, vsapi, 1, FB_SUPPRESSED, 0, slot);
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
  const PairDecision decision = decidePair(vsapi, data, pair.a, pair.b, vsapi->getFrameWidth(pair.a, 0),
                                           vsapi->getFrameHeight(pair.a, 0), core);

  if (decision.sceneCut) {
    // Between two unrelated shots the honest answer is the frame before the cut. The decision comes
    // before the output allocation so a cut costs no extra allocation.
    // Marker for the timeline: a cut is a one-shot decision, not a duration, and it is worth
    // seeing on its own axis rather than inferred from a hold's fallback code.
    if (vtrace::enabled()) {
      char cutArgs[160];
      std::snprintf(cutArgs, sizeof(cutArgs),
                    "{\"n\":%d,\"src\":%d,\"slot\":%d,\"by\":\"%s\",\"hog\":%.4f,\"next\":%d,\"prev\":%d}",
                    n, srcA, slot, decision.external ? "ext" : "builtin", decision.measure.hog,
                    int(decision.cutNext), int(decision.cutPrev));
      vtrace::instant("vfg", "cut", cutArgs);
    }
    resetHistoryOnHold(data);
    VSFrame* held = makeHold(vsapi, core, data, pair.a, slot, frameCtx, "held");
    releasePair(vsapi, pair);
    if (!held) return nullptr;
    fg::markFrame(held, vsapi, 1, FB_SCENE_CUT, 1, slot);
    return held;
  }

  if (decision.duplicate) {
    // Two frames a code value or two apart everywhere: an interpolated frame would be the same
    // picture, so skip the runtime and copy. Cheap way to serve 24fps holds in 60/120fps output.
    // Marker for the timeline: an instant on its own axis, so the view can tell a held duplicate
    // from a generated frame without decoding the fallback code.
    if (vtrace::enabled()) {
      char dupArgs[176];
      std::snprintf(dupArgs, sizeof(dupArgs),
                    "{\"n\":%d,\"src\":%d,\"slot\":%d,\"by\":\"%s\",\"block_max\":%.5f,\"all\":%d}",
                    n, srcA, slot, decision.duplicateAll ? "all" : "threshold",
                    decision.measure.blockMax, decision.duplicateAll ? 1 : 0);
      vtrace::instant("vfg", "dup", dupArgs);
    }
    resetHistoryOnHold(data);
    VSFrame* held = makeHold(vsapi, core, data, pair.a, slot, frameCtx, "duplicate");
    releasePair(vsapi, pair);
    if (!held) return nullptr;
    fg::markFrame(held, vsapi, 1, FB_DUPLICATE, 0, slot);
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
  // The trace span covers generate() alone; the split inside it comes from GenerateResult below,
  // which the engine fills from its own probes.
  const unsigned long long qpGen0 = vtrace::enabled() ? vtrace::nowQpc() : 0;
  if (!data->session->generate(prev, cur, pair.mvA ? &prevMv : nullptr,
                               pair.mvA ? &curMv : nullptr, data->streamId, srcA,
                               uint32_t(mult - 1), uint32_t(slot), format, sink, result, error)) {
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
    releasePair(vsapi, pair);
    if (!held) return nullptr;
    fg::markFrame(held, vsapi, 1, FB_SUPPRESSED, 0, slot);
    return held;
  }

  // With sr_order 1 the pair was interpolated at the clip's own size, so the generated frame still
  // has to be upscaled. Slot 0 and every hold are scaled by the filter itself, which is what makes the
  // node legal at a single size. sr_order 0 needs nothing here: the engine already ran at the target.
  if (data->srWidth && data->srOrder == 1) {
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

  fg::Timeline timeline = data->timeline;
  timeline.slot = slot;
  fg::applyTimelineProps(vsapi, out, pair.a, timeline);
  fg::markFrame(out, vsapi, 1, FB_NONE, 0, slot);
  if (std::getenv("VFG_TIMING")) {
    const auto tEnd = std::chrono::steady_clock::now();
    const auto ms = [](auto t1, auto t2) {
      return std::chrono::duration<double, std::milli>(t2 - t1).count();
    };
    std::fprintf(stderr, "[vvfg] frame slot=%d fetch=%.2f alloc=%.2f gen=%.2f tail=%.2f total=%.2f ms\n",
                 slot, ms(tFetch0, tAlloc0), ms(tAlloc0, tGen0), ms(tGen0, tGen1), ms(tGen1, tEnd),
                 ms(tFetch0, tEnd));
  }
  if (data->log) {
    std::fprintf(stderr,
                 "[" FG_NS "] frame %d from %d/%d slot %d/%d: %.2f ms (up %.2f rb %.2f gpu %.2f "
                 "cp %.2f wall %.2f)\n",
                 n, srcA, srcA + 1, slot, mult - 1, result.evaluateMs, result.uploadMs,
                 result.readbackMs, result.gpuMs, result.copyMs, result.wallMs);
  }
  releasePair(vsapi, pair);
  return out;
}

void VS_CC freeFilter(void* instanceData, VSCore* core, const VSAPI* vsapi) {
  auto* data = static_cast<FilterData*>(instanceData);
  (void)core;  // the CPU builds need no core here; the GPU stage uses it below
  // The GPU stage runs in the session's CUDA context and imports the core's planes, so it goes
  // first: releasing the session under it would leave the context gone.
#ifdef FG_GPU_RESIDENT
  if (data->gpuStage) {
    vfg::gpu::destroyStage(static_cast<vfg::gpu::Stage*>(data->gpuStage), core);
    data->gpuStage = nullptr;
  }
#endif
  // Null in the multi=1 (upscale only) mode, which never acquires a frame generator.
  if (data->session) Session::release(data->session);
  if (data->mvNode) vsapi->freeNode(data->mvNode);
  if (data->node) vsapi->freeNode(data->node);
  delete data;
}
