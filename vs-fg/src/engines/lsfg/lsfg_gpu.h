// The GPU-resident branch of vlsfg: frames stay on the device from the clip to the clip.
//
// The CPU path (fg_filter.cpp) packs frames on the host into the LSFG session's Vulkan staging
// buffers. A Vulkan-aware VapourSynth (API 4.3, ffGPUOutput) can hand the filter GPU resident frames
// instead: the source planes are imported into CUDA, converted to RGBA8 in the session's exported
// upload buffer, the Vulkan pipeline runs on the same physical device, and the generated RGBA8
// frame in the exported readback buffer is converted back into a GPU frame this filter owns.
//
// Everything here is optional at run time. fg_create.cpp asks canUse() before the filter is created
// and falls back to the CPU path whenever the answer is no (an older core, a CPU clip, a device that
// cannot export), so one DLL serves both kinds of script.
#pragma once

#include "common/fg_types.h"

#include <VapourSynth4.h>

#include <string>

#if VAPOURSYNTH_API_MINOR < 3
#error "the GPU-resident path needs the VapourSynth 4.3 headers (VapourSynth4.h with ffGPUOutput and VSVulkan4.h)"
#endif

// The filter instance as fg_filter.h defines it; the stage stores nothing from it but its session.
struct FilterData;

namespace lsfg {
namespace gpu {

struct Stage;

// Applies the `resident` parameter to this clip.
//
//   resident = 0 (default): keep the frames on the device when the clip already lives there;
//   resident = 1: always use the CPU path, and fail when the clip is GPU resident;
//   resident = 2: require the GPU path, and fail when it is not available.
bool canUse(const VSAPI* vsapi, VSCore* core, VSNode* node, const fg::Config& config,
            int resident, std::string& error, bool& gpuInput);

// Builds the CUDA side: CUDA device matching the session's Vulkan device, timeline exported, the
// session's upload/readback buffers imported, kernels loaded. Returns null and sets `error` when the
// device cannot be matched or a resource could not be created.
Stage* createStage(FilterData* data, VSCore* core, std::string& error);
void destroyStage(Stage* stage, VSCore* core);

// The frame function of the GPU-resident filter. Registered with createVideoFilterEx2(ffGPUOutput).
const VSFrame* VS_CC getFrame(int n, int activationReason, void* instanceData, void** frameData,
                              VSFrameContext* frameCtx, VSCore* core, const VSAPI* vsapi);

}  // namespace gpu
}  // namespace lsfg
