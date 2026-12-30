// Shared per-frame scheduling: cadence groups, frame requests, output frame construction and trace
// markers used by the host and GPU-resident filters alike.
#include "common/fg_schedule.h"

#include "common/fg_props.h"
#include "common/vtrace.h"

#include <cstdio>

namespace fg {

CadenceGroup resolveCadence(const VSAPI* vsapi, const VSFrame* plainA, int n, int mult, int srcA,
                            int numFrames) {
  CadenceGroup g;
  g.start = srcA;
  g.run = 1;
  int64_t start = srcA;
  int64_t run = 1;
  g.fromProps = framePropInt(vsapi, plainA, "_CadenceStart", start) &&
                framePropInt(vsapi, plainA, "_CadenceRun", run);
  const int last = numFrames > 0 ? numFrames - 1 : -1;
  if (g.fromProps) {
    if (start < 0 || start > srcA) start = srcA;
    if (run < 1) run = 1;
    if (run > kCadenceSpan + 1) run = kCadenceSpan + 1;
    // No distinct frame after the group (end of clip, unknown length): keep the per-pair path.
    if (last >= 0 && start + run > last) run = 1;
    if (run > 1 && start + run > srcA + kCadenceSpan + 1) run = 1;
  } else {
    start = srcA;
    run = 1;
  }
  g.start = start;
  g.run = run;
  // Position inside the group: the group's k source frames share one timeline of `mult` positions
  // and every position is held for k output frames ("dedup, interpolate, copy each frame k times").
  const int64_t j = int64_t(n) - start * mult;
  g.pos = int(j / run);
  g.pairA = int(run > 1 ? start : srcA);
  g.pairB = int(run > 1 ? start + run : srcA + 1);
  return g;
}

bool isTailFrame(const FilterData* data, int srcA, const CadenceGroup& group) {
  return group.run <= 1 && !(data->numFrames < 0 || srcA + 1 < data->numFrames);
}

void requestCadenceWindow(const VSAPI* vsapi, const FilterData* data, VSFrameContext* frameCtx,
                          int srcA, int copies, bool motion) {
  const int last = data->numFrames > 0 ? data->numFrames - 1 : -1;
  for (int i = srcA - kCadenceSpan; i <= srcA + kCadenceSpan + 1; ++i) {
    if (i < 0) continue;
    if (last >= 0 && i > last) continue;
    for (int c = 0; c < copies; ++c) vsapi->requestFrameFilter(i, data->node, frameCtx);
    if (motion && data->mvNode) vsapi->requestFrameFilter(i, data->mvNode, frameCtx);
  }
}

bool cadenceCutEnd(const VSAPI* vsapi, const FilterData* data, const VSFrame* plainA, int srcA,
                   const CadenceGroup& group, VSFrameContext* frameCtx, bool& ok) {
  ok = true;
  if (group.run <= 1) return false;
  // The flag sits on the group's last frame, which may be srcA itself.
  const VSFrame* endFrame = plainA;
  bool ownEnd = false;
  if (group.start + group.run - 1 != srcA) {
    endFrame = vsapi->getFrameFilter(int(group.start + group.run - 1), data->node, frameCtx);
    ownEnd = true;
  }
  if (!endFrame) {
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the group end frame");
    ok = false;
    return false;
  }
  int64_t cut = 0;
  const bool cutEnd = framePropInt(vsapi, endFrame, "_SceneChangeNext", cut) && cut != 0;
  if (ownEnd) vsapi->freeFrame(endFrame);
  return cutEnd;
}

VSFrame* repeatSourceFrame(const VSAPI* vsapi, VSCore* core, const FilterData* data,
                           const VSFrame* a, VSFrameContext* frameCtx) {
  const VSFrame* planes[3] = {a, a, a};
  const int indices[3] = {0, 1, 2};
  VSFrame* out = vsapi->newVideoFrame2(vsapi->getVideoFrameFormat(a), vsapi->getFrameWidth(a, 0),
                                       vsapi->getFrameHeight(a, 0), planes, indices, a, core);
  if (!out) {
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to allocate the source frame");
    return nullptr;
  }
  Timeline timeline = data->timeline;
  timeline.slot = 0;
  applyTimelineProps(vsapi, out, a, timeline);
  markFrame(out, vsapi, 0, FB_NONE, 0, 0);
  return out;
}

VSFrame* holdSourceFrame(const VSAPI* vsapi, VSCore* core, const FilterData* data, const VSFrame* a,
                         int slot, VSFrameContext* frameCtx) {
  const VSFrame* planes[3] = {a, a, a};
  const int indices[3] = {0, 1, 2};
  VSFrame* out = vsapi->newVideoFrame2(vsapi->getVideoFrameFormat(a), vsapi->getFrameWidth(a, 0),
                                       vsapi->getFrameHeight(a, 0), planes, indices, a, core);
  if (!out) {
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to allocate the held frame");
    return nullptr;
  }
  Timeline timeline = data->timeline;
  timeline.slot = slot;
  applyTimelineProps(vsapi, out, a, timeline);
  return out;
}

void finishOutputFrame(const VSAPI* vsapi, const FilterData* data, VSFrame* out, const VSFrame* src,
                       int slot, int generated, int fallback, int sceneCut) {
  Timeline timeline = data->timeline;
  timeline.slot = slot;
  applyTimelineProps(vsapi, out, src, timeline);
  markFrame(out, vsapi, generated, fallback, sceneCut, slot);
}

void traceCut(const char* cat, int n, int srcA, int slot, const PairDecision& decision) {
  if (!vtrace::enabled()) return;
  char args[256];
  std::snprintf(args, sizeof(args),
                "{\"n\":%d,\"src\":%d,\"slot\":%d,\"by\":\"%s\",\"hog\":%.4f,\"mae\":%.4f,"
                "\"corr\":%.4f,\"white\":%d,\"next\":%d,\"prev\":%d}",
                n, srcA, slot, decision.external ? "ext" : "builtin", decision.measure.hog,
                decision.measure.mae, decision.measure.corr, decision.measure.whiteFlash ? 1 : 0,
                int(decision.cutNext), int(decision.cutPrev));
  vtrace::instant(cat, "cut", args);
}

void traceDuplicate(const char* cat, int n, int srcA, int slot, const PairDecision& decision) {
  if (!vtrace::enabled()) return;
  char args[176];
  std::snprintf(args, sizeof(args),
                "{\"n\":%d,\"src\":%d,\"slot\":%d,\"by\":\"%s\",\"block_max\":%.5f,\"all\":%d}",
                n, srcA, slot, decision.duplicateAll ? "all" : "threshold",
                decision.measure.blockMax, decision.duplicateAll ? 1 : 0);
  vtrace::instant(cat, "dup", args);
}

}  // namespace fg
