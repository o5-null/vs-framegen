// cpu_schedule.h - Shared host-side scheduling for the CPU frame-generation path.
//
// Every engine's CPU path receives source frames as host PlaneViews and writes the generated
// frame into a host PlaneSink. Running that synchronously inside each output frame (pack/upload,
// evaluate, wait, unpack) leaves host and GPU strictly alternating. HostScheduler splits the
// engine work into a few hooks and keeps a small ring of in-flight slots:
//   - the source pair is prepared once (pack/upload + optional async pre-pass) when it changes;
//   - the requested in-between pass is submitted without waiting;
//   - when more in-betweens of the same pair follow, the next one is submitted before the
//     current one is waited and unpacked, so GPU evaluation overlaps host readback/unpack;
//   - after the last in-between of a pair, an engine with look-ahead data may submit the first
//     in-between of the *next* pair the same way (hostPrefetchNextPair), so the GPU also
//     overlaps the host's unpack with the next pair's evaluation;
//   - a pass submitted by an earlier call is consumed directly when it matches the request.
// Engines implement HostSession (usually on their session Impl) and own a HostScheduler. The
// caller holds the engine lock; hook methods assume it.
#pragma once

#include "common/fg_types.h"

#include <cstdint>
#include <string>

namespace fg {

// Ring slots the scheduler keeps in flight; engines must provide at least this many buffers
// (lsfg's Pipeline::kSlots).
constexpr int kHostSlots = 2;

struct HostRequest {
  const PlaneView* prev = nullptr;
  const PlaneView* cur = nullptr;
  uint64_t streamId = 0;
  int64_t pairIndex = 0;
  uint32_t mfCount = 1;
  uint32_t mfIndex = 1;
  const ColorFormat* format = nullptr;
  const PlaneSink* sink = nullptr;
};

// Hooks an engine session implements for the shared host scheduler. Slot indices are
// 0..kHostSlots-1 and map to the engine's per-slot buffers and fences.
class HostSession {
 public:
  virtual ~HostSession() = default;
  // Pack/upload the source pair and submit any pre-pass without waiting for the GPU. `slot` is
  // the ring slot the scheduler's next hostSubmit will use (the first in-between of the pair):
  // engines that stage the current frame per slot pack it for that slot.
  virtual bool hostPreparePair(const HostRequest& req, int slot, std::string& error) = 0;
  // Record and submit the in-between mfIndex into slot without waiting.
  virtual bool hostSubmit(uint32_t mfIndex, int slot, std::string& error) = 0;
  // Wait for slot's GPU work and make its readback buffer visible to the host.
  virtual bool hostWait(int slot, std::string& error) = 0;
  // Unpack the finished slot into req.sink and fill engine-specific result fields.
  virtual bool hostUnpack(const HostRequest& req, int slot, GenerateResult& result,
                          std::string& error) = 0;
  // Wait for and discard every in-flight submission (error recovery, stream change, teardown).
  virtual void hostDrain() = 0;

  // Optional look-ahead: may the scheduler submit the first in-between of pairIndex + 1 right
  // after the last in-between of the current pair (before that frame is waited and unpacked)?
  // Engines without look-ahead data leave this false and get same-pair prefetching only.
  virtual bool hostCanPrefetchNextPair(const HostRequest& req) const {
    (void)req;
    return false;
  }
  // Prepare pair pairIndex + 1 (its previous frame is this pair's current frame, which the engine
  // still holds) and submit its first in-between into slot without waiting. The scheduler then
  // treats pairIndex + 1 as prepared and consumes the pass when that request arrives.
  virtual bool hostPrefetchNextPair(const HostRequest& req, int slot, std::string& error) {
    (void)req;
    (void)slot;
    (void)error;
    return false;
  }
};

class HostScheduler {
 public:
  // Runs one generate request. Fills the timing fields of result from the scheduler's own
  // measurements unless the engine reported its own gpuMs in hostUnpack.
  // Timing accounting (GenerateResult is defined in common/fg_types.h):
  //   uploadMs   = hostPreparePair time, 0 when the pair was already prepared;
  //   evaluateMs = eval0..wait1, i.e. this frame's hostSubmit + any prefetch submission
  //                (next in-between or next pair) + this frame's hostWait, so it includes the
  //                prefetch submission cost as well as the GPU wait;
  //   readbackMs = wait1..tEnd (hostUnpack and engine-reported fields);
  //   wallMs     = whole run() including any stale-prefetch retirement.
  // Returns false and sets error when req.format is null or an engine hook fails.
  bool run(HostSession& engine, const HostRequest& req, GenerateResult& result, std::string& error);
  // Drops any prefetched pass and waits for in-flight work; call before teardown or a new stream.
  // A hostWait failure during reset is recorded in lastResetError() and hostDrain still runs.
  void reset(HostSession& engine);
  // Error text from the hostWait failure seen during the last reset() (empty when none).
  const std::string& lastResetError() const { return lastResetError_; }

 private:
  struct Pending {
    bool valid = false;
    int slot = -1;
    uint64_t streamId = 0;
    int64_t pairIndex = 0;
    uint32_t mfCount = 0;
    uint32_t mfIndex = 0;
    ColorFormat format;
  };
  bool pairValid_ = false;
  uint64_t streamId_ = 0;
  int64_t pairIndex_ = 0;
  uint32_t mfCount_ = 0;
  ColorFormat format_;
  Pending prefetched_;
  int nextSlot_ = 0;
  std::string lastResetError_;
};

}  // namespace fg
