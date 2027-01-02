// The GPU-resident pass of the DLSS-G generator, split out of ngx_generate.cpp.
//
// The caller owns the buffers and the fence (see ResidentLayout in ngx_session.h); this file only
// prepares their handles and records one pass. Both entry points are NgxSession members declared
// in the public header.

#include "engines/ngx/ngx_session_impl.h"

namespace vdlssg {

// ---- GPU-resident path ------------------------------------------------------------------------

bool NgxSession::prepareResident(ResidentLayout& layout, std::string& error) {
  std::lock_guard<std::mutex> guard(g_lock);
  Impl& s = *impl_;
  layout = ResidentLayout{};
  if (!s.feature) {
    error = std::string("vdlssg: ") + engineName(s.engine) + " feature is not available";
    return false;
  }
  if (!s.gpu) {
    error = "vdlssg: the session has no device";
    return false;
  }
  // Only DLSS-G runs the resident branch, and it is the one engine whose back buffer is a 10-bit
  // UNORM word (rgb10). XeSS-FG refuses that format, so a profile without the DLSS engine never
  // asks for these buffers.
  if (!s.rgb10) {
    error = "vdlssg: the resident buffers need the 10-bit back buffer (config.rgb10Backbuffer)";
    return false;
  }
  if (!s.gpu->enableResident(error)) return false;
  for (int i = 0; i < 5; ++i) {
    const Gpu::ResidentBuffer& b = s.gpu->resident(i);
    layout.buffers[i] = b.handle;
    layout.pitch[i] = b.pitch;
    layout.bytes[i] = b.bytes;
  }
  layout.colorWidth = s.width;
  layout.colorHeight = s.height;
  layout.motionWidth = s.motionWidth;
  layout.motionHeight = s.motionHeight;
  layout.fence = s.gpu->residentFenceHandle();
  return true;
}

bool NgxSession::residentRun(const ResidentPass& pass, GenerateResult& result,
                             uint64_t& signalValue, std::string& error, int slot, bool async) {
  const uint32_t ringSlot = slot < 0 ? 0u : uint32_t(slot);
  if (slot < 0) async = false;
  std::lock_guard<std::mutex> guard(g_lock);
  Impl& s = *impl_;
  signalValue = 0;
  result = GenerateResult{};
  if (!s.feature) {
    error = std::string("vdlssg: ") + engineName(s.engine) + " feature is not available";
    return false;
  }
  if (!s.gpu || !s.gpu->residentReady()) {
    error = "vdlssg: the resident buffers were not prepared";
    return false;
  }
#if defined(FG_PLUGIN_VDLSSG)
  if (s.srSession) {
    error = "vdlssg: the GPU-resident path does not run together with super resolution; drop sr";
    return false;
  }
#endif
  uint32_t mfCount = pass.multiFrameCount < 1 ? 1 : pass.multiFrameCount;
  uint32_t mfIndex = pass.multiFrameIndex < 1 ? 1 : pass.multiFrameIndex;
  if (mfIndex > mfCount) mfIndex = mfCount;
  if (mfCount > s.multiFrameCountMax) {
    error = "vdlssg: multiFrameCount " + std::to_string(mfCount) +
            " exceeds DLSSG.MultiFrameCountMax " + std::to_string(s.multiFrameCountMax);
    return false;
  }
  const auto wallStart = std::chrono::steady_clock::now();
  s.residentMultiBound = mfCount;
  // A pass that will not be waited right away uses its own recording slot, so the previous pass's
  // allocator stays in flight while this one records. Both ring slots are visited in turn.
  if (!s.gpu->beginSlot(ringSlot, error)) return false;
  // The kernels that filled the shared buffers signalled this value on the exported fence; the
  // queue must not read the buffers before it. 0 = the caller synchronised its stream by itself.
  s.gpu->recordResidentWait(pass.cudaValue);
  // XeMfg ignores the OutputDisableInterpolation parameter entirely, so both the reset-copy and the
  // readback of that word are dead work for it (and the word stays at its fail-closed value).
  const bool reports = s.providerReportsSuppression();
  if (reports) s.gpu->recordDisableReset();
  if (pass.copyColor) s.gpu->recordResidentColorCopyIn(pass.colorSlot);
  if (pass.copyMotion) s.gpu->recordResidentMotionCopyIn(pass.motionSlot);
  // The textures now hold the frame, so the pass neither uploads a colour plane nor re-copies the
  // constant motion field.
  s.gpu->recordPreEvaluate(false, false);
  if (s.provider && s.provider->kind() == NgxProviderKind::XeMfg) s.gpu->recordXeMfgInputs();

  NVSDK_NGX_DLSSG_Opt_Eval_Params opt{};
  buildEvalOptions(opt, s.width, s.height, pass.reset, s.camera, pass.affine);
  // The shared buffers are R10G10B10A2 words, which is exactly the runtime's HDR colour-buffer path.
  opt.colorBuffersHDR = true;
  opt.mvecsSubrectSize = {s.motionWidth, s.motionHeight};
  opt.backbufferSubrectSize = {s.width, s.height};
  opt.multiFrameCount = mfCount;
  opt.multiFrameIndex = mfIndex;

  NVSDK_NGX_D3D12_DLSSG_Eval_Params eval{};
  eval.pBackbuffer = eval.pHudless = s.gpu->colorTexture();
  eval.pDepth = s.gpu->depthTexture();
  eval.pMVecs = s.gpu->motionTexture();
  eval.pOutputInterpFrame = s.gpu->outputTexture();
  eval.pOutputDisableInterpolation = s.gpu->disableTexture();
  s.params->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, s.frameId++);
  const NVSDK_NGX_Result r =
      s.provider ? s.provider->evaluate(s.gpu->list(), s.featureHandle, eval, opt)
                 : NGX_D3D12_EVALUATE_DLSSG(s.gpu->list(), s.feature, s.params, &eval, &opt);
  s.gpu->recordEvaluated();
  // The capturing pass hands the picture back through the shared output buffer and signals the
  // fence after the copy, so the caller's stream knows when it may read it.
  if (!pass.reset) {
    signalValue = pass.outSignal;
    s.gpu->recordResidentCopyOut(signalValue);
  }
  if (reports) s.gpu->recordDisableReadback();
  if (async) {
    // Submit and return: the queue works through this pass while the caller records the next one.
    if (!s.gpu->submit(error)) return false;
    if (NVSDK_NGX_FAILED(r)) {
      error = describe("EvaluateDlssg", r);
      return false;
    }
    result.wallMs = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - wallStart)
                        .count();
    return true;
  }
  if (!s.gpu->endAndWait(error)) return false;
  if (NVSDK_NGX_FAILED(r)) {
    error = describe("EvaluateDlssg", r);
    return false;
  }
  bool suppressed = false;
  if (reports) {
    suppressed = s.gpu->readDisable(error, int(ringSlot));
    if (!error.empty()) return false;
  }
  result.suppressed = suppressed && mfCount <= 1 && reports;
  result.evaluateMs = s.gpu->timings().evaluateMs;
  result.gpuMs = s.gpu->timings().totalMs;
  result.copyMs = s.gpu->timings().copyMs;
  result.wallMs = std::chrono::duration<double, std::milli>(
                      std::chrono::steady_clock::now() - wallStart)
                      .count();
  return true;
}

