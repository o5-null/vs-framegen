#pragma once
// Process-wide NGX frame-generation session: one D3D12 device, one feature, serialised
// evaluation. The plugin hands whole RGBS planes in and gets the generated frame back as RGBS
// planes.
//
// The dlssg_for_sm86 proxy it loads can run two different models behind the same NVSDK_NGX_D3D12
// entry points; `Engine` picks one at create time. They differ in back-buffer format (DLSS-G takes
// RGBA16F, XeSS-FG refuses it) and in how many frames they can split a pair into.

#include "common/fg_types.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

// ABI 4 的 bridge 需要会话的 D3D12 设备/队列来做共享 fence 排序；只前向声明，
// 免得这个头把 d3d12.h 带进 vfg/fsr4 的编译单元。
struct ID3D12Device;
struct ID3D12CommandQueue;
struct IUnknown;
#define NVSDK_CONV __cdecl  // matches the NGX SDK, which the log callback typedef uses

namespace vdlssg {

// The session interface lives in fg_types.h; re-export it so this header stays the one place an
// NGX-backed plugin includes.
using fg::Config;
// Host-side plane transfer helpers, shared with the SR session (sr_session.cpp). They live in
// ngx_session.cpp because the row pool and the pack/unpack code is there, and the two sessions
// differ only in which texture family they address.
class Gpu;

// The proxy resolves exactly one card per process; the SR session has to land on the same one, so
// both sessions share this. The adapter comes back as a bare IUnknown* (an IDXGIAdapter1 with one
// reference) because this header does not pull in dxgi.
bool resolveAdapter(const fg::Config& config, IUnknown** adapterOut, std::string& error);
// NGX's log sink, shared so the SR path logs into the same stream as the frame generator.
void NVSDK_CONV ngxLogCallback(const char* message, int level, int source);

// `sr` selects the super resolution texture family (its input for upload, its output for readback)
// instead of the frame-sized one; both have their own row pitch and sizes.
struct SrTarget {
  bool on = false;
};

bool uploadColor(Gpu& gpu, const fg::PlaneView& frame, uint32_t width, uint32_t height,
                 const fg::ColorFormat& format, std::string& error,
                 const SrTarget* sr = nullptr, uint32_t srcWidth = 0, uint32_t srcHeight = 0);
// The same, into one SR plane cache: `slot` 0 is the SR colour texture, 1 its motion field. A
// host with an SR session of its own (the frame generator) uploads through these so the runtime's
// colour, depth and constant motion planes all come from one pair of named textures.
bool uploadSrPlane(Gpu& gpu, int slot, const fg::PlaneView& frame, uint32_t width, uint32_t height,
                   const fg::ColorFormat& format, std::string& error);
bool fillSrConstantInputs(Gpu& gpu, uint32_t width, uint32_t height, std::string& error);
bool readbackColor(Gpu& gpu, const fg::PlaneSink& out, uint32_t width, uint32_t height,
                   const fg::ColorFormat& format, std::string& error,
                   const SrTarget* sr = nullptr);
bool uploadMotion(Gpu& gpu, const fg::PlaneView& mv, std::string& error,
                  const SrTarget* sr = nullptr, uint32_t srcWidth = 0, uint32_t srcHeight = 0);

// The SR session hands a caller-supplied field to the runtime, so it needs the camera fit as well:
// HALTON jitter and the clip-space matrices that `camera` 2/3 imply.
void haltonJitter(int index, float& x, float& y);
// `mvWidth`/`mvHeight` are the field's own geometry; a caller passes the frame size there when its
// field is full size.
bool fitGlobalAffine(const fg::PlaneView& mv, uint32_t mvWidth, uint32_t mvHeight, uint32_t width,
                     uint32_t height, float out[6]);
// NVSDK_NGX_DLSS_Opt_Eval_Params comes from the NGX SDK, which only the .cpp includes; the SR
// session fills the runtime-facing struct there and calls this through a plain matrix bundle.
struct SrCameraParams {
  float jitterX = 0.0f;
  float jitterY = 0.0f;
  bool reset = false;
  // View/projection pair for the runtime; identity when `camera` is 0 or 1.
  float cameraViewToClip[16] = {};
  float clipToCameraView[16] = {};
  float clipToPrevClip[16] = {};
  bool cameraMotionIncluded = true;
  bool orthoProjection = true;
};
void buildSrCamera(int camera, uint32_t width, uint32_t height, const float affine[6],
                   SrCameraParams& out);
using fg::ColorFormat;
using fg::Engine;
using fg::GenerateResult;
using fg::MotionMode;
using fg::PlaneSink;
using fg::PlaneView;

class NgxSession {
 public:
  struct Impl;
  // Defined in ngx_session.cpp; it drives the owned Impl while the scene is upscaled over the
  // zero-copy bridge, so it needs access to the private nested type.
  friend bool runBridgeUpscale(Impl& s, void* shared, const ColorFormat& format,
                               GenerateResult& srResult, std::string& error);

