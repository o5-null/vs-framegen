// The row-parallel helper both colour-transfer paths use. A header because the pool has to be one
// instance per process: an inline function's function-local static is unique across translation
// units, so every caller shares the same worker threads.
#pragma once

#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace vdlssg {
// Row-parallel helper for the float/half shuffling. One thread only sustains about 1 GB/s of this
// work, so the copies used to cost roughly twenty times what the DLSS-G evaluation costs (200 ms
// against 8 ms for a generated 2160p frame). Creating fifteen threads for every upload and every
// readback then added its own few milliseconds, which matters most on short 1080p frames, so the
// workers are started once and kept waiting for a band list.
class RowPool {
 public:
  static RowPool& get() {
    static RowPool pool;
    return pool;
  }

  template <typename Fn>
  void run(uint32_t height, Fn fn) {
    unsigned cores = std::thread::hardware_concurrency();
    if (cores == 0) cores = 4;
    const uint32_t threads = std::min<uint32_t>(cores, 16);
    const uint32_t band = (height + threads - 1) / threads;
    if (threads <= 1 || band < 16) {
      fn(0u, height);
      return;
    }
    // Only one job at a time. Without this a second run() overwrote fn_ while a worker was still
    // draining the previous job's bands, and that worker then called the previous job's captured
    // lambda -- whose stack frame had already returned (an access violation inside the caller).
    std::unique_lock<std::mutex> job(job_);
    const uint32_t bands = (height + band - 1) / band;
    {
      std::lock_guard<std::mutex> lk(m_);
      // The workers copy this std::function, but they only call it while the caller is still
      // inside run(): the caller waits for remaining_ == 0 before returning.
      fn_ = [&fn](uint32_t begin, uint32_t end) { fn(begin, end); };
      band_ = band;
      height_ = height;
      bands_ = bands;
      next_ = 0;
      remaining_ = bands;
      ++gen_;
    }
    cv_.notify_all();

    // The caller is one of the workers; leaving one core idle costs more than it saves here.
    for (;;) {
      uint32_t b = 0;
      {
        std::lock_guard<std::mutex> lk(m_);
        if (next_ >= bands_) break;
        b = next_++;
      }
      const uint32_t begin = b * band;
      // No std::min here: windows.h defines a min macro unless NOMINMAX is set.
      const uint32_t end = (begin + band < height) ? begin + band : height;
      fn(begin, end);
      std::lock_guard<std::mutex> lk(m_);
      if (--remaining_ == 0) done_.notify_all();
    }
    // Waited under m_: a band finishing on another thread decrements remaining_ and notifies with m_
    // held, so taking the lock before the predicate cannot miss that notification.
    std::unique_lock<std::mutex> lk(m_);
    done_.wait(lk, [&] { return remaining_ == 0; });
  }

 private:
  RowPool() {
    unsigned cores = std::thread::hardware_concurrency();
    if (cores == 0) cores = 4;
    // No std::min: windows.h defines a min macro that would eat the call.
    if (cores > 16u) cores = 16u;
    for (unsigned i = 1; i < cores; ++i) workers_.emplace_back([this] { worker(); });
  }

  ~RowPool() {
    {
      std::lock_guard<std::mutex> lk(m_);
      stop_ = true;
    }
    cv_.notify_all();
    for (auto& worker : workers_) worker.join();
  }

  void worker() {
    uint64_t seen = 0;
    for (;;) {
      uint32_t band = 0, bands = 0, height = 0;
      {
        std::unique_lock<std::mutex> lk(m_);
        cv_.wait(lk, [&] { return stop_ || gen_ != seen; });
        if (stop_) return;
        seen = gen_;
        band = band_;
        bands = bands_;
        height = height_;
      }
      for (;;) {
        uint32_t b = 0;
        {
          std::lock_guard<std::mutex> lk(m_);
          // A worker that missed the start of a newer job must not consume its bands with the
          // previous job's function.
          if (gen_ != seen || next_ >= bands) break;
          b = next_++;
        }
        const uint32_t begin = b * band;
        const uint32_t end = (begin + band < height) ? begin + band : height;
        fn_(begin, end);
        std::lock_guard<std::mutex> lk(m_);
        if (--remaining_ == 0) done_.notify_all();
      }
    }
  }

  std::vector<std::thread> workers_;
  // Held for the whole of run(), so two pictures are never laid out in parallel.
  std::mutex job_;
  std::mutex m_;
  std::condition_variable cv_;
  std::condition_variable done_;
  std::function<void(uint32_t, uint32_t)> fn_;
  uint32_t band_ = 0, height_ = 0, bands_ = 0, next_ = 0, remaining_ = 0;
  uint64_t gen_ = 0;
  bool stop_ = false;
};

template <typename Fn>
void parallelRows(uint32_t height, Fn fn) {
  RowPool::get().run(height, fn);
}
}  // namespace vdlssg
