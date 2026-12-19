// lsfg_session.h - Lossless Scaling (LSFG 3.1) frame interpolation, CPU-side transfer.
//
// The engine is the Vulkan compute pipeline reconstructed from the official lsfg-vk.dll (the
// Lossless Scaling "Vulkan" addon): this plugin loads the SPIR-V shaders out of that DLL at run
// time and drives them on a Vulkan device it creates itself. Frames go in and come out as RGBA8.
#pragma once

#include "common/fg_types.h"

#include <cstdint>
#include <string>

namespace lsfg {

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

  // Interpolates one in-between frame at phase multiFrameIndex / (multiFrameCount + 1).
  bool generate(const fg::PlaneView& prev, const fg::PlaneView& cur, const fg::PlaneView* prevMv,
                const fg::PlaneView* curMv, uint64_t streamId, int64_t pairIndex,
                uint32_t multiFrameCount, uint32_t multiFrameIndex, const fg::ColorFormat& format,
                const fg::PlaneSink& out, fg::GenerateResult& result, std::string& error);

 private:
  struct Impl;
  explicit LsfgSession(Impl* impl);
  LsfgSession(const LsfgSession&) = delete;
  LsfgSession& operator=(const LsfgSession&) = delete;

  Impl* impl_;
};

}  // namespace lsfg
