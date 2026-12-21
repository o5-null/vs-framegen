// Shared helpers for the DLSS super-resolution session and the frame generator that drives it.
//
// Two things live here because both sessions size their own textures:
//  * srInitNgx / srShutdownNgx -- thin wrappers over the process-wide NGX lifetime in ngx_lease.h,
//    which the frame generator shares; the reference count there decides when the RTX feature set is
//    loaded and taken down again.
//  * SrSession -- one D3D12 device, one DLSS SR feature, serialised evaluation. The frame generator
//    runs it before interpolating (sr_order 0); otherwise the filter runs it after interpolation
//    (sr_order 1).

#pragma once

#include "common/fg_types.h"
#include "engines/ngx/ngx_session.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace fg {
struct Config;
}

struct ID3D12Resource;

namespace vdlssg {

class Gpu;

using fg::ColorFormat;
using fg::PlaneSink;
using fg::PlaneView;

// Takes a reference on the process-wide NGX core and loads the DLSS runtime from proxyDir. Returns
// false with a message in `error` when the runtime is missing or NGX refuses to initialise.
void* srInitNgx(ID3D12Device* device, const std::wstring& proxyDir, bool log, std::string& error);
// Drops the reference; the last one shuts NGX down. The proxy itself is left loaded, like the frame
// generator does, because unloading it while NGX may still hold pointers is unsafe.
void srShutdownNgx(void* lease);
bool srNgxReady();

// The device NGX is bound to in this process (null before the first srInitNgx). The frame generator
// publishes its own as soon as it exists, so a super resolution session created afterwards can share
// it instead of making a second device: NGX's CUDA kernel chains are per device, and a second one in
// the same process made every SR evaluate fail with NvAPI_D3D12_LaunchCuKernelChain status -1.
void srPublishDevice(ID3D12Device* device);
ID3D12Device* srSharedDevice();
// True while an SR session exists (including an idle one kept across filters). The mfg Vulkan
// channel refuses to start while this is set, and the SR session refuses to start while that
// channel is active.
bool srHasLiveSession();

class SrSession {
  // Process-wide, reference counted and keyed on the source size, the target size and the pixel
  // layout: those fix the texture family, so a second clip that disagrees is refused with a message
  // rather than silently reallocating the first clip's textures.
 public:
  static SrSession* acquire(const fg::Config& config, std::string& error);
  // A DLSS pass at exactly the input size, where the sharpness knob (not an upscale) is what the
  // call is for. Same session as acquire(): the feature and its textures are identical, only
  // sharpness is a per-call knob, so a live session is reused and the call is cheap.
  static SrSession* acquireDlaa(const fg::Config& config, float sharpness, std::string& error);

  // The [SuperResolution] preset this session was created with ('K' / 'M' / 'L', or 0 when the
  // session predates the preset handling). A caller compares it with the one it wants and rebuilds
  // when they differ, which is what makes sr_preset take effect on a filter rebuild.
  char srPreset() const;
  static void release(SrSession* session);
  // Drops the idle session and everything it holds (the device, the NGX lease, the feature). The
  // engine pack's [SuperResolution] preset is read by the proxy while it loads, so it cannot be
  // changed on a live feature: the caller calls this when the wanted preset differs from the live
  // session's, and the next acquire() rebuilds against the new ini value.
  static void reset();

  // One frame, entirely on the GPU: `src` and `mv` are already in the session's colour and motion
  // textures, or -- when `src.data[0]` is null -- they are the planes to upload. The upscaled
  // picture is left in the session's output texture, which is what the frame generator hands to NGX
  // as the next pass's input. `reset` drops the temporal history -- a seek or a scene cut -- and a
  // new streamId implies it.
  // `mvWidth`/`mvHeight` are the field's own geometry when it is coarser than the colour plane (the
  // half-size estimator output); 0 means "the size the colour planes were uploaded at".
  bool evaluate(const PlaneView& src, const PlaneView* mv, uint32_t mvWidth, uint32_t mvHeight,
                uint64_t streamId, bool reset, const ColorFormat& format, fg::GenerateResult& result,
                std::string& error);

  // CPU side of evaluate(): the last evaluated output into `out`. Kept separate because the frame
  // generator only pulls pixels when the host reads the frame, not while it interpolates.
  bool readback(const PlaneSink& out, uint64_t streamId, const ColorFormat& format,
                fg::GenerateResult& result, std::string& error);

  // The session's own device and textures. The frame generator works on the same device: its colour
  // texture is the size and format of this session's output, so an upscaled frame reaches it as one
  // texture copy instead of a trip through host memory.
  Gpu* gpu();

  // Host-side upload into this session's own input textures. Offered so a caller that already holds
  // a batch of frames (the frame generator's zero-copy bridge) can stage them while another pass is
  // in flight; evaluate() then runs with an empty `src`.
  bool upload(const PlaneView& src, const PlaneView* mv, uint32_t mvWidth, uint32_t mvHeight,
              const ColorFormat& format, std::string& error);

  uint64_t newStream();
  uint32_t inWidth() const;
  uint32_t inHeight() const;
  uint32_t outWidth() const;
  uint32_t outHeight() const;

  // True when this session runs on the device the frame generator published, so its textures are
  // shared: the engine can fill this session's input directly and read its output with no copy.
  bool sharesDevice() const;
  // The session's input and output textures, as resources the shared device can copy from and into.
  // The input gets the picture the engine's colour texture holds; the output receives the SR result.
  ID3D12Resource* inputTexture() const;
  ID3D12Resource* outputTexture() const;

  ~SrSession();

  // The session lives in a process-wide slot guarded by a mutex; a plain delete from a caller would
  // race with acquire() on another filter's thread, so destruction happens only under that mutex.
  static void operator delete(void* p);

 private:
  SrSession();
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace vdlssg
