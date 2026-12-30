// The helpers shared by the host frame path (fg_filter.cpp) and the GPU-resident path
// (dlssg_gpu_filter.cpp). Keeping one copy means a pair is fetched, held and judged the same way
// whichever side evaluates it.
#include "common/fg_pair.h"

#include <atomic>
#include <cstdint>
#include <string>

#include "common/fg_schedule.h"
#include "common/fg_types.h"
#include "common/profiles.h"
#include "common/vtrace.h"

namespace fg {

// ANR's provider answers with the interpolation of the pair its history already held when the
// evaluate arrived, so every output frame would show the previous pair. Feeding the engine one
// pair further along cancels that exactly: output frame n sits between srcA and srcA+1, and the
// engine is handed srcA+1 and srcA+2. Measured with a binary step clip (5 frames, one 0->1 edge):
// without this the mid slot of pair (3,4) came back as 0.0 instead of 0.5.
// A held pair (tail / cut / duplicate) never reaches session->generate(), so a session that keeps
// a rolling history of fed pairs would still interpolate the next real pair against a stale one.
// Only ANR declares FG_SESSION_RESET_ON_HOLD; for the other engines this is a no-op that compiles
// away, since Session is a compile-time alias with no virtual base (profiles.h, fg_filter.h).
void resetHistoryOnHold(FilterData* data) {
#ifdef FG_SESSION_RESET_ON_HOLD
  if (data->session) data->session->resetHistory();
#else
  (void)data;
#endif
}

// The input frames one output frame needs, in the order they were requested.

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
  if (data->srWidth == 0) {
    // Untouched path: one frame holding the source own planes, so no pixel is copied (shared with
    // the GPU-resident paths, see fg_schedule.h).
    return repeatSourceFrame(vsapi, core, data, a, frameCtx);
  }
  // With super resolution the node is at the target size in either order, so the repeat is scaled
  // here. sr_order 0 could upscale it inside the engine pass instead, but that costs a full SR
  // evaluation to recreate a picture the source already holds.
  VSFrame* out = fg::copyScaled(vsapi, a, data->srWidth, data->srHeight, core);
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
  if (!scale) {
    // 共享源帧平面、只换时间轴属性：与 GPU 路径同一实现，省掉整帧 CPU memcpy。
    return holdSourceFrame(vsapi, frameCtxCore, data, src, slot, frameCtx);
  }
  // With super resolution the repeat has to line up with the size the node reports, so it is scaled on
  // the CPU instead of upscaled again by the runtime.
  VSFrame* held = fg::copyScaled(vsapi, src, data->srWidth, data->srHeight, frameCtxCore);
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
bool fetchPairAt(const VSAPI* vsapi, const FilterData* data, int prevIdx, int curIdx,
                 VSFrameContext* frameCtx, PairFrames& pair) {
  pair.a = vsapi->getFrameFilter(prevIdx, data->node, frameCtx);
  if (!pair.a) {
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the source frame");
    return false;
  }
  pair.b = vsapi->getFrameFilter(curIdx, data->node, frameCtx);
  if (!pair.b) {
    releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the next source frame");
    return false;
  }
  if (kFeedAhead && curIdx + 1 < data->numFrames) {
    pair.c = vsapi->getFrameFilter(curIdx + 1, data->node, frameCtx);
    if (!pair.c) {
      releasePair(vsapi, pair);
      fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the second next source frame");
      return false;
    }
  }
  if (data->mvNode) {
    // The motion field belongs to the frame it describes, so it follows the fed pair, not a/b.
    const int mvOff = kFeedAhead ? 1 : 0;
    pair.mvA = vsapi->getFrameFilter(prevIdx + mvOff, data->mvNode, frameCtx);
    pair.mvB = vsapi->getFrameFilter(curIdx + mvOff, data->mvNode, frameCtx);
    if (!pair.mvA || !pair.mvB) {
      releasePair(vsapi, pair);
      fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the motion frame");
      return false;
    }
  }
  return true;
}

bool fetchPair(const VSAPI* vsapi, const FilterData* data, int srcA, VSFrameContext* frameCtx,
               PairFrames& pair) {
  return fetchPairAt(vsapi, data, srcA, srcA + 1, frameCtx, pair);
}


PairDecision decidePairFromMeasure(const VSAPI* vsapi, FilterData* data, const VSFrame* a,
                                   const VSFrame* b, int width, int height,
                                   const SceneMeasure* measured, VSCore* core, bool builtinAllowed,
                                   int pairFirst) {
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

  // A cadence stage owns the pair: the external flags still decide the cut, but the built-in
  // cut and duplicate detectors stay off even when the pair carries no flags.
  const bool runBuiltin = builtinAllowed && !decision.external && data->sceneThreshold > 0.0;
  const bool checkDuplicate = builtinAllowed && data->duplicateThreshold > 0.0;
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
    decision.measure = measured ? *measured
                       : pairFirst >= 0
                           ? measureSceneCached(vsapi, data->sceneCache, pairFirst, a, b, width,
                                                height, data->format)
                           : fg::measureScene(vsapi, a, b, width, height, data->format);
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
    decision.sceneCut = sceneCutFromMeasure(decision.measure, data->sceneThreshold);
    decision.cutByFallback = decision.sceneCut && decision.measure.hog < data->sceneThreshold;
  }
  decision.duplicate = decision.duplicateAll ||
                       (checkDuplicate && decision.measure.blockMax < data->duplicateThreshold);
  return decision;
}

// The host caller's entry point: the pair is measured here when the thresholds ask for it.
PairDecision decidePair(const VSAPI* vsapi, FilterData* data, const VSFrame* a, const VSFrame* b,
                        int width, int height, VSCore* core, int pairFirst) {
  return decidePairFromMeasure(vsapi, data, a, b, width, height, nullptr, core, true, pairFirst);
}

}  // namespace fg
