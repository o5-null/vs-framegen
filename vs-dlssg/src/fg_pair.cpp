// The helpers shared by the host frame path (fg_filter.cpp) and the GPU-resident path
// (dlssg_gpu_filter.cpp). Keeping one copy means a pair is fetched, held and judged the same way
// whichever side evaluates it.
#include "fg_pair.h"

#include <atomic>
#include <cstdint>
#include <string>

#include "fg_types.h"
#include "profiles.h"
#include "vtrace.h"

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


PairDecision decidePairFromMeasure(const VSAPI* vsapi, FilterData* data, const VSFrame* a,
                                   const VSFrame* b, int width, int height,
                                   const SceneMeasure* measured, VSCore* core) {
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

  // Duplicate flags from an outside detector (k7's GPU-resident scene stage writes
  // _DuplicateNext/_DuplicatePrev next to the _SceneChange* pair). When present, they own the
  // duplicate decision the same way _SceneChange* owns the cut decision, and the block-max
  // measurement is skipped.
  int64_t dupNext = 0;
  int64_t dupPrev = 0;
  const bool haveDupNext = fg::framePropInt(vsapi, a, "_DuplicateNext", dupNext);
  const bool haveDupPrev = fg::framePropInt(vsapi, b, "_DuplicatePrev", dupPrev);
  const bool externalDuplicate = haveDupNext || haveDupPrev;

  const bool runBuiltin = !decision.external && data->sceneThreshold > 0.0;
  const bool checkDuplicate = data->duplicateThreshold > 0.0 && !externalDuplicate;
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
    decision.measure =
        measured ? *measured : fg::measureScene(vsapi, a, b, width, height, data->format);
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
  decision.duplicate = externalDuplicate
                           ? ((haveDupNext && dupNext != 0) || (haveDupPrev && dupPrev != 0))
                           : (decision.duplicateAll ||
                              (checkDuplicate &&
                               decision.measure.blockMax < data->duplicateThreshold));
  return decision;
}

// The host caller's entry point: the pair is measured here when the thresholds ask for it.
PairDecision decidePair(const VSAPI* vsapi, FilterData* data, const VSFrame* a, const VSFrame* b,
                        int width, int height, VSCore* core) {
  return decidePairFromMeasure(vsapi, data, a, b, width, height, nullptr, core);
}

}  // namespace fg
