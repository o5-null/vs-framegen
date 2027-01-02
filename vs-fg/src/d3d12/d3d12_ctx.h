#pragma once
// Minimal single-queue D3D12 host for one NGX frame-generation feature.
// Ported from spike/gpu.h (proven against NGX on an RTX 3080 through dlssg_for_sm86).
// Resource layout NGX accepts:
//   colour  R16G16B16A16_FLOAT (DLSS-G) or R10G10B10A2_UNORM (XeSS-FG), UAV capable
//   output  same format as colour, UAV capable
//   depth   R32_FLOAT
//   motion  R16G16_FLOAT (pixel displacement, because mvecScale = 1/size)
//
// XeSS-FG refuses a float back buffer outright (xefg_feature_refused), so the host takes the
// colour format from the caller and only fixes up the depth/motion textures.

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/fg_types.h"
#include "engines/ngx/ngx_session.h"  // SrTarget + the shared upload/readback helpers

#if defined(_M_AVX2) || defined(__AVX2__)
#include <immintrin.h>
#endif

namespace vdlssg {

using Microsoft::WRL::ComPtr;

struct GpuTimings {
  double uploadMs = 0;
  double evaluateMs = 0;
  double copyMs = 0;  // output texture -> readback buffer
  double totalMs = 0;
  bool valid = false;
};

// IEEE half conversion without DirectXMath, round-to-nearest ties-to-even (same as F16C
// _mm_cvtps_ph / _mm_cvtph_ps). Values fed to NGX are always in [0,1] plus small motion deltas,
// but the code handles the full float range including subnormals, overflow and NaN payloads so it
// matches the AVX2 paths bit for bit.
inline uint16_t floatToHalf(float value) {
  uint32_t bits;
  std::memcpy(&bits, &value, sizeof(bits));
  const uint32_t sign = (bits >> 16) & 0x8000u;
  const uint32_t expField = (bits >> 23) & 0xffu;
  int32_t exponent = int32_t(expField) - 127 + 15;
  const uint32_t mantissa = bits & 0x7fffffu;
  if (expField == 0xffu) {
    if (mantissa == 0) return uint16_t(sign | 0x7c00u);  // inf
    return uint16_t(sign | 0x7e00u | (mantissa >> 13));  // quiet NaN, top payload bits kept
  }
  if (exponent >= 0x1f) return uint16_t(sign | 0x7c00u);  // finite overflow -> inf
  if (exponent <= 0) {
    if (exponent < -10) return uint16_t(sign);  // underflows to signed zero
    const uint32_t m = mantissa | 0x800000u;
    const uint32_t shift = uint32_t(14 - exponent);
    uint32_t half = m >> shift;
    const uint32_t rem = m & ((1u << shift) - 1u);
    const uint32_t halfway = 1u << (shift - 1);
    if (rem > halfway || (rem == halfway && (half & 1u))) ++half;
    return uint16_t(sign | half);
  }
  uint32_t half = mantissa >> 13;
  const uint32_t rem = mantissa & 0x1fffu;
  if (rem > 0x1000u || (rem == 0x1000u && (half & 1u))) {
    if (++half == 0x400u) {  // mantissa overflow
      half = 0;
      if (++exponent >= 0x1f) return uint16_t(sign | 0x7c00u);
    }
  }
  return uint16_t(sign | (uint32_t(exponent) << 10) | half);
}

inline float halfToFloat(uint16_t half) {
  const uint32_t sign = (half & 0x8000u) << 16;
  uint32_t exponent = (half >> 10) & 0x1fu;
  uint32_t mantissa = half & 0x3ffu;
  uint32_t bits;
  if (exponent == 0) {
    if (mantissa == 0) {
      bits = sign;
    } else {  // subnormal
      exponent = 127 - 15 + 1;
      while ((mantissa & 0x400u) == 0) {
        mantissa <<= 1;
        --exponent;
      }
      mantissa &= 0x3ffu;
      bits = sign | (exponent << 23) | (mantissa << 13);
    }
  } else if (exponent == 0x1f) {
    // Inf keeps a zero mantissa; NaN becomes a quiet float NaN like _mm_cvtph_ps.
    bits = (mantissa == 0) ? (sign | 0x7f800000u)
                           : (sign | 0x7fc00000u | (mantissa << 13));
  } else {
    bits = sign | ((exponent - 15 + 127) << 23) | (mantissa << 13);
  }
  float value;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

// The scalar _cvtss_sh/_cvtsh_ss intrinsics are the ones MSVC hides under /arch:AVX2, but the
// vector forms below are declared for plain AVX2 and convert eight samples per instruction. Keep
// the scalar software path as the fallback for builds without AVX2.
inline uint16_t floatToHalfFast(float value) {
#if defined(_M_AVX2) || defined(__AVX2__)
  const __m128 in = _mm_set_ss(value);
  return uint16_t(_mm_extract_epi16(_mm_cvtps_ph(in, _MM_FROUND_TO_NEAREST_INT), 0));
#else
  return floatToHalf(value);
#endif
}

inline float halfToFloatFast(uint16_t half) {
#if defined(_M_AVX2) || defined(__AVX2__)
  const __m128i in = _mm_cvtsi32_si128(int(half));
  return _mm_cvtss_f32(_mm_cvtph_ps(in));
#else
  return halfToFloat(half);
#endif
}

#if defined(_M_AVX2) || defined(__AVX2__)
// Eight halfs -> eight floats. Used by the row loops, which load 2 or 4 pixels at a time.
inline __m256 half8ToFloat8(const uint16_t* src) {
  return _mm256_cvtph_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(src)));
}