  // Refcounted singleton. The first caller initialises the device and the NGX feature; later
  // callers with a different geometry are rejected (one feature per process).
  static NgxSession* acquire(const Config& config, std::string& error);
  // keep=true（默认）沿用"滤镜重建时复用会话"的旧行为（VS 插件路径）；
  // 原生桥 close 时必须传 false：滤镜生命周期结束就意味着进程里不再有使用者，
  // 此时宿主的 D3D11 设备随即销毁，proxy 的后端线程会在进程退出时访问已释放的共享资源而崩。
  static void release(NgxSession* session, bool keep = true);

  // Interpolates between prev and cur. pairIndex is the index of prev in source frames: pairs
  // normally arrive in order, and the class then reuses the colour texture left by the previous
  // call instead of uploading prev again. Any other order is still correct, just slower.
  //
  // streamId identifies one filter instance: the session is shared by every filter in the process,
  // so reuse must not carry across clips whose pair indices both start at 0. Take it from
  // newStream() when the filter is created and pass the same value for its whole life.
  //
  // multiFrameCount is the number of intermediate frames the runtime splits the pair into
  // (1 = one midpoint, 2 = thirds, up to the driver's DLSSG.MultiFrameCountMax), and
  // multiFrameIndex picks which of them to return, counting from 1. Each index is evaluated on
  // its own: the runtime derives the time position from the index alone, so asking for index n
  // alone yields exactly the frame it would yield mid-sequence (verified bit-exact in the probe).
  // prevMv / curMv are optional motion fields for prev and cur, in the runtime's convention:
  // plane 0 = horizontal, plane 1 = vertical, in pixels, pointing from that frame back to the one
  // before it (well inside +/-256 px). null means "no motion known", and the constant zero field
  // the session fills at init stays in place. Any non-null field is overwritten every pass, so the
  // pointer must stay valid for the duration of this call only.
  bool generate(const PlaneView& prev, const PlaneView& cur, const PlaneView* prevMv,
                const PlaneView* curMv, uint64_t streamId, int64_t pairIndex,
                uint32_t multiFrameCount, uint32_t multiFrameIndex, const ColorFormat& format,
                const PlaneSink& out, GenerateResult& result, std::string& error);

  // Zero-copy variant: prev/cur/out are D3D11 shared NT handles for NV12/P010 input and RGBA8
  // output. No CPU plane is touched; the bridge converts both directions on the GPU.
  bool generateTextures(void* prev, void* cur, uint64_t streamId, int64_t pairIndex,
                        uint32_t multiFrameCount, uint32_t multiFrameIndex,
                        const ColorFormat& format, void* out, GenerateResult& result,
                        std::string& error);

  // Batch variant for a player: outCount shared output textures receive intermediate indices
  // 1..outCount of the same pair. The first converted frame only initialises the history, so the
  // whole sequence costs one extra pass instead of one per generated frame.
  bool generateTexturesMulti(void* prev, void* cur, uint64_t streamId, int64_t pairIndex,
                             uint32_t multiFrameCount, void* const* outs, uint32_t outCount,
                             const ColorFormat& format, GenerateResult& result,
                             std::string& error);

  // A fresh identifier for one filter instance's frame stream.
  uint64_t newStream();

