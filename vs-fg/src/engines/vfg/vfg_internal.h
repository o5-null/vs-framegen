// Internal declarations shared by vfg_session.cpp and the translation units split out of it.
//
// The CUDA driver subset, the image descriptor and the effect api stay private to vfg_session.cpp;
// only what has to cross a translation unit boundary is declared here. Anything with a body in this
// header is a template (implicitly inline): a plain definition would be handed to the linker once per
// including unit.
#pragma once

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <exception>
#include <functional>
#include <thread>
#include <vector>
#include "common/fg_log.h"

namespace vfg {

// Retag the model DLL import slots (vfg_plugin_pin.cpp). Returns the number of rewritten slots.
int patchIat(HMODULE module);

// Prefix reuse (vfg_reuse.cpp): skip the FrameIndex-independent prefix of the network for the
// later in-betweens of a pair. One state per effect/lane; the hooks live in the model DLL's IAT.
struct EffectReuse;
bool reuseOn();                                  // VFG_REUSE != 0 (default on)
bool reuseResolve();                             // resolve real nvcuda entry points the hooks call
void* reuseHookFor(const char* importName);      // hook to write into an import slot, or null
EffectReuse* reuseCreate(unsigned mode, unsigned width, unsigned height);
void reuseDestroy(EffectReuse* state);
void reuseBeginLoad(EffectReuse* state);         // bracket NvVFX_Load: tracks the model's allocations
void reuseEndLoad(EffectReuse* state);
void reuseResetPair(EffectReuse* state);         // a new pair is bound: its first run must be full
bool reuseBeginRun(EffectReuse* state, void* stream);  // bracket NvVFX_Run; false = plain run
void reuseEndRun(EffectReuse* state, int rc);

namespace detail {

// Persistent band workers shared by the pack/unpack row loops. Spawning a fresh set of threads for
// every frame cost ~1 ms at 16 threads (measured on 4K, 2026-12-17), roughly half of the fused
// unpack itself; these workers are created once per plugin and woken by condition variable. The
// calling thread processes bands too, so a job uses `workers + 1` threads in total. `run` returns
// false when a previous job is still active (re-entrant call) and the caller falls back to
// spawn-per-call threads.
class RowPool {
 public:
  explicit RowPool(unsigned workers) {
    threads_.reserve(workers);
    for (unsigned i = 0; i < workers; ++i) threads_.emplace_back([this] { workerLoop(); });
  }

  ~RowPool() {
    {
      std::lock_guard<std::mutex> lock(startMu_);
      stop_ = true;
      ++generation_;
    }
    startCv_.notify_all();
    for (auto& worker : threads_) {
      if (worker.joinable()) worker.join();
    }
  }

  unsigned workers() const { return static_cast<unsigned>(threads_.size()); }

  bool run(uint32_t tasks, std::function<void(uint32_t)> job) {
    bool expected = false;
    if (!busy_.compare_exchange_strong(expected, true)) return false;
    {
      std::lock_guard<std::mutex> lock(startMu_);
      job_ = std::move(job);
      taskCount_ = tasks;
      next_.store(0, std::memory_order_relaxed);
      {
        std::lock_guard<std::mutex> doneLock(doneMu_);
        done_ = 0;
      }
      ++generation_;
    }
    startCv_.notify_all();
    drain();
    {
      std::unique_lock<std::mutex> lock(doneMu_);
      ++done_;
      doneCv_.wait(lock, [this] { return done_ == threads_.size() + 1; });
    }
    busy_.store(false);
    return true;
  }

 private:
  void drain() {
    for (;;) {
      const uint32_t task = next_.fetch_add(1, std::memory_order_relaxed);
      if (task >= taskCount_) return;
      try {
        job_(task);
      } catch (...) {
        // runBand already logs escaping band exceptions; keep a worker alive regardless.
      }
    }
  }

