// The GPU-resident branch of vdlssg: interpolation without a host round trip.
//
// The CPU path (fg_filter.cpp) uploads both source frames as YUV, evaluates, reads the generated
// picture back and converts it to the caller's planes. On a Vulkan-aware VapourSynth (API 4.3,
// ffGPUOutput) the clip already lives on the device, so this branch keeps it there:
//
//   source planes (Vulkan exports) --kernel--> shared D3D12 buffers --copy--> engine textures
//   engine output texture --copy--> shared D3D12 buffer --kernel--> output frame planes
//
// The buffers in the middle are created by ngx_session's D3D12 device (d3d12_ctx.cpp) and handed to
// CUDA as NT shared handles, so the two APIs never touch each other's resources directly.
//
// Everything here is optional at run time: fg_create.cpp asks canUse() first and keeps the CPU path
// whenever the answer is no, so one DLL serves both kinds of script.
#pragma once

#include "common/fg_types.h"

#include <VapourSynth4.h>

#include <string>

#if VAPOURSYNTH_API_MINOR < 3
#error "the GPU-resident path needs the VapourSynth 4.3 headers (VapourSynth4.h with ffGPUOutput and VSVulkan4.h)"
#endif

struct FilterData;

namespace dlssg {
namespace gpu {

struct Stage;

// Applies the `resident` parameter to this clip.
//
//   resident = 0 (default): keep the frames on the device when the clip already lives there;
//   resident = 1: always use the CPU path, and fail when the clip is GPU resident;
//   resident = 2: require the GPU path, and fail when it is not available.
//
// Sets `error` when the request cannot be honoured. It sees the whole configuration, because the
// bridge's own limits (HDR transfers, RGBS, super resolution, camera motion) are the reason a device
// path can be impossible, and the message has to name the option that blocks it.
bool canUse(const VSAPI* vsapi, VSCore* core, VSNode* node, const fg::Config& config,
            int resident, std::string& error, bool& gpuInput);

// Builds the CUDA side: the session's shared buffers imported, timeline exported, kernels loaded.
Stage* createStage(FilterData* data, VSCore* core, std::string& error);
void destroyStage(Stage* stage, VSCore* core);

// The frame function of the GPU-resident filter. Registered with createVideoFilterEx2(ffGPUOutput).
const VSFrame* VS_CC getFrame(int n, int activationReason, void* instanceData, void** frameData,
                              VSFrameContext* frameCtx, VSCore* core, const VSAPI* vsapi);

}  // namespace gpu
}  // namespace dlssg