  // ---- GPU-resident path ----------------------------------------------------------------------
  // Instead of host planes (generate) or D3D11 shared textures (generateTextures), the caller and
  // the session meet on five D3D12 buffers that both APIs can open: two colour slots, two motion
  // slots and one output slot. The caller's CUDA stream writes the colour/motion buffers, this
  // session copies them into its own textures, evaluates, and copies the output back into the fifth.
  //
  // Three stages: prepareResident once per filter, then residentRun twice per pair (the reset pass
  // for prev, the capturing pass for cur). Both passes are one submit each, exactly like runPass.
  struct ResidentLayout {
    void* buffers[5] = {};  // NT handles: 0/1 colour, 2/3 motion, 4 output (owned by the session)
    uint32_t pitch[5] = {};  // bytes per row
    uint64_t bytes[5] = {};
    uint32_t colorWidth = 0, colorHeight = 0;
    uint32_t motionWidth = 0, motionHeight = 0;
    // NT handle of the D3D12 fence the two APIs order on, or null when it could not be shared (the
    // caller then host-synchronises its CUDA stream before every pass).
    void* fence = nullptr;
  };
  bool prepareResident(ResidentLayout& layout, std::string& error);

  struct ResidentPass {
    bool reset = false;      // pass 1 of a pair: seeds the history, its output is discarded
    int colorSlot = 0;       // 0 = prev, 1 = cur
    int motionSlot = 0;
    bool copyColor = true;   // false when the colour texture already holds this frame
    bool copyMotion = true;
    uint32_t multiFrameCount = 1;
    uint32_t multiFrameIndex = 1;
    const float* affine = nullptr;
    // Value the caller's CUDA stream already signalled on the shared fence; the queue waits for it
    // before reading the buffers. 0 means "no fence" (the caller host-synchronised instead).
    uint64_t cudaValue = 0;
    // Value the queue signals on the shared fence after copying the result into the output buffer;
    // 0 means "no fence" (the queue signals nothing). The caller allocates it so every value on the
    // shared fence is strictly increasing across both APIs and across passes.
    uint64_t outSignal = 0;
  };
  // Runs one resident pass. `signalValue` comes back as the value the queue signalled after copying
  // the result into the output buffer (pass.outSignal; 0 when it signalled nothing); the caller
  // waits for it before reading that buffer. The call itself already waits for the queue to finish,
  // unless `async` is true: then `slot` (0 or 1, alternating so two passes never share an
  // allocator) is submitted and the caller waits for it with waitResident(slot) before reading
  // anything that pass produced.
  // A pass that is not waited yet reports no timings and no suppression; waitResident returns them.
  bool residentRun(const ResidentPass& pass, GenerateResult& result, uint64_t& signalValue,
                   std::string& error, int slot = -1, bool async = false);
  // Waits for an async resident pass and reports its suppression flag and timings into `result`.
  bool waitResident(GenerateResult& result, std::string& error, int slot);

  // True unless the provider emits the OutputDisableInterpolation hint (every provider except XeMfg).
  // Lets callers skip the suppression readback and hand the pass off without a host wait.
  bool providerReportsSuppression() const;

  // ABI 4：bridge 要在自己的输入拷贝之前 queue->Wait(滤镜的 ID3D11Fence)，需要会话的
  // D3D12 设备与命令队列；两者都只在会话存活期间返回。
  ID3D12Device* device() const;
  ID3D12CommandQueue* queue() const;

  // seek/flush：丢掉配对历史（lastPairIndex/pairSeeded/lastPairValid/seededPairIndex），
  // 下一次 evaluate 会重新播种。不清 NGX 上下文，也不改推理逻辑。
  void resetHistory();

  // Pipelining hint for the mfg Vulkan channel: `cur`/`mv` are the source frame of pair
  // `pairIndex` (the pair after the request that is about to be generated) and its motion field,
  // valid only until that generate() call returns. Other channels ignore it.
  void setNextPairHint(uint64_t streamId, int64_t pairIndex, const fg::PlaneView* cur,
                       const fg::PlaneView* mv);

  // 宿主销毁共享纹理之前，释放在 Gpu 里从这些句柄打开的 D3D12 资源（仅缓存，不影响推理状态）。
  void releaseSharedResources();

  uint32_t width() const;
  uint32_t height() const;

  // Public so the owning unique_ptr can destroy it; only release() drops the last reference.
  ~NgxSession();

 private:
  NgxSession();
  NgxSession(const NgxSession&) = delete;
  NgxSession& operator=(const NgxSession&) = delete;

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace vdlssg
