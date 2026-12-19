#pragma once
// NVIDIA Video Frame Generation session: the effect from Video Effects SDK 1.3 (nvVFXVideoFrameGeneration)
// running on a CUDA context of this process. No D3D12 device, no NGX proxy: the plugin owns three CUDA
// surfaces and a stream, and the effect interpolates any time position between two of them.
//
// The model ships SASS for sm_89 and sm_120 only, so on Ampere it has to be lied to: the DLL's imports of
// cuDeviceGetAttribute / cuModuleLoadData are rewritten in its own IAT (8.6 reported as 8.9, kernel images
// retagged to sm_86) before the model is loaded.

#include "common/fg_types.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace vfg {

using fg::Config;
using fg::Engine;
using fg::GenerateResult;
using fg::PlaneSink;
using fg::PlaneView;

class VfgSession {
 public:
  // Refcounted singleton: one context, one effect for the whole process. A second filter with a different
  // geometry is rejected (the effect is sized once at load).
  //
  // d3d11Device is the native-filter bridge's device: when set, the lane's context is created with
  // cuD3D11CtxCreate so D3D11 textures can be registered with CUDA. A session is either CPU (null) or
  // interop; the two cannot be mixed in one process.
  static VfgSession* acquire(const Config& config, std::string& error, void* d3d11Device = nullptr);
  // keep=false destroys the session even when VSFG_KEEP would retain it (the bridge's close path: its
  // D3D11 device goes away with the bridge).
  static void release(VfgSession* session, bool keep = true);

  // --- native-filter bridge (zero-copy: the frames stay on the GPU) ---
  // The lane already owns two linear source surfaces and eight linear output surfaces. The bridge copies
  // its RGB textures into them and back out; it needs the context to push for its texture copies and the
  // addresses to copy into.
  bool prepare(std::string& error);  // create the lane now (the bridge registers textures before frames)
  void* cudaContext() const;         // CUcontext, for cuCtxPushCurrent in the bridge
  void* cudaStream() const;          // CUstream of the lane
  bool eightBit() const;             // RGBA8 instead of R10G10B10A2 (VFG_EIGHT_BIT)
  unsigned long long deviceSrcSlot(int index) const;  // 0 = prev, 1 = cur; R10G10B10A2 (or RGBA8)
  unsigned long long deviceDstSlot(int index) const;  // 0 .. count-1, same format
  // Interpolate `count` in-betweens from the two source slots into output slots 0..count-1. Runs on the
  // lane's stream and returns after the stream has finished, so the outputs are readable right away.
  bool generateDevice(uint32_t count, std::string& error);
  // Same submission without the host join: every run records an event on the lane's stream, and the
  // caller keeps outputs readable by its own waits. deviceDstEvent(slot) is meant for cuStreamWaitEvent
  // on the consumer's stream (fromDstSlot does that); markDstRead records that the consumer finished
  // reading a slot, so the lane's stream waits for it before a later run overwrites the slot.
  // The host join is not dropped, only moved: the next submission still waits for the previous round
  // before it re-binds SrcImage0/1 (the SDK's own pair state is not documented as safe to reset while
  // runs are queued; the CPU batch path never rebinds before its runs finished).
  // sourcePrev/sourceCur are the caller's "source surface ready" events (CUevent, may be null): the lane's
  // stream waits them in front of its runs, so the caller no longer has to drain its own stream per frame.
  bool generateDeviceAsync(uint32_t count, void* sourcePrev, void* sourceCur, std::string& error);
  void* deviceDstEvent(int slot) const;  // CUevent, ready to pass to cuStreamWaitEvent
  bool markDstRead(int slot, void* stream, std::string& error);
  // Order the caller's stream after the most recent round: the pair's runs are still reading shared[0/1],
  // so a source upload overwriting them has to wait (a stream wait, the host does not block).
  bool waitDeviceRuns(void* stream, std::string& error);

  // Interpolates between prev and cur. The effect is stateless between runs: multiFrameCount/multiFrameIndex
  // are turned into a time position t = index / (count + 1), so every index can be asked for on its own.
  // pairIndex is prev's index in source frames; consecutive calls for the same pair reuse the uploaded
  // surfaces. prevMv / curMv are accepted for interface parity and ignored: the model estimates its own flow.
  //
  // sr is set when the caller upscales inside super resolution: this session then runs at the target
  // size, so the clip-sized planes come with the size of the SR session's input (`srcWidth`) and that
  // plane's motion field is not the frame generator's zero fill. srcWidth/srcHeight may be 0, which
  // means "the engine's own size". superResolveOnly is set on the passes whose interpolation result
  // is thrown away (`runPass`'s reset pass); see the sync logic in VfgSession::generate.
  bool generate(const PlaneView& prev, const PlaneView& cur, const PlaneView* prevMv, const PlaneView* curMv,
                uint64_t streamId, int64_t pairIndex, uint32_t multiFrameCount, uint32_t multiFrameIndex,
                const fg::ColorFormat& format, const PlaneSink& out, GenerateResult& result,
                std::string& error, uint32_t srcWidth = 0, uint32_t srcHeight = 0,
                bool superResolveOnly = false);

  uint64_t newStream();

  uint32_t width() const;
  uint32_t height() const;

  ~VfgSession();

 private:
  VfgSession();
  VfgSession(const VfgSession&) = delete;
  VfgSession& operator=(const VfgSession&) = delete;

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace vfg
