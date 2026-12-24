// NGX D3D12 pass recording: builds the DLSS-G evaluation options and records/submits a single
// pass or a look-ahead pair on the Gpu ring.

#include "engines/ngx/ngx_session.h"

#include "engines/ngx/ngx_internal.h"
#include "engines/ngx/ngx_session_impl.h"
#include "engines/ngx/ngx_provider.h"

#include <d3d12.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers_dlssg.h>
#include <nvsdk_ngx_helpers_dlssg_d3d.h>

#include <chrono>
#include <cstdlib>
#include <string>

namespace vdlssg {

bool NgxSession::Impl::recordPass(bool reset, bool captureOutput, bool copyColor, bool copyMotion,
                                  uint32_t mfCount, uint32_t mfIndex, const float* cameraAffine,
                                  std::string& error, bool captureTexture) {
  const auto tRec = std::chrono::steady_clock::now();
  gpu->recordDisableReset();
  // recordPreEvaluate no longer refreshes the colour texture by itself (the super resolution pass
  // writes that texture directly), so a pass whose picture came in through uploadColor has to put it
  // on the texture here. Without this the engine keeps interpolating whatever the texture held --
  // an untouched (black) colour texture, which is what made every generated frame flat black.
  // Callers that fill the colour texture themselves (recordConvertInput on the shared-texture
  // bridge, borrowSrOutput for sr_order 0) leave copyColor false.
  if (copyColor) gpu->recordUploadColor();
  gpu->recordColorProbe();
  gpu->recordPreEvaluate(copyColor, copyMotion);
  // XeSS-FG provider (MFGUnlocker) assumes Depth/MVecs arrive in COPY_DEST; move them there before
  // the provider records its own barriers.
  if (provider && provider->kind() == NgxProviderKind::XeMfg) gpu->recordXeMfgInputs();

  NVSDK_NGX_DLSSG_Opt_Eval_Params opt{};
  buildEvalOptions(opt, width, height, reset, camera, cameraAffine);
  // The RGB10 HDR experiment uses the official HDR colour-buffer path. The default FP16 path keeps
  // the flag off: it is scRGB-like linear light, and turning this on changes the runtime's program
  // selection even though our pixel values are already linear.
  if (std::getenv("VDLSSG_HDR_RGB10") || rgb10) opt.colorBuffersHDR = true;
  // The engine's textures are width x height; the field may be coarser (a half-size estimator joins
  // in through uploadMotion). The runtime sizes these subrects from the textures themselves, so it
  // has to be told the field's extent or it falls back to the full render size and rejects it.
  opt.mvecsSubrectSize = {motionWidth, motionHeight};
  opt.backbufferSubrectSize = {width, height};
  // No UAV barrier here: the engine binds motion_ as a shader resource, and at this point it is in
  // NON_PIXEL_SHADER_RESOURCE. A UAV barrier on a non-UAV resource makes the list fail Close with
  // 0x80070057. The runtime orders its own reads; copyUploadToTexture retires its write with a
  // transition to NON_PIXEL_SHADER_RESOURCE, so the texture is ready to bind as-is.
  // Splits the pair into mfCount equal time slots; mfIndex picks which interpolated frame this
  // pass produces (1-based). The runtime derives the position from the index alone, so one
  // index per evaluation always lands where it would mid-sequence.
  opt.multiFrameCount = mfCount;
  opt.multiFrameIndex = mfIndex;

  NVSDK_NGX_D3D12_DLSSG_Eval_Params eval{};
  eval.pBackbuffer = eval.pHudless = gpu->colorTexture();
  eval.pDepth = gpu->depthTexture();
  eval.pMVecs = gpu->motionTexture();
  // Every pass needs a real output target, including the reset pass whose result is discarded.
  eval.pOutputInterpFrame = gpu->outputTexture();
  eval.pOutputDisableInterpolation = gpu->disableTexture();

  // The provider path keeps its parameters in a host-owned object (the provider frees nothing);
  // the Sm86 path still sets the key on the runtime parameter object the runtime allocated.
  if (provider && provider->kind() != NgxProviderKind::Sm86) {
    featureHandle.params->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, frameId++);
  } else {
    params->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, frameId++);
  }
  const auto tEval = std::chrono::steady_clock::now();
  const NVSDK_NGX_Result r =
      provider ? provider->evaluate(gpu->list(), featureHandle, eval, opt)
               : NGX_D3D12_EVALUATE_DLSSG(gpu->list(), feature, params, &eval, &opt);
  const auto tEvalEnd = std::chrono::steady_clock::now();
  gpu->recordEvaluated();
  if (captureOutput) {
    if (captureTexture) {
      gpu->recordConvertOutput();
    } else {
      gpu->recordPostEvaluate();
    }
  }
  gpu->recordDisableReadback();
  const auto tSync = std::chrono::steady_clock::now();
  const auto msBetween = [](std::chrono::steady_clock::time_point a,
                            std::chrono::steady_clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
  };
  passRecMs = msBetween(tRec, tEval);
  passEvalMs = msBetween(tEval, tEvalEnd);
  passPostMs = msBetween(tEvalEnd, tSync);
  if (NVSDK_NGX_FAILED(r)) {
    error = describe("EvaluateDlssg", r);
    return false;
  }
  return true;
}

