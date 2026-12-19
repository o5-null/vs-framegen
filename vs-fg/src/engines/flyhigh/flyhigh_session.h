// flyhigh_session.h - FlyHigh Engine frame interpolation (wgpu-based, CPU-side transfer).
//
// The engine package (flyhigh.dll, dxcompiler.dll/dxil.dll and a model folder) is loaded at run
// time from the proxy directory, so the plugin has no link-time dependency on it. Frames go in
// and come out as RGBA8 through the C ABI of flyhigh.h (third_party/flyhigh).
#pragma once

#include "common/fg_types.h"

#include <cstdint>
#include <string>

namespace flyhigh {

class FlyHighSession {
 public:
  // One session per process (frame size, adapter and package are fixed for its lifetime); a
  // second filter with the same shape shares it, a different shape rebuilds it when no other
  // filter holds it, mirroring the FSR4 session.
  static FlyHighSession* acquire(const fg::Config& config, std::string& error);
  static void release(FlyHighSession* session);
  ~FlyHighSession();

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
  explicit FlyHighSession(Impl* impl);
  FlyHighSession(const FlyHighSession&) = delete;
  FlyHighSession& operator=(const FlyHighSession&) = delete;

  Impl* impl_;
};

}  // namespace flyhigh
