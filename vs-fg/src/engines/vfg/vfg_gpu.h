// The GPU-resident branch of vvfg: frames stay on the device from the clip to the clip.
//
// The CPU path (fg_filter.cpp) costs one CUDA upload and one readback per generated frame, but its
// input is host memory either way. A Vulkan-aware VapourSynth (API 4.3, ffGPUOutput) can hand the
// filter GPU resident frames instead, and then no byte has to cross the bus: the source planes are
// exported as NT handles, imported into CUDA as linear memory, and the interpolated frame is written
// into a GPU frame this filter owns.
//
// Everything here is optional at run time. fg_create.cpp asks canUse() before the filter is created
// and falls back to the CPU path whenever the answer is no (an older core, a CPU clip, a device that
// cannot export), so one DLL serves both kinds of script.
#pragma once

#include "common/fg_types.h"

#include <VapourSynth4.h>

#include <string>

// ffGPUOutput, createVideoFilterEx2, newGPUVideoFrame and the VSVulkan API only exist from API
// minor 3 (VapourSynth R79/R82). A build that sets FG_RESIDENT_BUILD without those headers has no
// way to be correct, so it stops here rather than failing at a link error much later.
#if VAPOURSYNTH_API_MINOR < 3
#error "the GPU-resident path needs the VapourSynth 4.3 headers (VapourSynth4.h with ffGPUOutput and VSVulkan4.h)"
#endif

// The filter instance as fg_filter.h defines it; the stage stores nothing from it but its session.
struct FilterData;

namespace vfg {
namespace gpu {

struct Stage;

// Why the GPU path can or cannot run here, decided once at filter creation.
struct Probe {
  bool gpu = false;       // the frames stay on the device
  bool used = false;      // the caller is on a GPU resident clip and asked for the GPU path
  bool exportable = false;  // the Vulkan device can hand memory and semaphores to CUDA
};

// Applies the `resident` parameter to this clip.
//
//   resident = 0 (default): keep the frames on the device when the clip already lives there;
//   resident = 1: always use the CPU path, and fail when the clip is GPU resident (its planes
//                 cannot be read from the host, so there is no CPU path that could work);
//   resident = 2: require the GPU path, and fail when it is not available.
//
// Sets `error` when the request cannot be honoured. It sees the whole configuration, because a
// bridge may find that some option makes the device path impossible (a motion field size it cannot
// pack, a format it does not convert) and has to say which.
bool canUse(const VSAPI* vsapi, VSCore* core, VSNode* node, const fg::Config& config,
            int resident, std::string& error, bool& gpuInput);

// Builds the CUDA side: session lane prepared, timeline exported, kernels loaded. Returns null and
// sets `error` when the device cannot be matched or a resource could not be created.
Stage* createStage(FilterData* data, VSCore* core, std::string& error);
void destroyStage(Stage* stage, VSCore* core);

// The frame function of the GPU-resident filter. Registered with createVideoFilterEx2(ffGPUOutput).
const VSFrame* VS_CC getFrame(int n, int activationReason, void* instanceData, void** frameData,
                              VSFrameContext* frameCtx, VSCore* core, const VSAPI* vsapi);

}  // namespace gpu
}  // namespace vfg