// Look-ahead for the D3D12 ring: the next pair's reset pass and its first in-between share one
// command list on `slot` (the scheduler's prefetched slot), so no reset fence is waited in between.
// Both passes write the slot's timestamp queries; the pair pass's marks land last and are what the
// slot reports.
bool NgxSession::Impl::runLookaheadPair(uint32_t mfCount, const float* affineForReset,
                                        const float* affineForPair, bool copyMotion, int slot,
                                        std::string& error) {
  const uint32_t ringSlot = uint32_t(slot);
  if (!gpu->beginSlot(ringSlot, error)) return false;
  // Reset pass: re-initialises the temporal history on this pair's previous frame (the colour and
  // motion textures already hold it from the previous pair) without touching the staged upload.
  if (!recordPass(true, false, false, false, 1, 1, affineForReset, error, false)) return false;
  // First in-between: copies the staged next frame (and motion field) into the textures, then
  // evaluates mfIndex 1.
  if (!recordPass(false, true, true, copyMotion, mfCount, 1, affineForPair, error, false)) {
    return false;
  }
  return gpu->submit(error);
}

bool NgxSession::Impl::runPass(bool reset, bool captureOutput, bool copyColor, bool copyMotion,
                               uint32_t mfCount, uint32_t mfIndex, const float* cameraAffine,
                               std::string& error, bool captureTexture, int slot, bool async) {
  const uint32_t ringSlot = slot < 0 ? 0u : uint32_t(slot);
  if (slot < 0) async = false;
  if (!gpu->beginSlot(ringSlot, error)) return false;
  if (!recordPass(reset, captureOutput, copyColor, copyMotion, mfCount, mfIndex, cameraAffine,
                  error, captureTexture)) {
    return false;
  }
  const auto tSync = std::chrono::steady_clock::now();
  if (!gpu->submit(error)) return false;
  if (!async) {
    if (!gpu->waitSlot(ringSlot, error)) return false;
    gpu->readColorProbe();
    passSyncMs = std::chrono::duration<double, std::milli>(
                     std::chrono::steady_clock::now() - tSync)
                     .count();
    passGpuEvalMs = gpu->timings().evaluateMs;
    passGpuTotalMs = gpu->timings().totalMs;
  } else {
    // Timings of a deferred pass are resolved when its fence is waited (Gpu::slotTimings).
    passSyncMs = 0.0;
    passGpuEvalMs = 0.0;
    passGpuTotalMs = 0.0;
  }
  return true;
}

}  // namespace vdlssg
