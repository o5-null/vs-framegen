// Apex Neural Rendering (ANR) frame generation session.
//
// ANR ships as a replacement nvngx_dlssg.dll (an OptiScaler "custom provider"). It exports the
// NGX provider surface, so it can be loaded directly by the host instead of going through
// _nvngx.dll: we LoadLibrary it, resolve the ten D3D12 exports, and drive it with our own
// NVSDK_NGX_Parameter implementation. The provider starts the NGX core itself when it needs it.
//
// Two consequences vs. NgxSession: there is no version.dll proxy to preload and no dlssg_sm86
// install log to follow for the adapter LUID, so the adapter comes straight from the config.
// Everything else (pixel upload/readback, the two-pass reset -> previous -> current flow, the
// constant depth/motion inputs) works the same way.
//
// The pack interpolates the transition it has seen complete, one evaluate per pair with the frame
// after the pair pushed in, which is why frame_gen hands the session a pair one frame ahead
// (kFeedAhead in frame_gen.cpp). Only 2x is time-accurate: the pack's own t table for
// multiFrameIndex/multiFrameCount is offset by about half a pair for counts above 1, so the engine
// reports 2x as its maximum multi (fg_types.h, engineMaxMulti).

#pragma once

#include "common/fg_types.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

struct ID3D12Device;
struct ID3D12CommandQueue;

namespace anr {

using fg::ColorFormat;
using fg::Config;
using fg::GenerateResult;
using fg::PlaneSink;
using fg::PlaneView;

class AnrSession {
 public:
  // One session per process: the ANR provider keeps a device and its program cache, and the
  // parameter surface is process wide. Like NgxSession, a second filter with the same frame
  // shape shares the session.
  static AnrSession* acquire(const Config& config, std::string& error);
  static void release(AnrSession* session, bool keep = true);

  bool generate(const PlaneView& prev, const PlaneView& cur, const PlaneView* prevMv,
                const PlaneView* curMv, uint64_t streamId, int64_t pairIndex,
                uint32_t multiFrameCount, uint32_t multiFrameIndex, const ColorFormat& format,
                const PlaneSink& out, GenerateResult& result, std::string& error);

  uint64_t newStream();
  void resetHistory();
  ID3D12Device* device() const;
  ID3D12CommandQueue* queue() const;
  uint32_t width() const;
  uint32_t height() const;

  ~AnrSession();

 private:
  AnrSession();
  AnrSession(const AnrSession&) = delete;
  AnrSession& operator=(const AnrSession&) = delete;

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace anr