  void workerLoop() {
    uint64_t seen = 0;
    for (;;) {
      {
        std::unique_lock<std::mutex> lock(startMu_);
        startCv_.wait(lock, [this, seen] { return stop_ || generation_ != seen; });
        if (stop_) return;
        seen = generation_;
      }
      drain();
      {
        std::lock_guard<std::mutex> lock(doneMu_);
        ++done_;
        if (done_ == threads_.size() + 1) doneCv_.notify_all();
      }
    }
  }

  std::vector<std::thread> threads_;
  std::mutex startMu_;
  std::condition_variable startCv_;
  std::mutex doneMu_;
  std::condition_variable doneCv_;
  std::function<void(uint32_t)> job_;
  uint64_t generation_ = 0;
  uint32_t taskCount_ = 0;
  uint32_t done_ = 0;
  bool stop_ = false;
  std::atomic<uint32_t> next_{0};
  std::atomic<bool> busy_{false};
};

inline RowPool& rowPool() {
  static RowPool pool([] {
    unsigned cores = std::thread::hardware_concurrency();
    if (cores == 0) cores = 4;
    const unsigned threads = (cores < 16) ? cores : 16;
    return threads > 1 ? threads - 1 : 0;
  }());
  return pool;
}

}  // namespace detail

// The pack and unpack loops below are pure memory shuffling and one thread only sustains about
// 1 GB/s of it; over the cores the same work is limited by the memory bus instead.
template <typename Fn>
void parallelRows(uint32_t height, Fn fn) {
  // A C++ exception escaping a std::thread is std::terminate, and inside a VapourSynth filter there
  // is nobody to report it to: the process abort()s (the ucrtbase ! abort stack seen after a few
  // minutes of VFG playback). The packing loops only touch POD planes, but a bad_alloc from the
  // per-band scratch vectors is still possible at 4K, so every band runs through one wrapper that
  // logs and lets the frame come out partially packed instead of taking the host down.
  std::atomic<bool> failed{false};
  const auto runBand = [&fn, &failed](uint32_t begin, uint32_t end) {
    try {
      fn(begin, end);
    } catch (const std::exception& e) {
      if (!failed.exchange(true))
        FGLOG_I("vvfg", "parallelRows: band threw %s (frame left partially packed)", e.what());
      std::fflush(stderr);
    } catch (...) {
      if (!failed.exchange(true))
        FGLOG_I("vvfg", "parallelRows: band threw an unknown exception (frame left partially packed)");
      std::fflush(stderr);
    }
  };

  unsigned cores = std::thread::hardware_concurrency();
  if (cores == 0) cores = 4;
  const uint32_t threads = std::min<uint32_t>(cores, 16);
  const uint32_t band = (height + threads - 1) / threads;
  if (threads <= 1 || band < 16) {
    runBand(0u, height);
    return;
  }
  const uint32_t bands = (height + band - 1) / band;
  const auto runBandTask = [&](uint32_t task) {
    const uint32_t begin = task * band;
    const uint32_t end = (begin + band < height) ? begin + band : height;
    runBand(begin, end);
  };
  detail::RowPool& pool = detail::rowPool();
  if (pool.workers() > 0 && pool.run(bands, runBandTask)) return;

  // Fallback for re-entrant or competing callers: spawn a fresh set of threads as before.
  std::vector<std::thread> helpers;
  helpers.reserve(threads - 1);
  for (uint32_t t = 1; t < threads; ++t) {
    const uint32_t begin = t * band;
    if (begin >= height) break;
    // No std::min here: windows.h defines a min macro unless NOMINMAX is set.
    const uint32_t end = (begin + band < height) ? begin + band : height;
    helpers.emplace_back([&runBand, begin, end] { runBand(begin, end); });
  }
  const uint32_t firstEnd = (band < height) ? band : height;
  runBand(0u, firstEnd);
  for (auto& worker : helpers) worker.join();
}
}  // namespace vfg