inline void float8ToHalf8(const float* src, uint16_t* dst) {
  _mm_storeu_si128(reinterpret_cast<__m128i*>(dst),
                   _mm256_cvtps_ph(_mm256_loadu_ps(src),
                                   _MM_FROUND_TO_NEAREST_INT));
}
#endif

class Gpu {
 public:
  ~Gpu();
  bool init(IDXGIAdapter1* adapter, uint32_t width, uint32_t height, uint32_t motionWidth,
            uint32_t motionHeight, DXGI_FORMAT colorFormat, std::string& error,
            D3D12_COMMAND_LIST_TYPE listType = D3D12_COMMAND_LIST_TYPE_DIRECT);
  // Second Gpu on a device that is already up (the super resolution session borrows the frame
  // generator's, because NGX binds its CUDA kernel chains to one device per process). Only the
  // device is shared: this Gpu gets its own allocator, command list and fence, so the two sessions
  // still submit independently. `adapter` and `colorFormat` are ignored in this form.
  bool initShared(ID3D12Device* device, uint32_t width, uint32_t height, uint32_t motionWidth,
                  uint32_t motionHeight, DXGI_FORMAT colorFormat, std::string& error,
                  D3D12_COMMAND_LIST_TYPE listType = D3D12_COMMAND_LIST_TYPE_DIRECT);

  DXGI_FORMAT colorFormat() const { return colorFormat_; }
  // Colour texture bits per sample (8, 10 or 16), which decides how many bytes of a pixel carry R.
  uint32_t colorBits() const {
    switch (colorFormat_) {
      case DXGI_FORMAT_R8G8B8A8_UNORM:
      case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return 8;
      case DXGI_FORMAT_R10G10B10A2_UNORM: return 10;
      default: return 16;
    }
  }
  // ABI 5 quiet: drop the per-open shared-texture diagnostics.
  void setQuiet(bool q) { quiet = q; }
  ID3D12Device* device() const { return device_.Get(); }
  ID3D12GraphicsCommandList* list() const { return list_.Get(); }
  // Exposed so the optional NVOF stage can synchronise its own queue against the session queue.
  ID3D12CommandQueue* queue() const { return queue_.Get(); }
  ID3D12Fence* fence() const { return fence_.Get(); }
  uint64_t fenceValue() const { return fenceValue_; }

  ID3D12Resource* colorTexture() const { return color_.Get(); }
  ID3D12Resource* outputTexture() const { return output_.Get(); }
  // Official multi-frame batch: output UAV for generated frame `index` (0-based). Null when index
  // is past the currently allocated array; ensureMultiOutput() must be called first.
  ID3D12Resource* multiOutputTexture(uint32_t index) const {
    return index < multiOutputs_.size() ? multiOutputs_[index].Get() : nullptr;
  }
  // A second colour-sized UAV target. DLSS-G wants pOutputRealFrame every evaluation: the runtime
  // writes the real frame it just took in there, and the ANR pack uses that slot to advance its real
  // frame queue. Leaving it null made the pack return the previous pair's interpolation.
  ID3D12Resource* realTexture() const { return real_.Get(); }
  ID3D12Resource* depthTexture() const { return depth_.Get(); }
  ID3D12Resource* motionTexture() const { return motion_.Get(); }

  uint32_t colorRowPitch() const { return colorFootprint_.Footprint.RowPitch; }
  uint32_t depthRowPitch() const { return depthFootprint_.Footprint.RowPitch; }
  uint32_t motionRowPitch() const { return motionFootprint_.Footprint.RowPitch; }
  uint32_t motionWidth() const { return motionWidth_; }
  uint32_t motionHeight() const { return motionHeight_; }

  uint8_t* mapColor(std::string& error);
  void unmapColor();
  uint8_t* mapDepth(std::string& error);
  void unmapDepth();
  uint8_t* mapMotion(std::string& error);
  void unmapMotion();