bool NgxSession::providerReportsSuppression() const {
  std::lock_guard<std::mutex> guard(g_lock);
  return impl_->providerReportsSuppression();
}

bool NgxSession::waitResident(GenerateResult& result, std::string& error, int slot) {
  std::lock_guard<std::mutex> guard(g_lock);
  Impl& s = *impl_;
  if (!s.gpu || slot < 0) return true;
  if (!s.gpu->waitSlot(uint32_t(slot), error)) return false;
  s.gpu->readColorProbe();
  const bool reports = s.providerReportsSuppression();
  bool suppressed = false;
  if (reports) {
    suppressed = s.gpu->readDisable(error, slot);
    if (!error.empty()) return false;
  }
  // The multi-frame bound the pass ran with is the one residentRun was given; only the 2x path
  // obeys the suppression hint (see ngx_generate.cpp: a later slot of a pair sets it too).
  result.suppressed = suppressed && s.residentMultiBound <= 1 && reports;
  result.evaluateMs = s.gpu->slotTimings(uint32_t(slot)).evaluateMs;
  result.gpuMs = s.gpu->slotTimings(uint32_t(slot)).totalMs;
  result.copyMs = s.gpu->slotTimings(uint32_t(slot)).copyMs;
  return true;
}

}  // namespace vdlssg
