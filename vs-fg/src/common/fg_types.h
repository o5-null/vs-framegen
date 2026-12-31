// Types shared by the per-engine plugins and their sessions: the engine identity, the plugin's
// configuration, and the plane views the filter hands in and out.
//
// A session (NgxSession for DLSS-G / XeSS-FG, VfgSession for NVIDIA VFG, FsrSession for AMD FSR,
// AnrSession for Apex Neural Rendering, FlyHighSession for FlyHigh Engine) implements the same four
// calls (acquire, release, newStream, generate), so the filter code in frame_gen.cpp does not know
// which backend it drives.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace fg {

enum class Engine {
  Dlss,   // NVIDIA DLSS-G, RGBA16F, 2x..6x
  Xess,   // Intel XeSS-FG (model 15), R10G10B10A2, 2x..4x
  Vfg,    // NVIDIA Video Frame Generation (nvVFX), RGBA8, any t
  Fsr4,   // AMD FidelityFX FSR frame generation (ML, FSR SDK 2.x), RGBA16F
  Anr,    // Apex Neural Rendering frame generation, RGBA16F, 2x..6x
  FlyHigh,  // FlyHigh Engine (wgpu-based neural interpolation), RGBA8, 2x..8x
  Lsfg,     // Lossless Scaling LSFG 3.1 (Vulkan compute, shaders from lsfg-vk.dll), RGBA8, 2x..8x
};

inline const char* engineName(Engine engine) {
  switch (engine) {
    case Engine::Dlss:
      return "dlss";
    case Engine::Xess:
      return "xess";
    case Engine::Vfg:
      return "vfg";
    case Engine::Fsr4:
      return "fsr4";
    case Engine::Anr:
      return "anr";
    case Engine::FlyHigh:
      return "flyhigh";
    case Engine::Lsfg:
      return "lsfg";
  }
  return "unknown";
}

// Output frames per source frame (multi) the engine can serve.
inline int engineMaxMulti(Engine engine) {
  switch (engine) {
    case Engine::Dlss:
      return 6;  // MaxGeneratedFrames=5
    case Engine::Xess:
      return 4;  // stock XeSS-FG pack: MaxGeneratedFrames=3; xemfg lifts this to 6 (fg_create.cpp)
    case Engine::Vfg:
      // Single context/effect: bind a pair once, then FrameMultiplier = count+1 with
      // FrameIndex 1..count. The session keeps dst/done slots for count <= 7 (8x total).
      return 8;
    case Engine::Fsr4:
      return 2;  // the bridge generates one midpoint per frame pair (numGeneratedFrames is 1)
    case Engine::Anr:
      // nr_fg.ini declares max_generated=5, i.e. five generated frames per pair (6x output). The
      // earlier 2x-only cap came from zero-motion measurements made with a DLSS-style 1/w,1/h
      // MvecScale; ANR expects pixel-unit motion and normalises internally, so that combination
      // left the pack with almost no motion. The runtime still enforces MultiFrameCountMax from
      // the provider (anr_session.cpp), so an older pack cannot be forced past its own limit.
      return 6;
    case Engine::FlyHigh:
      // fh_session_mid(t) takes any phase and the pair stage is shared by every in-between of the
      // pair, so the same 7 in-betweens as VFG (8x output) fit without engine limits.
      return 8;
    case Engine::Lsfg:
      // One pre-pass per source pair and a main pass per timestamp, so any phase 1..7 works.
      return 8;
  }
  return 2;
}

// What the filter reads from its caller and writes back: planar float32 RGB (VapourSynth RGBS),
// or planar YUV in whatever bit depth and subsampling the source has. Keeping the caller's YUV
// avoids the two extra full-frame conversions a RGBS round trip costs (roughly 12 ms per source
// frame at 1080p with multi=3).
enum class ColorSpace { Rgb, Yuv };