  bool begin(std::string& error);
  // ---- CPU pass ring -------------------------------------------------------------------------
  // Two recording slots (allocator + command list + query readback + readback targets + upload
  // staging) so a pass can be submitted without waiting for it, and the host can unpack the
  // previous pass's readback while the GPU runs the next one. Slot 0 is the synchronous default:
  // begin()/endAndWait() keep their old shape and wait as before.
  static constexpr uint32_t kRingSlots = 2;
  bool beginSlot(uint32_t slot, std::string& error);
  bool submit(std::string& error);
  bool waitSlot(uint32_t slot, std::string& error);
  void resolveSlot(uint32_t slot);
  const GpuTimings& slotTimings(uint32_t slot) const { return ring_[slot].timings; }
  void drain();
  // copyMotion = true re-uploads the motion texture from the mapped upload buffer, which is what
  // a caller-supplied motion field needs; without it the texture keeps the constant zero field
  // copied once at init (two megabytes of traffic per pass that a constant field never needs).
  // The colour texture is not touched here: see recordUploadColor.
  void recordPreEvaluate(bool copyColor = true, bool copyMotion = false);
  // XeSS-FG provider (MFGUnlocker) input-state hand-off: the provider assumes Depth/MVecs are in
  // COPY_DEST (it transitions them to COPY_SOURCE and back itself), while this host leaves them
  // in NON_PIXEL_SHADER_RESOURCE. Record right before a XeMfg evaluate.
  void recordXeMfgInputs();
  // Upload the mapped colour buffer into the colour texture. Every frame goes through this, whether
  // it arrived from the host or from a super resolution pass; recording it separately keeps the copy
  // inside the caller's own timing bracket and lets the SR pass own the colour texture's state.
  void recordUploadColor();
  // Call right after EvaluateFeature so the GPU work it queued is bracketed even on passes that
  // do not read the result back.
  void recordEvaluated();
  // Orders a compute writer of `texture` (an upload copy, a resample dispatch) before the runtime's
  // own dispatches: the runtime binds it as an input right after, and the engine's queues are not
  // ordered against the host's recording.
  void recordUavBarrier(ID3D12Resource* texture);
  void recordPostEvaluate();
  bool endAndWait(std::string& error);

  // DLSS-G may refuse to interpolate (scene cut, runtime suppression). It reports that through a
  // 4-byte UAV output that the host resets before every evaluation.
  ID3D12Resource* disableTexture() const { return disable_.Get(); }
  void recordDisableReset();
  void recordDisableReadback();
  // Read the suppression flag of the last waited slot, or of `slot` when given (the resident path
  // waits for the pass it reads this from itself, since its passes are not all waited).
  bool readDisable(std::string& error, int slot = -1);  // true when interpolation was suppressed

  const uint8_t* mapReadback(std::string& error);
  void unmapReadback();

  // ---- Official multi-frame host shape -------------------------------------------------------
  // ANR's own replay host drives one EvaluateFeature per generated frame, back-to-back in a SINGLE
  // command list, each writing a DIFFERENT output UAV, then copies all outputs into one segmented
  // readback and submits once. Our legacy path evaluates once per slot in its own submit+wait,
  // which breaks the pack's state machine for count>1 (see docs/anr-multi-frame-diagnosis-2026-12-01.md).
  // These helpers implement that batch shape. Only the RGB (non-YUV) path uses it for now.
  // Ensure `count` colour-sized output textures and one readback buffer segmented into `count`
  // slots exist. Idempotent: grows capacity, never shrinks. Returns the segment stride in bytes.
  uint32_t ensureMultiOutput(uint32_t count, std::string& error);
  uint32_t multiReadbackStride() const { return multiReadbackStride_; }
  // Start-of-batch: global UAV barrier + constant field upload + transition all output UAVs and
  // the real-frame UAV into UAV usage, mirroring recordPreEvaluate but for the whole array.
  // `copyMotion` re-copies a caller-supplied motion field (changed every pair) like the legacy path.
  void recordMultiPreEvaluate(uint32_t count, bool copyMotion = false);
  // End-of-batch: copy each output UAV into segment i of the segmented readback buffer, then
  // transition them back to NON_PIXEL_SHADER_RESOURCE. One submit follows in endAndWait.
  void recordMultiPostEvaluate(uint32_t count);
  const uint8_t* mapMultiReadback(std::string& error);
  void unmapMultiReadback();

  // Diagnostic: copy the runtime's colour output into the readback buffer so the host can hash it
  // and tell "the runtime returns the same frame" apart from "our conversion loses it".
  void recordOutputProbe();
  // Diagnostic: same, for the engine's colour texture (the picture uploadColor produced). Only
  // active when VDLSSG_COLOR_PROBE names an output directory; readColorProbe writes the frame.
  void recordColorProbe();
  void readColorProbe();

  // ---- GPU-resident hand-off ------------------------------------------------------------------
  // Strategy (b): the engine's textures stay private to this Gpu, and CUDA only ever sees five
  // committed buffers that both APIs can open. Per pass:
  //   [shared colour buffer] --CopyBufferToTexture--> colour texture
  //   [shared motion buffer] --CopyBufferToTexture--> motion texture
  //   EvaluateFeature -> output texture --CopyTextureToBuffer--> [shared output buffer]
  // Slots: 0/1 colour (R10G10B10A2), 2/3 motion (R16G16_FLOAT), 4 the engine's output in the colour
  // format. A pair therefore needs no D3D11 textures and no readback staging buffer at all.
  struct ResidentBuffer {
    ComPtr<ID3D12Resource> resource;
    void* handle = nullptr;  // NT share handle, imported by CUDA (owned by the resource)
    uint32_t pitch = 0;      // bytes per row, 256-byte aligned for the placed footprint
    uint64_t bytes = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0, height = 0;
  };
  bool enableResident(std::string& error);
  bool residentReady() const { return residentReady_; }
  // 拆掉常驻槽位（enableResident 失败回滚与析构共用）。
  void releaseResident(bool cudaImports);
  const ResidentBuffer& resident(int slot) const { return resident_[slot]; }
  // The fence the CUDA side waits on and signals: exported once as an NT handle, so the plugin's
  // kernels and this queue order against each other without either API touching the other's
  // resources.
  ID3D12Fence* residentFence() const { return residentFence_.Get(); }
  void* residentFenceHandle() const { return residentFenceHandle_; }
  // Recorded first in a resident pass: the queue must not read a shared buffer before the kernels
  // that wrote it finished, and `cudaValue` is the value the CUDA stream signalled.
  void recordResidentWait(uint64_t cudaValue);
  // buffer -> texture, for one colour slot (0/1) or one motion slot (2/3).
  void recordResidentColorCopyIn(int slot);
  void recordResidentMotionCopyIn(int slot);
  // output texture -> shared output buffer, then signals the fence at `cudaValue`.
  void recordResidentCopyOut(uint64_t cudaValue);

