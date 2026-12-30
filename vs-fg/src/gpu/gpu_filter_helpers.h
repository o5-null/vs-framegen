// Shared helpers for the GPU-resident frame filters (vfg_gpu_filter / lsfg_gpu_filter).
//
// Both filters cache the yuv -> packed source conversion per source slot and run the same built-in
// scene/duplicate decision on the device when the host provides no GPU_SCENE properties. Keeping
// that logic here keeps the two copies from drifting apart.
#pragma once

#include "common/fg_filter.h"
#include "common/fg_pair.h"
#include "common/fg_props.h"
#include "common/fg_scene.h"
#include "gpu/gpu_stage.h"

#include <cstdint>
#include <string>

namespace fg {
namespace gpu {

// Convert `frame` into the stage's source slot `slot` unless the cached (frame number, target
// address, colour format) matches. `target` is the destination surface address and is part of the
// key because the lane/session may rebuild its buffers mid-stream. `hit` reports whether the
// conversion was skipped (used for logging).
template <typename StageT>
bool convertSourceCached(StageT& stage, const ImportedFrame& frame, int slot, int64_t frameNo,
                         const fg::ColorFormat& format, CUdeviceptr target, std::string& error,
                         bool* hit = nullptr) {
  auto& cached = stage.srcSlots[slot];
  if (cached.valid && cached.frame == frameNo && cached.target == target &&
      cached.format.matches(format)) {
    if (hit) *hit = true;
    return true;
  }
  // Invalidate first: if the conversion fails the old contents can no longer be trusted.
  cached.valid = false;
  if (!toSourceSlot(stage, frame, slot, format, error)) return false;
  cached.frame = frameNo;
  cached.target = target;
  cached.format = format;
  cached.valid = true;
  if (hit) *hit = false;
  return true;
}

// Run the scene/duplicate decision for a pair on the GPU path: measure on the device only when the
// thresholds ask for it, then let the shared decision helper interpret the result. `holdOnly`
// skips everything (Dolby Vision or a cut at the group end). A cadence stage owns the pair, so the
// built-in detectors stay off, but the external _SceneChange flags are still read: the group's pair
// is the span a cut falls into. An outside cut detector (GPU_SCENE) owns the cut; the device
// measurement then only serves the duplicate detector when duplicate_threshold is on. Returns false
// only on a device error.
template <typename StageT>
bool decideResidentPair(StageT& stage, CUfunction sceneMeasure, FilterData* data,
                        const ImportedFrame& ia, const ImportedFrame& ib, const VSFrame* a,
                        const VSFrame* b, const fg::ColorFormat& format, bool holdOnly,
                        bool haveCadence, VSCore* core, PairDecision& decision,
                        std::string& error) {
  decision = PairDecision{};
  if (holdOnly) return true;
  // GPU_SCENE writes _SceneChangeNext on every frame, so a present property (value 0 or 1) means
  // an outside detector owns the cut decision.
  int64_t probe = 0;
  const bool haveExternal =
      fg::framePropInt(stage.vsapi, a, "_SceneChangeNext", probe) ||
      fg::framePropInt(stage.vsapi, b, "_SceneChangePrev", probe);
  const bool builtinAllowed = !haveCadence;
  const bool needsMeasure =
      builtinAllowed &&
      ((!haveExternal && data->sceneThreshold > 0.0) || data->duplicateThreshold > 0.0);
  SceneMeasure measure;
  if (needsMeasure) {
    if (!measurePair(stage, sceneMeasure, ia, ib, format, measure, error)) return false;
  }
  decision = decidePairFromMeasure(stage.vsapi, data, a, b, stage.width, stage.height,
                                   needsMeasure ? &measure : nullptr, core, builtinAllowed);
  return true;
}

}  // namespace gpu
}  // namespace fg
