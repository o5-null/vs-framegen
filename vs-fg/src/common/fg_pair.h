// The per-frame helpers both frame paths share: fetching the pair, the source and hold frames,
// the cut/duplicate decision, and the pair measurement. The host path and the GPU-resident path
// (dlssg_gpu_filter.cpp) run the same requests and decisions, so they live here instead of in one
// of the two filters.
#pragma once

#include "common/fg_filter.h"
#include "common/fg_scene.h"

namespace fg {

struct PairFrames {
  const VSFrame* a = nullptr;      // the frame the output group belongs to; also the hold source
  const VSFrame* b = nullptr;      // its partner; may be null at the tail of the clip
  const VSFrame* c = nullptr;      // the second frame past a, only when kFeedAhead
  const VSFrame* mvA = nullptr;    // motion field for the first fed frame
  const VSFrame* mvB = nullptr;    // motion field for the second fed frame
};

// The decision for one pair: whether it is a cut, whether it is a duplicate, and the measurement
// both answers came from (for the traces below).
struct PairDecision {
  bool sceneCut = false;
  bool duplicate = false;
  bool external = false;   // the caller's own flags decided the cut
  bool cutByFallback = false;  // the cut came from the corr/mae fallback, not HOG
  bool duplicateAll = false;
  int64_t cutNext = 0;     // -1 when the frame carried no _SceneChangeNext
  int64_t cutPrev = 0;     // -1 when the frame carried no _SceneChangePrev
  SceneMeasure measure;
};

#if defined(FG_PLUGIN_VANR)
constexpr bool kFeedAhead = true;
#else
constexpr bool kFeedAhead = false;
#endif

void releasePair(const VSAPI* vsapi, PairFrames& pair);
VSFrame* makeSourceFrame(const VSAPI* vsapi, VSCore* core, const FilterData* data,
                         const VSFrame* a, VSFrameContext* frameCtx);
VSFrame* makeHold(const VSAPI* vsapi, VSCore* frameCtxCore, const FilterData* data,
                  const VSFrame* src, int slot, VSFrameContext* frameCtx, const char* what);
bool fetchPairAt(const VSAPI* vsapi, const FilterData* data, int prevIdx, int curIdx,
                 VSFrameContext* frameCtx, PairFrames& pair);
bool fetchPair(const VSAPI* vsapi, const FilterData* data, int srcA, VSFrameContext* frameCtx,
               PairFrames& pair);
// `builtinAllowed` false means an outside stage (a cadence stage) owns this decision: only the
// external _SceneChange flags are read and neither the built-in cut nor the duplicate detector runs.
// `pairFirst` >= 0 enables the per-pair measurement cache in `data->sceneCache`.
PairDecision decidePairFromMeasure(const VSAPI* vsapi, FilterData* data, const VSFrame* a,
                                   const VSFrame* b, int width, int height,
                                   const SceneMeasure* measured, VSCore* core,
                                   bool builtinAllowed = true, int pairFirst = -1);
PairDecision decidePair(const VSAPI* vsapi, FilterData* data, const VSFrame* a, const VSFrame* b,
                        int width, int height, VSCore* core, int pairFirst = -1);
void resetHistoryOnHold(FilterData* data);

}  // namespace fg