  // Fused RGBA16F -> planar 4:2:0 readback. The runtime's colour texture is 16.6 MB at 1080p, and
  // copying all of it over PCIe costs ~2.5 ms per generated frame; this compute pass writes packed
  // luma/chroma instead, then copies that. At 10-bit each sample keeps a 16-bit lane (6.2 MB at
  // 1080p); at 8-bit four luma samples / two chroma samples share one uint (3.1 MB). Only 4:2:0
  // with a half-float colour texture qualifies (DLSS-G); other engines keep the old path.
  bool enableYuv420(const fg::ColorFormat& format, std::string& error);
  bool yuv420Enabled() const { return yuvPso_ != nullptr; }
  // Packed readback bit depth: 8 for the compact layout, 10 for the P010-style layout.
  int yuvBits() const { return yuvBits_; }
  // Refresh the matrix/range constants from a frame's properties. The packed layout (and therefore
  // the shader) is fixed for the session; only the colour encoding can change per pair.
  void setYuvColor(const fg::ColorFormat& format);
  const uint8_t* mapYuvReadback(std::string& error);
  void unmapYuvReadback();
  uint64_t yuv420Bytes() const { return yuvReadbackBytes_; }

  // CPU->GPU colour conversion: the caller's planar YUV is copied into one buffer as raw samples
  // [Y | U | V] and kYuvBufferToRgbShader converts it into the colour texture on the GPU, in the
  // same pass that copies it. Built lazily by enableGpuYuvUpload; the per-frame matrix/range/
  // transfer constants come with uploadColor (recordUploadColor dispatches the convert).
  bool enableGpuYuvUpload(const fg::ColorFormat& format, std::string& error);
  bool gpuYuvUploadEnabled() const { return yuvInPso_ != nullptr; }
  // The mapped staging stage. Filled by UploadColorImpl with the plane bytes, then unmapYuvIn.
  uint8_t* mapYuvIn(std::string& error);
  void unmapYuvIn();
  uint64_t yuvInBytes() const { return yuvInBytes_; }
  void recordGpuYuvUpload(const fg::ColorFormat& format);
  // Whether the last uploadColor left YUV samples to convert (recordUploadColor consumes it).
  bool gpuYuvUploadPending() const { return yuvInPending_; }
  // Stash the frame's colour encoding so recordUploadColor can dispatch the conversion with the
  // right matrix/range/transfer constants, and mark the staging buffer as waiting.
  void markGpuYuvUpload(const fg::ColorFormat& format) {
    yuvInFormat_ = format;
    yuvInPending_ = true;
  }

  // Zero-copy bridge path: D3D11 shared NV12/P010 in, D3D11 shared RGBA8 out. The D3D12 side only
  // opens the handles; the owning D3D11 device keeps the textures alive. Input is converted to the
  // session's RGBA16F colour texture before evaluation, output after.
  bool enableSharedTextures(const fg::ColorFormat& format, std::string& error);
  void setSharedColor(const fg::ColorFormat& format);
  bool openSharedInput(void* handle, int slot, std::string& error);
  bool openSharedOutput(void* handle, std::string& error);
  // Copy the shared input into every shared output (duplicate pair), recorded on the open list.
  bool copySharedInputToOutputs(void* in, const std::vector<void*>& outs, std::string& error);
  void recordConvertInput(int slot);
  void recordConvertOutput();
  // P010/NV12 luma -> R8_UNORM for NVOF. dst is left in COMMON, which is what NVOF expects.
  void recordLuma(int slot, ID3D12Resource* dst);
  // 光流前端的第二种亮度来源：引擎只拿到 RGB（ANR 从 mpv/VapourSynth 拿的就是 RGBS），没有可读的 YUV
  // 平面，所以这里把帧纹理自己转成 R8_UNORM 亮度写进 NVOF 的输入纹理。纹理与 PSO 按会话惰性创建，
  // 只有确实要估算运动（ANR 且宿主没给 mv）的会话才付出这份资源。
  bool enableLumaFromColor(std::string& error);
  bool lumaFromColorEnabled() const { return lumaFromColorPso_ != nullptr; }
  // 记录一次 colour -> dst 的亮度转换，dst 留在 COMMON（NVOF 的输入状态）。
  void recordLumaFromColor(ID3D12Resource* dst);
  // COMMON -> COMMON 的整资源拷贝，用于把这一帧的亮度滚进下一帧的历史槽。
  void recordCopyCommon(ID3D12Resource* dst, ID3D12Resource* src);
  // Mean |luma difference| between the two shared inputs, reduced into a 16x16 tile texture.
  // Must be recorded before the passes and read with readCut() after endAndWait().
  void recordLumaDiff();
  bool readCut(double& mean, std::string& error, double* maxTile = nullptr);
  bool sharedTexturesEnabled() const { return shareInPso_ != nullptr; }
  // 释放所有从宿主 D3D11 共享句柄打开的 D3D12 资源（输入/输出缓存与包装纹理）。
  // 宿主销毁 D3D11 设备后再让这些引用存活，proxy 后端在卸载时会访问已释放的共享资源而崩溃，
  // 所以滤镜销毁桥时必须先调用这里，而不是等驱动回收。
  void dropSharedResources();