struct ColorFormat {
  ColorSpace space = ColorSpace::Rgb;
  int bits = 32;      // sample bits: 32 for RGBS float, 8/10/12/16 for planar YUV
  int subW = 1;       // chroma subsampling: 1 = 4:4:4, 2 = 4:2:2 / 4:2:0
  int subH = 1;       // 1 = 4:4:4 / 4:2:2, 2 = 4:2:0
  bool fullRange = false;
  int matrix = 1;     // VapourSynth _Matrix: 1 = BT.709, 4/5/6 = BT.601, 9 = BT.2020 non-constant
  int chromaLocation = 0;  // VapourSynth _ChromaLocation: 0 = left, 1 = center, 2 = top-left, 3 = top
  // VapourSynth _Transfer / _Primaries (H.273 numbers). They do not change the layout or the
  // matrix maths, but they decide whether the RGB the session hands to the engine is linear light:
  // for PQ and HLG the upload decodes the curve and the readback re-encodes it, so the engine blends
  // in light instead of in code values. 2 (unspecified) keeps the old code-value behaviour.
  int transfer = 2;
  int primaries = 2;
  // Dolby Vision cannot be interpolated safely here: the samples may be IPTPQc2 (P5) or carry an
  // enhancement layer/RPU that the engine never sees. The filter passes such frames through.
  bool dolbyVision = false;
  int bytesPerSample() const {
    if (space == ColorSpace::Rgb) return 4;
    return bits > 8 ? 2 : 1;  // VapourSynth stores anything wider than 8 bits in uint16
  }
  bool isYuv() const { return space == ColorSpace::Yuv; }
  // Layout only: what the session has to agree on for the whole process (plane count, sample size,
  // subsampling). The colour encoding (range, matrix, chroma siting) travels with each call,
  // because it is a frame property and may differ between clips.
  bool sameLayout(const ColorFormat& other) const {
    return space == other.space && bits == other.bits && subW == other.subW && subH == other.subH;
  }
  // Two formats are interchangeable only if every field matches: the conversion maths and the
  // session's cached plan both depend on all of them.
  bool matches(const ColorFormat& other) const {
    return sameLayout(other) && fullRange == other.fullRange && matrix == other.matrix &&
           chromaLocation == other.chromaLocation && transfer == other.transfer &&
           primaries == other.primaries && dolbyVision == other.dolbyVision;
  }
};

// Why an output slot got the source frame instead of a generated one: the value of _DLSSGFallback.
// 0 means the frame was generated. These codes are part of the plugin's public surface (k7sfunc and
// the mpv OSD read them), so the numbers must not change.
enum Fallback : int {
  FB_NONE = 0,       // generated by the engine
  FB_SCENE_CUT = 1,  // the pair spans a cut; resolveX keeps the frame before it
  FB_SUPPRESSED = 2, // the runtime itself asked to keep the real frame
  FB_TAIL = 3,       // no second frame of the pair exists (last frame, or ANR's last feedable one)
  FB_DUPLICATE = 4,  // the two source frames are the same picture
};

// Planar float32 RGB input (VapourSynth RGBS), one pointer and stride per plane.
struct PlaneView {
  const uint8_t* data[3] = {nullptr, nullptr, nullptr};
  std::ptrdiff_t stride[3] = {0, 0, 0};
};

// Destination planes for the generated frame; same layout as PlaneView.
struct PlaneSink {
  uint8_t* data[3] = {nullptr, nullptr, nullptr};
  std::ptrdiff_t stride[3] = {0, 0, 0};
};

struct GenerateResult {
  bool suppressed = false;  // runtime asked us to keep the real frame
  // The two inputs differ so much that interpolating between them would blend two shots. The
  // caller should show the real frames and drop the generated ones for this pair.
  bool sceneCut = false;
  double cutDiff = 0.0;  // mean |delta luma| (0..1) that produced sceneCut
  double evaluateMs = 0.0;  // GPU time spent on this frame
  // Host-side split, so a slow frame can be attributed without a profiler. uploadMs covers the
  // colour/motion upload buffers, readbackMs the map + half/YUV conversion + plane writes, and
  // wallMs the whole generate() call including uploads and fence waits.
  double uploadMs = 0.0;
  double readbackMs = 0.0;
  double wallMs = 0.0;
  double gpuMs = 0.0;  // GPU span of every pass in this call: input copies + evaluate + output copy
  double copyMs = 0.0;  // output texture -> readback, summed over passes
  // Super resolution runs on a D3D12 device of its own, so its cost is kept apart: folded into
  // evaluateMs it would look like the frame generator itself got slower.
  double srMs = 0.0;        // SR evaluations in this call (one per upscaled source frame)
  double srGpuMs = 0.0;     // GPU span of those evaluations
  // The pass produced a frame the caller can use. Empty results (a placeholder handed to an
  // interface that wanted one) stay false.
  bool valid = false;
  // The runtime stopped the evaluation part way (it ran out of descriptors) and expects the same
  // call again. The command list is left open, so the caller must re-run the evaluation rather
  // than close it.
  bool interrupted = false;
};

