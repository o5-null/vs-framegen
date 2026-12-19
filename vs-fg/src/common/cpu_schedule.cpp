// cpu_schedule.cpp - Host-side scheduling ring shared by the CPU frame-generation path.
#include "common/cpu_schedule.h"

#include <chrono>

namespace fg {
namespace {

using Clock = std::chrono::steady_clock;

double elapsedMs(Clock::time_point from, Clock::time_point to) {
  return std::chrono::duration<double, std::milli>(to - from).count();
}

}  // namespace

bool HostScheduler::run(HostSession& engine, const HostRequest& req, GenerateResult& result,
                        std::string& error) {
  const Clock::time_point tStart = Clock::now();
  const bool samePair = pairValid_ && streamId_ == req.streamId && pairIndex_ == req.pairIndex &&
                        mfCount_ == req.mfCount && format_.matches(*req.format);

  int outSlot = -1;
  if (prefetched_.valid) {
    const bool match = prefetched_.streamId == req.streamId &&
                       prefetched_.pairIndex == req.pairIndex &&
                       prefetched_.mfCount == req.mfCount && prefetched_.mfIndex == req.mfIndex &&
                       prefetched_.format.matches(*req.format);
    if (match) {
      outSlot = prefetched_.slot;
    } else {
      // Stale pass (stream change, seek, out-of-order request): retire it before the pair's
      // buffers can be overwritten.
      const bool waited = engine.hostWait(prefetched_.slot, error);
      prefetched_.valid = false;
      if (!waited) {
        pairValid_ = false;
        engine.hostDrain();
        return false;
      }
    }
    prefetched_.valid = false;
  }

  double prepareMs = 0.0;
  if (!samePair) {
    const Clock::time_point p0 = Clock::now();
    if (!engine.hostPreparePair(req, error)) {
      pairValid_ = false;
      engine.hostDrain();
      return false;
    }
    prepareMs = elapsedMs(p0, Clock::now());
    pairValid_ = true;
    streamId_ = req.streamId;
    pairIndex_ = req.pairIndex;
    mfCount_ = req.mfCount;
    format_ = *req.format;
  }

  const Clock::time_point eval0 = Clock::now();
  if (outSlot < 0) {
    outSlot = nextSlot_;
    nextSlot_ = (nextSlot_ + 1) % kHostSlots;
    if (!engine.hostSubmit(req.mfIndex, outSlot, error)) {
      pairValid_ = false;
      engine.hostDrain();
      return false;
    }
  }

  // Prefetch the next in-between of the same pair into the other slot before waiting the current
  // one: the GPU evaluates it while the host waits and unpacks the current frame.
  if (req.mfIndex < req.mfCount) {
    const int prefSlot = nextSlot_;
    nextSlot_ = (nextSlot_ + 1) % kHostSlots;
    if (!engine.hostSubmit(req.mfIndex + 1, prefSlot, error)) {
      pairValid_ = false;
      engine.hostDrain();
      return false;
    }
    prefetched_.valid = true;
    prefetched_.slot = prefSlot;
    prefetched_.streamId = req.streamId;
    prefetched_.pairIndex = req.pairIndex;
    prefetched_.mfCount = req.mfCount;
    prefetched_.mfIndex = req.mfIndex + 1;
    prefetched_.format = *req.format;
  }

  const Clock::time_point wait0 = Clock::now();
  if (!engine.hostWait(outSlot, error)) {
    pairValid_ = false;
    prefetched_.valid = false;
    engine.hostDrain();
    return false;
  }
  const Clock::time_point wait1 = Clock::now();

  result.gpuMs = 0.0;  // hostUnpack may report the engine's own GPU time
  if (!engine.hostUnpack(req, outSlot, result, error)) {
    pairValid_ = false;
    prefetched_.valid = false;
    engine.hostDrain();
    return false;
  }
  const Clock::time_point tEnd = Clock::now();

  result.uploadMs = prepareMs;
  result.evaluateMs = elapsedMs(eval0, wait1);
  result.readbackMs = elapsedMs(wait1, tEnd);
  if (result.gpuMs <= 0.0) result.gpuMs = result.evaluateMs;
  result.wallMs = elapsedMs(tStart, tEnd);
  return true;
}

void HostScheduler::reset(HostSession& engine) {
  std::string ignored;
  if (prefetched_.valid) {
    engine.hostWait(prefetched_.slot, ignored);
    prefetched_.valid = false;
  }
  pairValid_ = false;
  nextSlot_ = 0;
  engine.hostDrain();
}

}  // namespace fg