  void setProfiling(bool on) { profiling_ = on; }
  const GpuTimings& timings() const { return timings_; }

  // Super resolution targets. They are allocated at init, next to the frame-sized family, because
  // an SR pass needs all four of its textures inside the same recording as everything else:
  //   srIn_    colour at the SR input size, uploaded from the caller's frames
  //   srDepth_ / srMotion_  SR depth and motion, same size as srIn_
  //   srOut_   colour at the SR output size, read back by the host
  // The input side reuses the Gpu plane helpers (they are format-agnostic), so a host uploads with
  // uploadColor/uploadDepth/uploadMotion and converts the result with a Resample, exactly as it does
  // for the engine's own inputs. Without superResolution() none of this is allocated.
  bool enableSuperResolution(uint32_t inWidth, uint32_t inHeight, uint32_t outWidth,
                             uint32_t outHeight, std::string& error);
  bool superResolution() const { return srIn_ != nullptr; }
  uint32_t srInWidth() const { return srInWidth_; }
  uint32_t srInHeight() const { return srInHeight_; }
  uint32_t srOutWidth() const { return srOutWidth_; }
  uint32_t srOutHeight() const { return srOutHeight_; }
  uint32_t srInRowPitch() const { return srInFootprint_.Footprint.RowPitch; }
  uint32_t srOutRowPitch() const { return srOutFootprint_.Footprint.RowPitch; }
  uint32_t srDepthRowPitch() const { return srDepthFootprint_.Footprint.RowPitch; }
  uint32_t srMotionRowPitch() const { return srMotionFootprint_.Footprint.RowPitch; }
  ID3D12Resource* srInTexture() const { return srIn_.Get(); }
  ID3D12Resource* srOutTexture() const { return srOut_.Get(); }
  ID3D12Resource* srDepthTexture() const { return srDepth_.Get(); }
  ID3D12Resource* srMotionTexture() const { return srMotion_.Get(); }
  // Diagnostics: the state each SR input is expected to be left in before an evaluate.
  D3D12_RESOURCE_STATES srInState() const { return srInState_; }
  D3D12_RESOURCE_STATES srOutState() const { return srOutState_; }
  D3D12_RESOURCE_STATES srDepthState() const { return srDepthState_; }
  D3D12_RESOURCE_STATES srMotionState() const { return srMotionState_; }
  // Bring the SR colour texture into a state the runtime can sample (COMMON) or write
  // (UNORDERED_ACCESS). Recorded, so it needs an open pass.
  void srTransitionIn(D3D12_RESOURCE_STATES after) { transition(srIn_.Get(), srInState_, after); }
  void srTransitionOut(D3D12_RESOURCE_STATES after) {
    transition(srOut_.Get(), srOutState_, after);
  }
  // Same for the two constant inputs: unlike the frame-sized pair these are filled once here,
  // because the SR texture set exists only for engines that asked for it.
  void recordSrConstantInputs();
  // Fill the SR depth/motion textures from the upload buffers the caller mapped with
  // mapSrDepth/mapSrMotion. The constants above are the fallback for hosts that have neither.
  bool srConstantInputsNeeded() const { return !srConstantInputsCopied_; }
  uint8_t* mapSrDepth(std::string& error);
  void unmapSrDepth();
  uint8_t* mapSrMotion(std::string& error);
  void unmapSrMotion();
  // Copy the mapped upload buffers into the SR depth/motion textures. Only meaningful after a
  // mapSrDepth/mapSrMotion pair wrote them.
  void recordSrInputsFromUploads();
  // Hand the engine's frame-sized colour texture to SR as its input. `slot` 0/1 is the SR plane
  // cache for this size; the copy is bounds-checked, so a source larger than the SR input is
  // cropped to the top-left corner rather than read out of bounds.
  void recordSrInputFromColor();
  // SR output -> the frame-sized colour texture, so the rest of a pass (the engine) reads the
  // upscaled frame from the usual place.
  void recordSrOutputToColor();
  uint8_t* mapSrIn(std::string& error);
  void unmapSrIn();
  const uint8_t* mapSrReadback(std::string& error);
  void unmapSrReadback();
  // Copy the SR output texture into its readback buffer (the host wants the frame on the CPU).
  void recordSrOutputProbe();
  // The readback attached to the SR output. Without super resolution on the Gpu they are the
  // frame-sized pair, so a host may call them unconditionally.
  uint32_t outputRowPitch() const { return srOut_ ? srOutRowPitch() : colorRowPitch(); }
  uint64_t outputReadbackBytes() const {
    return srOut_ ? srReadbackBytes_ : uint64_t(colorUploadBytes_);
  }
  const uint8_t* mapOutputReadback(std::string& error);
  void unmapOutputReadback();
  // Colour texture the rest of a pass reads: the SR output when it exists, else the engine's.
  ID3D12Resource* passColorTexture() const { return srOut_ ? srOut_.Get() : color_.Get(); }
  // Same, for writing a frame back into the session's colour texture. When the SR family exists
  // this goes through srIn_ (the only colour texture that is also a copy destination) and then a
  // bilinear resample into srOut_, so a frame is never silently cropped to the source size.
  void recordColorToPassColor();
  // Bridge side of super resolution, both only meaningful while the GPU has an SR output texture:
  // the picture the bridge just converted moves into the SR input, and the SR result moves back so
  // the engine pass that follows reads an upscaled colour texture.
  void recordSrInputToColor();
  void recordSrResultToColor();
  // Same-device hand-off: point this GPU's colour texture slot at a texture it does not own (the SR
  // session's output). No copy and no allocation happen; the borrowed pointer must outlive the use.
  void borrowSrOutput(ID3D12Resource* texture);
  // The SR family's own textures, for a caller that runs the engine and the SR session on one
  // device and hands pictures between them without a host round trip.
  ID3D12Resource* srInputTexture() const { return srIn_.Get(); }
  ID3D12Resource* srOutputTexture() const { return srOut_.Get(); }