// Optional real motion source for DLSS-G. Off keeps the historical zero field; Nvof runs the
// driver's optical-flow estimator on the shared luma planes; Auto falls back to Off when NVOF
// is unavailable.
enum class MotionMode { Off, Nvof, Auto };

struct Config {
  uint32_t width = 0;
  uint32_t height = 0;
  // Pixel layout of the frames handed in and expected back. Everything except RGBS is planar YUV.
  ColorFormat format;
  // Motion texture size: 0,0 means one vector per pixel (the frame size). A caller that supplies a
  // coarser field (Encore's estimator emits one vector per 2x2 block) sets half of that here.
  uint32_t motionWidth = 0;
  uint32_t motionHeight = 0;
  MotionMode motion = MotionMode::Off;
  // adapterIndex is the DXGI enumerator index from the gpu= parameter. adapterAuto stays true when
  // the script did not name one: the NGX path then follows the adapter the sm86 proxy patched (see
  // resolveAdapter in ngx_session.cpp), the CUDA and Vulkan paths keep taking index 0 as before.
  int adapterIndex = 0;
  bool adapterAuto = true;
  Engine engine = Engine::Dlss;
  std::wstring proxyDir;  // folder holding the engine's runtime files
  // DLSS-G NGX provider selection ("sm86" default, or "mfg" = MFG-Unlocker style). Set from the
  // `provider=` script argument or VDLSSG_PROVIDER; empty means the default Sm86 provider, which is
  // the historical dlssg_for_sm86 version.dll proxy path. Only Engine::Dlss consults this.
  std::string provider;
  // ANR optical flow source, from the `anr_flow` script argument (or VDLSSG_ANR_FLOW when the
  // script does not name it):
  //   0 = nvof (default): the driver NVOF front end (grid 4)
  //   1 = cuda: native CUDA pyramidal CLG flow (flow/cuda_flow.*), no NVOF dependency
  //   2 = off: zero motion field
  // anrFlowGiven keeps an explicit script value ahead of the environment and the default.
  int anrFlow = 0;
  bool anrFlowGiven = false;
  // XeSS-FG xemfg provider options: OptiScaler.ini [XeFG] key/value overrides for the fork's
  // MFGUnlocker.dll provider ABI SetOption, applied before D3D12Init. Parsed from the xemfg_*
  // script arguments in fg_create.cpp (xemfg_model, xemfg_tensor_cores, ...).
  std::vector<std::pair<std::string, std::string>> xemfgOptions;
  bool log = false;
  // Force the DLSS-G GPU YUV readback to 8-bit even when the source is 10-bit (or wider).
  // The output frame keeps the caller's format; only the packed PCIe transfer is quantised,
  // so 8-bit values are expanded back to the output bit depth on the CPU. Ignored by engines
  // that do not use the fused YUV path.
  bool force8Bit = false;
  // Camera description handed to the runtime:
  //   0 = identity matrices + orthoProjection (what a "no camera" caller does)
  //   1 = a real perspective projection matrix, no inter-frame camera motion
  //   2 = perspective + clipToPrevClip fitted from this pair's motion field
  //   3 = like 2, but cameraMotionIncluded = false (vectors treated as object motion only)
  int camera = 0;
  // DLSS-G model preset, pinned inside the engine pack's dlssg_sm86.ini before the proxy loads:
  //   0 = leave the file alone (the pack's own value, A in the shipped pack)
  //   1 = A: the historical model
  //   3 = C: FG Lite, ~13% lower p50 GPU time per generated frame, slightly softer around HUD and
  //       occlusion edges; identical to A on still content
  // B (2, UI recomposition) is not offered: it needs a HUD-less image plus a UI colour/alpha plane,
  // which a composed video frame cannot provide, and the runtime then runs as A.
  int preset = 0;
  // VFG model tier (nvVFX's Mode): 0 low, 1 medium, 2 high. The default is medium, which is also the
  // tier the VFX SDK documents as its own default (NVVFXVIDEOFRAMEGENERATION_MODE defaults to 1):
  // per in-between it is ~3.3x cheaper than high and holds half the model VRAM, and it costs only
  // 0.4 dB PSNR-Y (softer, 0.41 vs 0.51 sharpness against ground truth on the 4K PV set). High is
  // ~1.7x faster than low yet half a dB better, so low is only worth it when VRAM is the limit.
  int mode = 1;
  // VFG lane count (only VFG's own CPU/interpolation path: generate()/tween()). 1 = the default
  // single context/stream/effect; explicit `lanes=N` asks for N lanes (1..engineMaxMulti(Vfg)-1,
  // i.e. 1..7: a pair produces at most count <= 7 in-betweens, lanes <= multi-1). Each lane is one
  // CUDA context/effect (roughly 0.7-1.4 GB VRAM per lane at 1080p). The GPU-resident bridge path
  // (tweenDevice) keeps lane[0] only.
  int lanes = 1;
  // Scene-cut and duplicate detection thresholds in 0..1. sceneThreshold 0 disables the cut check;
  // duplicateThreshold 0 disables the duplicate shortcut. The VS plugin keeps its own values in
  // fg_filter.cpp, so these only matter for the bridge (native filter) path.
  float sceneThreshold = 0.10f;
  float duplicateThreshold = 0.0f;
  // Quiet mode from ABI 5 desc.flags: suppresses the per-pair debug lines below.
  bool quiet = false;
  // Super resolution (DLSS SR through the same sm86 proxy that serves DLSS-G). The output frame
  // is srWidth x srHeight instead of width x height; the engine upscales width x height to it.
  // Both stay 0 when the script did not ask for SR, which keeps every existing path untouched.
  uint32_t srWidth = 0;
  uint32_t srHeight = 0;
  // Size of the planes the caller hands in, when it differs from width/height. sr_order 0 puts the
  // engine at the target size, but the filter still delivers clip-sized frames, and the SR session
  // has to walk those planes at their own geometry. 0 means "the same as width/height".
  uint32_t srSrcWidth = 0;
  uint32_t srSrcHeight = 0;
  // Where SR sits relative to interpolation:
  //   0 = SR first: one upscale per source frame, then the interpolated frames are generated at
  //       the output size (an interpolated frame never costs a second SR pass)
  //   1 = FG first (the default): interpolation runs at the source size and every delivered frame,
  //       interpolated ones included, is upscaled on the way out
  int srOrder = 1;
  // [SuperResolution] preset the session asks for: 'K' (default), 'M' or 'L'. It is per session --
  // the engine pack's ini is raised before the proxy loads -- so a filter rebuild switches it.
  char srPreset = 'K';
  // DLSS sharpness (0 = the runtime's own default, which is what has always been passed; positive
  // sharpens, negative softens; the SDK documents -1..1). Carried into InSharpness of every SR
  // evaluation, which is the only place it can be applied.
  float sharpness = 0.0f;
  // LSFG (vlsfg) engine options, mirroring lsfg-vk's global/profile configuration. `*Given` records
  // whether the script named the parameter: unset values fall back to the VFG_LSFG_* environment
  // variables and then to the defaults (quality shaders, fp32, flow 1.0, sRGB/sRGB).
  //   lsfgPerf     -> performance_mode: the +24 shader set (fewer intermediate layers, mul=1)
  //   lsfgFp16     -> allow_fp16: the +48 half-precision shader set (needs Vulkan 1.2 shaderFloat16)
  //   lsfgFlow     -> flow_scale, 0.25..1.0
  //   lsfgColorSpace -> color_space: 0 sRGB, 1 HDR10, 2 scRGB, 3 DCI-P3
  //   lsfgTransfer -> transfer_function: 0 sRGB, 1 Linear, 2 HDR10-PQ, 3 HDR10-HLG, 4 scRGB-nl, 5 DCI-P3
  //   lsfgDll      -> global dll path override (empty = <proxy_dir>\lsfg-vk.dll)
  bool lsfgPerf = false;
  bool lsfgPerfGiven = false;
  bool lsfgFp16 = false;
  bool lsfgFp16Given = false;
  float lsfgFlow = 1.0f;
  bool lsfgFlowGiven = false;
  uint32_t lsfgColorSpace = 0;
  bool lsfgColorSpaceGiven = false;
  uint32_t lsfgTransfer = 0;
  bool lsfgTransferGiven = false;
  std::wstring lsfgDll;
  bool lsfgDllGiven = false;
  // LSFG 4.0 selection and shader source (see engines/lsfg/lsfg4_shaders.*):
  //   lsfgModel       -> 0 = LSFG 3.1 (lsfg-vk.dll SPIR-V, default), 1 = LSFG 4.0 (Lossless.dll
  //                      DXBC resources 401..432 translated to SPIR-V)
  //   lsfgLosslessDll -> Lossless.dll path (default: <lsfg_dll directory>\Lossless.dll)
  //   lsfgVkd3d       -> libvkd3d-shader-1.dll (only needed while the SPIR-V cache is empty)
  //   lsfgCacheDir    -> persistent SPIR-V cache root (default %LOCALAPPDATA%\vs-framegen\lsfg4-cache)
  uint32_t lsfgModel = 0;
  bool lsfgModelGiven = false;
  std::wstring lsfgLosslessDll;
  bool lsfgLosslessDllGiven = false;
  std::wstring lsfgVkd3d;
  bool lsfgVkd3dGiven = false;
  std::wstring lsfgCacheDir;
  bool lsfgCacheDirGiven = false;
  // Letterbox/pillarbox bars: pixels cropped from each side, "left,top,right,bottom". The bars are
  // filled with the picture edge before the engine sees the frame (so the optical flow has no step
  // to latch onto) and written back to black in the generated frames. Empty = no bars.
  std::string lsfgCrop;
  bool lsfgCropGiven = false;
  // GPU-resident path: the engine's colour and output textures are R10G10B10A2 instead of RGBA16F,
  // which is what the shared mid-buffers hold (4 bytes per pixel, 10 bits per channel). Set by
  // fg_create when the device path will run; the CPU path keeps the float default. A process runs
  // one feature, so a second filter that asks for the other colour model is rejected at acquire.
  bool rgb10Backbuffer = false;
  // GPU-resident path: the clip's frames live on this core's Vulkan device. vsVulkanUuid is that
  // device's deviceUUID (VSVulkanCoreInfo). Engines that create their own Vulkan device (lsfg) pick
  // the matching physical device from it; CUDA-only engines ignore both. Set by fg_create when the
  // GPU-resident path is chosen.
  bool vsVulkan = false;
  uint8_t vsVulkanUuid[16] = {};
};

// True when SR must hand its result to the engine without a CPU round trip: FG output at the source
// size, sr_order 0. sr_order 1 has no engine evaluation after the upscale, so the filter reads the
// SR frame back itself and every other combination is an error.
inline bool srZeroCopy(const Config& config) {
  return config.srWidth != 0 && config.srOrder == 0;
}

// Whether an engine session outlives the filter that created it.
//
// mpv destroys every VapourSynth filter, frees its core and unloads its plugin DLLs on each seek
// (vf_vapoursynth_reset -> destroy_vs -> freeScript), and a frame-back-step is a seek. Dropping the
// session there meant a cold engine start (CUDA/D3D12/context, NGX or nvVFX load) for every step.
// The plugins now pin their own module in the process (VapourSynthPluginInit2), so a session can be
// kept and handed to the next filter that asks for the same shape; VSFG_KEEP=0 restores the old
// drop-on-release behaviour, for A/B runs.
inline bool keepSessionAcrossFilters() {
  static const bool keep = [] {
    const char* value = std::getenv("VSFG_KEEP");
    return !(value && *value && *value == '0');
  }();
  return keep;
}

}  // namespace fg
