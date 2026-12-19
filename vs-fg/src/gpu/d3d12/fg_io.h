// Pixel IO and evaluation-matrix helpers shared by the frame generation sessions.
//
// These used to live inside ngx_session.cpp only. ANR needs the same upload/readback code, and
// this repository's convention is one self-contained pixel-IO copy per engine translation unit
// (fsr4_gpu.cpp and vfg_session.cpp each carry their own parallelRows), so the ANR build links
// this file instead of reaching into ngx_session.cpp. ngx_session.cpp keeps its own copy: it is
// already shipping, and moving it here would change the working vdlssg / vxessfg binaries for no
// functional gain.
//
// Everything here assumes the texture layout d3d12_ctx.h declares: colour and output are
// R16G16B16A16_FLOAT (or R10G10B10A2_UNORM for engines that refuse float), depth is R32_FLOAT and
// motion is R16G16_FLOAT in units of frame pixels pointing from this frame back to the previous.

#pragma once

#include "gpu/d3d12/d3d12_ctx.h"
#include "common/fg_types.h"

// The DLL flavoured helpers, not nvsdk_ngx_helpers_dlssg.h, which is only a deprecated forwarding
// header that emits a #pragma message on every compile.
#include <nvsdk_ngx_helpers_dlssg_d3d.h>

#include <cstdint>
#include <functional>
#include <string>

namespace vdlssg {

// The back buffer a feature is created with: 10 bits for engines that refuse float, RGBA half
// otherwise. ANR is a DLSS-G replacement, so it takes the RGBA16F path.
DXGI_FORMAT fgColorFormatFor(fg::Engine engine);

// RGBS planes, or planar YUV converted on the way, into the colour upload buffer (A = 1).
bool fgUploadColor(Gpu& gpu, const fg::PlaneView& frame, uint32_t width, uint32_t height,
                   const fg::ColorFormat& format, std::string& error);

// The colour texture the engine wrote back into the caller's planes. A YUV caller gets planar
// YUV, with chroma as a box average of the subW x subH block.
bool fgReadbackColor(Gpu& gpu, const fg::PlaneSink& out, uint32_t width, uint32_t height,
                     const fg::ColorFormat& format, std::string& error);

// Official multi-frame batch readback: decode generated frame `slot` from segment `slot` of the
// segmented readback buffer (RGB path only; a YUV caller must use the single-slot fgReadbackColor).
// The buffer is mapped/unmapped internally around the copy.
bool fgReadbackColorSlot(Gpu& gpu, uint32_t slot, const fg::PlaneSink& out, uint32_t width,
                         uint32_t height, std::string& error);
// Decode one RGB readback plane already resident in host memory (used by the batch cache, which
// copies all segments out of the mapped buffer in one go and decodes each slot on demand).
void fgReadbackColorFromRaw(const uint8_t* raw, size_t pitch, bool tenBit, uint32_t width,
                            uint32_t height, const fg::PlaneSink& out);

// Motion field: R16G16_FLOAT per texel, units of frame pixels.
bool fgUploadMotion(Gpu& gpu, const fg::PlaneView& mv, std::string& error);

// Zero the motion upload buffer. Used by the NVOF path for the first push of a stream: there is no
// previous frame to measure against, and unlike the init-time constant fill this also clears a field
// left over from before a seek or a scene cut.
bool fgZeroMotion(Gpu& gpu, std::string& error);

// Constant depth 0.5 and zero motion. Both inputs are mandatory (a null one is rejected with
// 0xbad0000a) but their contents are free: video has no engine MV for depth to disambiguate.
bool fgFillConstantInputs(Gpu& gpu, uint32_t width, uint32_t height, std::string& error);

// Per-pass DLSS-G evaluation state from a camera description (0 = nothing known) plus the global
// motion fitted for that pass's frame.
void fgBuildEvalOptions(NVSDK_NGX_DLSSG_Opt_Eval_Params& o, uint32_t width, uint32_t height,
                        bool reset, int camera, const float affine[6]);

// Fits p_prev = A * p_cur (affine, pixels) from one motion field. out = {a0,a1,a2,b0,b1,b2},
// identity = all zeros. Returns false when the field has too few usable samples.
bool fgFitGlobalAffine(const fg::PlaneView& mv, uint32_t width, uint32_t height, float out[6]);

// Row-parallel helper: splits [0, height) into bands across a persistent thread pool. The caller
// is one of the workers.
void fgParallelRowsImpl(uint32_t height, const std::function<void(uint32_t, uint32_t)>& fn);

template <typename Fn>
void fgParallelRows(uint32_t height, Fn fn) {
  fgParallelRowsImpl(height, [&fn](uint32_t begin, uint32_t end) { fn(begin, end); });
}

}  // namespace vdlssg