  // Convert the frame-sized colour texture between sizes with a bilinear resample. Used when a
  // path needs a frame at a size other than the one the texture family was built for.
  bool enableResample(std::string& error);
  // src is any texture with an SRV; dst any texture with a UAV. Both sizes are given explicitly
  // because the textures may be any size in the family (and the SR set has its own two).
  void recordResample(ID3D12Resource* src, D3D12_RESOURCE_STATES& srcState, uint32_t srcWidth,
                      uint32_t srcHeight, ID3D12Resource* dst, D3D12_RESOURCE_STATES& dstState,
                      uint32_t dstWidth, uint32_t dstHeight);

 private:
  bool createDevice(IDXGIAdapter1* adapter, std::string& error);
  // Everything after the device exists: queue/allocator/list/fence, timing, then the textures.
  // Both init() forms end here.
  bool initAfterDevice(D3D12_COMMAND_LIST_TYPE listType, std::string& error);
  bool createResources(std::string& error);
  bool createDisable(std::string& error);
  bool createSharePipelines(std::string& error);
  bool createResample(std::string& error);
  // One SR plane from a shared default heap, created in COMMON (see the comment at the callers).
  bool srCreateTexture(const D3D12_RESOURCE_DESC& desc, const char* label,
                       ComPtr<ID3D12Resource>& out, std::string& error);
  void recordYuv420Convert();
  bool createUpload(const D3D12_RESOURCE_DESC& desc, ComPtr<ID3D12Resource>& buffer,
                    D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint, uint64_t& bytes,
                    const char* label, std::string& error);
  void copyUploadToTexture(ID3D12Resource* upload, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp,
                           ID3D12Resource* texture, D3D12_RESOURCE_STATES& tracked);
  void transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES& tracked,
                  D3D12_RESOURCE_STATES after);
  void mark(uint32_t index);
  void resolveTimings(uint32_t slot);

  struct RingSlot {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Resource> queryReadback;
    uint64_t fenceValue = 0;
    uint32_t marks = 0;
    GpuTimings timings{};
  };
  RingSlot ring_[kRingSlots];
  uint32_t activeSlot_ = 0;    // ring slot being recorded; list_ points at its list
  uint32_t readbackSlot_ = 0;  // ring slot whose readback targets map*() read
  // Upload staging ring: mapColor/mapMotion fill the next stage, recordUploadColor /
  // recordPreEvaluate copy the stage that was last filled.
  uint32_t colorStage_ = 1, mappedColorStage_ = 0;
  uint32_t motionStage_ = 1, mappedMotionStage_ = 0;

  ComPtr<ID3D12Device> device_;
  ComPtr<ID3D12CommandQueue> queue_;
  ComPtr<ID3D12GraphicsCommandList> list_;
  ComPtr<ID3D12Fence> fence_;
  HANDLE fenceEvent_ = nullptr;
  uint64_t fenceValue_ = 0;

  ComPtr<ID3D12QueryHeap> queryHeap_;
  uint64_t timestampFrequency_ = 0;

  ComPtr<ID3D12Resource> color_, output_, real_, depth_, motion_;
  ComPtr<ID3D12Resource> colorUpload_[kRingSlots], depthUpload_, motionUpload_[kRingSlots];
  ComPtr<ID3D12Resource> readback_[kRingSlots];
  // Diagnostic copy of color_ (only allocated when VDLSSG_COLOR_PROBE is set); one frame per call.
  ComPtr<ID3D12Resource> colorProbe_;
  uint32_t colorProbeCount_ = 0;
  ComPtr<ID3D12Resource> disable_, disableUpload_;
  ComPtr<ID3D12Resource> disableReadback_[kRingSlots];
  // Official multi-frame batch shape: one output UAV per generated frame and one segmented
  // readback buffer. Grown lazily by ensureMultiOutput(); unused on the legacy single-slot path.
  std::vector<ComPtr<ID3D12Resource>> multiOutputs_;
  std::vector<D3D12_RESOURCE_STATES> multiOutputStates_;
  ComPtr<ID3D12Resource> multiReadback_;
  uint32_t multiReadbackStride_ = 0;
  // Fused YUV readback path (see enableYuv420). One buffer pair and descriptor heap per ring slot.
  ComPtr<ID3D12Resource> yuv_[kRingSlots], yuvReadback_[kRingSlots];
  ComPtr<ID3D12DescriptorHeap> yuvHeap_[kRingSlots];
  ComPtr<ID3D12RootSignature> yuvRoot_;
  ComPtr<ID3D12PipelineState> yuvPso_;
  uint64_t yuvReadbackBytes_ = 0;
  int yuvBits_ = 0;  // 8 = compact four-samples-per-uint layout, 10 = 16-bit lanes
  uint32_t yuvChromaWidth_ = 0, yuvChromaHeight_ = 0;
  D3D12_RESOURCE_STATES yuvState_ = D3D12_RESOURCE_STATE_COMMON;
  struct YuvParams {
    uint32_t width, height, chromaWidth, chromaHeight;
    float kr, kg, kb;
    float lumaOffset, lumaScale, chromaOffset, chromaScale, maxValue;
    uint32_t transfer;  // H.273 transfer_characteristics; 16 = PQ, 18 = HLG
  } yuvParams_{};
  // GPU-side YUV upload (see enableGpuYuvUpload): the staging buffer ring holds raw Y|U|V
  // samples, a descriptor heap binds it as a ByteAddressBuffer and the colour texture as the UAV.
  ComPtr<ID3D12Resource> yuvIn_[kRingSlots];
  ComPtr<ID3D12DescriptorHeap> yuvInHeap_;
  ComPtr<ID3D12RootSignature> yuvInRoot_;
  ComPtr<ID3D12PipelineState> yuvInPso_;
  uint64_t yuvInBytes_ = 0;
  uint32_t yuvInStage_ = 1, mappedYuvInStage_ = 0;
  bool yuvInPending_ = false;
  // What uploadColor was told about the pending frame's colour encoding.
  fg::ColorFormat yuvInFormat_{};
  // Shared-texture bridge (see enableSharedTextures).
  ComPtr<ID3D12Resource> shareIn_[2], shareOut_;
  // D3D12 OpenSharedHandle is expensive; the D3D11 side keeps these handles
  // alive for the whole session, so one D3D12 resource per handle is enough.
  std::unordered_map<void*, ComPtr<ID3D12Resource>> shareInputCache_;
  std::unordered_map<void*, ComPtr<ID3D12Resource>> shareOutputCache_;
  D3D12_RESOURCE_STATES shareInState_[2] = {D3D12_RESOURCE_STATE_COMMON,
                                            D3D12_RESOURCE_STATE_COMMON};
  D3D12_RESOURCE_STATES shareOutState_ = D3D12_RESOURCE_STATE_COMMON;
  // 实验用：转换结果先写本地纹理再 CopyResource 到共享纹理。
  ComPtr<ID3D12Resource> outLocal_;
  D3D12_RESOURCE_STATES outLocalState_ = D3D12_RESOURCE_STATE_COMMON;
  ComPtr<ID3D12DescriptorHeap> shareHeap_;
  ComPtr<ID3D12RootSignature> shareRoot_;
  ComPtr<ID3D12PipelineState> shareInPso_, shareOutPso_, shareLumaPso_;
  // RGB -> R8 亮度（见 enableLumaFromColor）。独立于共享纹理桥，ANR 的普通 RGB 会话也会建这一套。
  ComPtr<ID3D12DescriptorHeap> lumaFromColorHeap_;
  ComPtr<ID3D12RootSignature> lumaFromColorRoot_;
  ComPtr<ID3D12PipelineState> lumaFromColorPso_;
  // 直出 YCbCr：共享输出是 NV12/P010 时，compute 自己写两个平面。GPU 的视频处理器
  // 在这台机器上不会把 BT.2020 的 YCbCr 正确编码（忽略 studio 范围、中性色度偏移），
  // 所以引擎直接产出成品平面，mpv 侧只做一次 CopySubresourceRegion。
  ComPtr<ID3D12RootSignature> shareYuvRoot_;
  ComPtr<ID3D12PipelineState> shareOutYuvPso_;
  ComPtr<ID3D12Resource> yuvOutY_, yuvOutUV_;
  D3D12_RESOURCE_STATES yuvOutYState_ = D3D12_RESOURCE_STATE_COMMON;
  D3D12_RESOURCE_STATES yuvOutUVState_ = D3D12_RESOURCE_STATE_COMMON;
  bool shareOutIsYuv_ = false;
  // ABI 5 quiet: suppress the per-open shared-texture diagnostics below.
  bool quiet = false;
  int shareBits_ = 0;
  // 切镜检测：把两帧输入的亮度差按 16x16 块归约，主机侧取均值。跨镜头的一对会明显高于阈值，
  // 此时调用方跳过该对的生成帧（否则会插出两张不同镜头混合的画面）。
  ComPtr<ID3D12PipelineState> shareCutPso_;
  ComPtr<ID3D12Resource> diffTex_, diffReadback_;
  D3D12_RESOURCE_STATES diffState_ = D3D12_RESOURCE_STATE_COMMON;
  struct ShareParams {
    uint32_t width, height, chromaWidth, chromaHeight;
    float lumaOffset, lumaScale, chromaOffset, chromaScale;
    float kr, kg, kb, maxValue;
    uint32_t transfer;  // H.273 transfer_characteristics; 16 = PQ, 18 = HLG, else code values
  } shareParams_{};

  D3D12_PLACED_SUBRESOURCE_FOOTPRINT colorFootprint_{};
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT depthFootprint_{};
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT motionFootprint_{};
  uint64_t colorUploadBytes_ = 0, depthUploadBytes_ = 0, motionUploadBytes_ = 0;

  // Super resolution texture set (see enableSuperResolution). Empty unless the session asked for
  // SR; srInWidth_ stays 0 then, and every sr*() entry point must not be called.
  ComPtr<ID3D12Resource> srIn_, srOut_, srDepth_, srMotion_;
  ComPtr<ID3D12Resource> srInUpload_, srDepthUpload_, srMotionUpload_, srReadback_;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT srInFootprint_{}, srOutFootprint_{}, srDepthFootprint_{},
      srMotionFootprint_{};
  uint64_t srInUploadBytes_ = 0, srDepthUploadBytes_ = 0, srMotionUploadBytes_ = 0,
           srReadbackBytes_ = 0;
  D3D12_RESOURCE_STATES srInState_ = D3D12_RESOURCE_STATE_COMMON;
  D3D12_RESOURCE_STATES srOutState_ = D3D12_RESOURCE_STATE_COMMON;
  // SR planes are SHARED heaps allocated in COMMON, and the pass structure never puts one back on
  // its way out; the state a pass left srIn_ in is recorded here and pushed onto the sample state
  // that the family then keeps for transfers. `recordedSrWrite_` is the unrecorded counterpart: the
  // state from the last copy into srIn_ that is still sitting in the command list, so the next
  // transition starts from what the queue will actually have rather than from memory in COMMON.
  D3D12_RESOURCE_STATES transferredSrIn_ = D3D12_RESOURCE_STATE_COMMON;
  D3D12_RESOURCE_STATES recordedSrWrite_ = D3D12_RESOURCE_STATE_COMMON;
  D3D12_RESOURCE_STATES srDepthState_ = D3D12_RESOURCE_STATE_COMMON;
  D3D12_RESOURCE_STATES srMotionState_ = D3D12_RESOURCE_STATE_COMMON;
  uint32_t srInWidth_ = 0, srInHeight_ = 0, srOutWidth_ = 0, srOutHeight_ = 0;
  // Bilinear resample, the one compute pass that changes the size of the frame family.
  ComPtr<ID3D12DescriptorHeap> resampleHeap_;
  ComPtr<ID3D12RootSignature> resampleRoot_;
  ComPtr<ID3D12PipelineState> resamplePso_;
  struct ResampleParams {
    uint32_t srcWidth, srcHeight, dstWidth, dstHeight;
  } resampleParams_{};
  D3D12_RESOURCE_STATES resampleSrcState_ = D3D12_RESOURCE_STATE_COMMON;
  D3D12_RESOURCE_STATES resampleDstState_ = D3D12_RESOURCE_STATE_COMMON;

  D3D12_RESOURCE_STATES colorState_ = D3D12_RESOURCE_STATE_COMMON;
  D3D12_RESOURCE_STATES outputState_ = D3D12_RESOURCE_STATE_COMMON;
  D3D12_RESOURCE_STATES realState_ = D3D12_RESOURCE_STATE_COMMON;
  D3D12_RESOURCE_STATES depthState_ = D3D12_RESOURCE_STATE_COMMON;
  D3D12_RESOURCE_STATES motionState_ = D3D12_RESOURCE_STATE_COMMON;
  D3D12_RESOURCE_STATES disableState_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

  bool listOpen_ = false;
  bool profiling_ = false;
  // Depth (constant 0.5) and motion (all zero) are filled once by fillConstantInputs; their
  // textures never change, so the copies run on the first pass only instead of every frame. They are
  // tracked separately: the GPU-resident hand-off overwrites the motion texture with a real field
  // while the depth plane is still the constant one.
  bool depthCopied_ = false;
  bool motionCopied_ = false;
  // Same for the SR depth/motion pair, which is separate: the first SR pass installs either the
  // caller's planes or the 0.5 / zero fallback, and later passes re-copy only a live motion plane.
  bool srConstantInputsCopied_ = false;
  // Shared buffers of the GPU-resident hand-off (see enableResident). Empty until it runs.
  ResidentBuffer resident_[5];
  bool residentReady_ = false;
  ComPtr<ID3D12Fence> residentFence_;
  void* residentFenceHandle_ = nullptr;
  bool residentFenceExported_ = false;
  // Value the current pass wants signalled on the resident fence once its command list finishes
  // copying the result out. Held at recording time and emitted by submit() after the list executes:
  // a D3D12 queue Signal from the recording path would land BEFORE the list's commands.
  uint64_t pendingResidentSignal_ = 0;
  // Fence value used only for the release drain; stays above anything the encoding signalled.
  uint64_t residentFenceValue_ = 1ull << 62;
  GpuTimings timings_{};
  DXGI_FORMAT colorFormat_ = DXGI_FORMAT_R16G16B16A16_FLOAT;
  uint32_t width_ = 0, height_ = 0;
  // The motion texture can be coarser than the frame (one vector per 2x2 block).
  uint32_t motionWidth_ = 0, motionHeight_ = 0;
};

}  // namespace vdlssg
