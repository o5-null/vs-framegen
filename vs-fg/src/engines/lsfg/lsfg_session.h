// lsfg_session.h - Lossless Scaling (LSFG 3.1) frame interpolation, CPU-side transfer.
//
// The engine is the Vulkan compute pipeline reconstructed from the official lsfg-vk.dll (the
// Lossless Scaling "Vulkan" addon): this plugin loads the SPIR-V shaders out of that DLL at run
// time and drives them on a Vulkan device it creates itself. Frames go in and come out as RGBA8.
#pragma once

#include "common/fg_types.h"
#include "engines/lsfg/lsfg_border.h"

#include <cstdint>
#include <string>

namespace lsfg {

namespace gpu {
struct BufferImport;  // lsfg_gpu.cpp: the session-owned CUDA import of the exported buffers
}

// The session's shared RGBA8 buffers, exported as Win32 handles for the CUDA stage to import.
// upload holds cur at offset 0 and prev at frameBytes; readback holds the generated frame.
struct GpuBufferHandles {
  uint64_t upload = 0;
  uint64_t readback = 0;
  uint64_t uploadBytes = 0;
  uint64_t readbackBytes = 0;
  uint64_t frameBytes = 0;
};

class LsfgSession {
 public:
  // One session per process (frame size, package directory and adapter are fixed for its lifetime);
  // a second filter with the same shape shares it, a different shape rebuilds it when idle.
  static LsfgSession* acquire(const fg::Config& config, std::string& error);
  static void release(LsfgSession* session);
  ~LsfgSession();

  // A new nonzero id for each filter instance; frames of another stream never reuse the cached pair.
  uint64_t newStream();
  uint32_t width() const;
  uint32_t height() const;

  // Black-bar crop (lsfg_crop): pixels cropped from each side. Both the CPU and GPU-resident paths
  // pad the bars before the engine and mask them back to black on the generated frames.
  BorderCrop borderCrop() const;

  // GPU-resident mode (config.vsVulkan): the session runs on the core's Vulkan device and exports
  // its upload/readback buffers to CUDA instead of mapping them on the host.
  bool gpuResident() const;
  const uint8_t* deviceUuid() const;
  bool exportGpuBuffers(GpuBufferHandles& out, std::string& error);

  // GPU-resident mode: the session-owned CUDA import of the exported buffers (created on first use
  // by lsfg_gpu.cpp, released when the session shuts down). Null until a GPU-resident stage asks
  // for it. Kept on the session because the same Vulkan allocation cannot be imported a second
  // time after its earlier import was destroyed.
  gpu::BufferImport* bufferImport() const;
  void setBufferImport(gpu::BufferImport* import);

  // Interpolates one in-between frame at phase multiFrameIndex / (multiFrameCount + 1).
  bool generate(const fg::PlaneView& prev, const fg::PlaneView& cur, const fg::PlaneView* prevMv,
                const fg::PlaneView* curMv, uint64_t streamId, int64_t pairIndex,
                uint32_t multiFrameCount, uint32_t multiFrameIndex, const fg::ColorFormat& format,
                const fg::PlaneSink& out, fg::GenerateResult& result, std::string& error);

  // Look-ahead hint from the filter (valid only during the generate() call of a pair's last
  // in-between): the next pair's current frame (srcA+2) and its motion field. The CPU path uses it
  // to prepare and submit the next pair while this frame is still in flight. Passing cur == nullptr
  // clears the hint.
  void setNextPairHint(uint64_t streamId, int64_t pairIndex, const fg::PlaneView* cur,
                       const fg::PlaneView* mv);

  // GPU-resident variant: the caller has already converted the pair into the exported upload
  // buffer (and synchronised its CUDA stream). Runs the passes and leaves the generated RGBA8 frame
  // in the exported readback buffer; the caller converts it into the output frame.
  bool generateDevice(uint64_t streamId, int64_t pairIndex, int64_t pairB, uint32_t multiFrameCount,
                      uint32_t multiFrameIndex, const fg::ColorFormat& format,
                      fg::GenerateResult& result, std::string& error);

 private:
  struct Impl;
  explicit LsfgSession(Impl* impl);
  LsfgSession(const LsfgSession&) = delete;
  LsfgSession& operator=(const LsfgSession&) = delete;

  Impl* impl_;
};

}  // namespace lsfg
