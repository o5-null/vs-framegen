// Shared per-frame scheduling between the host path (fg_filter.cpp) and the GPU-resident paths
// (dlssg_gpu_filter.cpp, vfg_gpu_filter.cpp).
//
// The three filters run the same sequence for one output frame: resolve the cadence group the
// frame belongs to, repeat the source for the group head, hold the source at the tail or on a cut,
// otherwise judge the pair and interpolate. Only where the pixels live differs. Everything that
// decides *which* frame is produced, and how the output frame is described to the core, lives here
// so the paths cannot drift apart.
#pragma once

#include "common/fg_filter.h"
#include "common/fg_pair.h"

namespace fg {

// One step of the cadence search either side of the current frame: a repeat group spans at most
// kCadenceSpan + 1 source frames (on-two / on-three).
constexpr int kCadenceSpan = 2;

// The repeat group an output frame belongs to, read from the _CadenceStart/_CadenceRun properties a
// cadence stage (k7's GPU_CADENCE) writes on every source frame.
struct CadenceGroup {
  bool fromProps = false;  // the properties were present, even if they resolved to run = 1
  int64_t start = 0;       // first source frame of the group
  int64_t run = 1;         // source frames in the group (1..kCadenceSpan + 1)
  int pos = 0;             // output timeline position inside the group
  int pairA = 0;           // source pair [pairA, pairB] to interpolate for this output frame
  int pairB = 0;
};

// Resolves the group for output frame n (source frame srcA, `mult` output frames per source frame).
// Absent properties mean "no cadence stage": every frame is its own group of one.
CadenceGroup resolveCadence(const VSAPI* vsapi, const VSFrame* plainA, int n, int mult, int srcA,
                            int numFrames);

// True when this output frame is the tail of the clip: no distinct frame follows to interpolate
// against and no cadence group stretches past it.
bool isTailFrame(const FilterData* data, int srcA, const CadenceGroup& group);

// Requests the source window a cadence group can reach: [srcA - kCadenceSpan, srcA + kCadenceSpan
// + 1]. `copies` requests per index (2 = one plain and one exportable copy), `motion` also requests
// the motion clip's frames when the filter has one.
void requestCadenceWindow(const VSAPI* vsapi, const FilterData* data, VSFrameContext* frameCtx,
                          int srcA, int copies, bool motion);

// Checks the group's last frame for an external cut flag (_SceneChangeNext): a cut at the end of
// the group must not be interpolated across. `ok` is false when that frame could not be fetched;
// the filter error is already set in that case.
bool cadenceCutEnd(const VSAPI* vsapi, const FilterData* data, const VSFrame* plainA, int srcA,
                   const CadenceGroup& group, VSFrameContext* frameCtx, bool& ok);

// ---- output frame construction ----------------------------------------------------------------

// The source frame repeated as slot 0 of its group: same picture sharing the source planes (no
// copy, safe for GPU-only frames), with a property map of its own because the timeline changed.
VSFrame* repeatSourceFrame(const VSAPI* vsapi, VSCore* core, const FilterData* data,
                           const VSFrame* a, VSFrameContext* frameCtx);

// The source frame held at `slot` sharing its planes (tail of the clip). The caller marks the
// fallback reason with markFrame/finishOutputFrame.
VSFrame* holdSourceFrame(const VSAPI* vsapi, VSCore* core, const FilterData* data, const VSFrame* a,
                         int slot, VSFrameContext* frameCtx);

// Finishes a returned output frame: timeline properties plus the slot markers the core reads.
void finishOutputFrame(const VSAPI* vsapi, const FilterData* data, VSFrame* out, const VSFrame* src,
                       int slot, int generated, int fallback, int sceneCut);

// ---- timeline trace ---------------------------------------------------------------------------
// One-shot cut / duplicate markers on the trace's own axes (`cat` is "vfg" or "dlssg").
void traceCut(const char* cat, int n, int srcA, int slot, const PairDecision& decision);
void traceDuplicate(const char* cat, int n, int srcA, int slot, const PairDecision& decision);

}  // namespace fg
