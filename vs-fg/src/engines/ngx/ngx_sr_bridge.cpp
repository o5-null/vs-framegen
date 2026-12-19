// The super-resolution hand-off of the DLSS-G/XeSS-FG generator, split out of ngx_generate.cpp.
//
// sr_order 0 only: the frame the engine interpolates from has been upscaled by the SR session that
// lives next to it in Impl. Both the CPU entry point (Impl::upscale/upscaleOnce) and the zero-copy
// bridge (runBridgeUpscale) are here; the declarations are in ngx_session_impl.h.

#include "engines/ngx/ngx_session_impl.h"

namespace vdlssg {


// sr_order 0: the picture DLSS-G consumes has been upscaled, so it is a plain RGBS frame of the
// generator's own size. This only marshals it: the frame arrives in this session's colour texture,
// goes to the SR session, and comes back here ready for the pass that follows.
bool NgxSession::Impl::upscale(const PlaneView& src, const ColorFormat& fmt, GenerateResult& srResult,
                               bool reset, std::string& error) {
  // The runtime pauses its own evaluation when it runs out of a resource, the helper reports it, the
  // command list stays open and the identical call resumes where it stopped. Nothing else retries.
  for (uint32_t attempt = 0; attempt < 8; ++attempt) {
    srResult = GenerateResult{};
    if (!upscaleOnce(src, fmt, srResult, reset, error)) return false;
    if (!srResult.interrupted) return true;
  }
  error = "vdlssg: super resolution kept interrupting its evaluation";
  return false;
}

bool NgxSession::Impl::upscaleOnce(const PlaneView& src, const ColorFormat& fmt,
                                   GenerateResult& srResult, bool reset, std::string& error) {
#if defined(FG_PLUGIN_VDLSSG)
  if (!srSession) {
    error = "vdlssg: super resolution was requested but its session is not available";
    return false;
  }
  // The host uploaded the frame into the SR session's own colour and motion textures (SrSession::upload),
  // so an empty view tells the session not to upload again; it only runs the runtime. One stream id
  // for the whole clip, so the SR history is dropped exactly where the frame generator drops its own.
  // When the two sessions share a device the SR output *is* the engine's colour texture after the
  // borrow, so there is nothing to copy back. Only a session that made a device of its own needs the
  // explicit texture copy (and the fence between the two queues that comes with it).
  const auto handOff = [](Impl& impl, std::string& err) {
    if (impl.srSession->sharesDevice()) {
      impl.gpu->borrowSrOutput(impl.srSession->outputTexture());
      return true;
    }
    if (!impl.gpu->begin(err)) return false;
    impl.gpu->recordSrResultToColor();
    return impl.gpu->endAndWait(err);
  };
  // Both sessions sit on the same device, so "before" is per-pass: either this pass rebuilt the
  // frame generator's colour texture (set reset) or it did not (history carries over).
  const PlaneView uploaded{};
  if (!srSession->evaluate(uploaded, nullptr, 0, 0, srStreamId, reset, fmt, srResult, error))
    return false;
  return handOff(*this, error);
#else
  (void)src;
  (void)fmt;
  (void)srResult;
  (void)error;
  return false;
#endif
}

#if defined(FG_PLUGIN_VDLSSG)
bool runBridgeUpscale(NgxSession::Impl& s, void* shared, const ColorFormat& format,
                      GenerateResult& srResult, std::string& error) {
  // sr_order 0 with the bridge: the picture the engine interpolates from has to be upscaled first,
  // and both sessions live on this process's single device, so the frames never leave the GPU.
  //
  //   convert -> sr.uploadFromColour (colour texture -> SR input)
  //   sr.evaluate(no planes)  -- reads the SR input, writes the SR output
  //   borrow -> the engine's colour texture becomes the SR output itself, so the pass that follows
  //             interpolates the upscaled picture in place
  //
  // The colour texture is only swapped to the SR output *after* the last use of its own resource;
  // swapping first would leave recordSrInputToColor() copying from the borrowed texture into itself.
  (void)shared;
  if (!s.srSession->sharesDevice()) {
    // Separate devices: nothing can be shared, so this path would need a host round trip. It is not
    // reachable from the plugin (the frame generator always publishes its device first) and is
    // refused rather than silently doing nothing.
    error = "vdlssg: super resolution needs the frame generator's device to hand over frames "
            "without a copy";
    return false;
  }
  s.gpu->recordConvertInput(0);
  if (!s.gpu->endAndWait(error)) return false;
  if (!s.gpu->begin(error)) return false;
  s.gpu->recordSrInputToColor();
  if (!s.gpu->endAndWait(error)) return false;
  if (!s.srSession->evaluate(PlaneView{}, nullptr, 0, 0, s.srStreamId, false, format, srResult,
                             error)) {
    return false;
  }
  // The SR pass ends with its output in a sampled state and the engine's queue is a different one,
  // so the copy order is: SR program has finished (evaluate waits its fence), now the engine takes
  // the output over as its colour texture.
  s.gpu->borrowSrOutput(s.srSession->outputTexture());
  return true;
}
#endif

}  // namespace vdlssg
