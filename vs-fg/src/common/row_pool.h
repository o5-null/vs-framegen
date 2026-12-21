// The row-parallel helper both colour-transfer paths use. A header because each module (DLL) gets
// one pool instance shared by all of its translation units: an inline function's function-local
// static is unique per module, not across module boundaries, so every plugin DLL that includes this
// header starts its own workers (up to 15 each). The pool is intentionally leaked (see get()) so DLL
// unload never joins workers from a static destructor.
#pragma once

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <exception>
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
    // Intentionally leaked: a static object's destructor would run during DLL unload and join the
    // worker threads from there (which can deadlock or touch code already being unmapped). The pool
    // lives for the process lifetime, like vkmfg::ThreadPool in engines/ngx/mfg/vk_dyn.h.
    static RowPool* pool = new RowPool();
    return *pool;
  }

  template <typename Fn>
  void run(uint32_t height, Fn fn) {
    // height == 0 has no rows: do not call fn(0, 0) (a zero-length band can confuse callers that
    // index their row buffers from begin).
    if (height == 0) return;
    unsigned cores = std::thread::hardware_concurrency();
    if (cores == 0) cores = 4;
    const uint32_t threads = std::min<uint32_t>(cores, 16);
    const uint32_t band = (height + threads - 1) / threads;
    // Small pictures (or few rows per worker) are not worth waking the pool: thread wake-up costs
    // more than a few rows of memory shuffling, so below four rows per band the calling thread does
    // the whole job.
    if (threads <= 1 || band < 4) {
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
      remaining_ = 0;  // counts claimed bands not yet finished (incremented on claim)
      error_ = nullptr;
      ++gen_;
    }
    cv_.notify_all();

    const auto recordFailure = [&]() {
      std::lock_guard<std::mutex> lk(m_);
      if (!error_) error_ = std::current_exception();
      // Skip every band not yet claimed: workers check next_ >= bands_ before claiming, so no late
      // worker can pick up a band after run() returns and the captured fn goes away.
      next_ = bands;
    };

    // The caller is one of the workers; leaving one core idle costs more than it saves here.
    for (;;) {
      uint32_t b = 0;
      {
        std::lock_guard<std::mutex> lk(m_);
        if (error_ || next_ >= bands_) break;
        b = next_++;
        ++remaining_;
      }
      const uint32_t begin = b * band;
      // No std::min here: windows.h defines a min macro unless NOMINMAX is set.
      const uint32_t end = (begin + band < height) ? begin + band : height;
      try {
        fn(begin, end);
      } catch (...) {
        recordFailure();
      }
      // Whether the band succeeded or failed, release its claim and wake a waiter on the last one.
      {
        std::lock_guard<std::mutex> lk(m_);
        if (--remaining_ == 0) done_.notify_all();
      }
    }
    // Wait under m_: a band finishing on another thread decrements remaining_ and notifies with m_
    // held, so taking the lock before the predicate cannot miss that notification.
    std::exception_ptr failure;
    {
      std::unique_lock<std::mutex> lk(m_);
      done_.wait(lk, [&] { return remaining_ == 0; });
      failure = error_;
      error_ = nullptr;
      // Every band was either finished or skipped (next_ == bands on both success and failure), so
      // no worker can claim again for this generation; release the captured lambda before the
      // caller's stack frame (which fn references) is gone.
      fn_ = nullptr;
    }
    if (failure) std::rethrow_exception(failure);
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
          // previous job's function. A failed job has next_ == bands, so unclaimed bands are
          // skipped; workers never throw out of std::thread.
          if (gen_ != seen || error_ || next_ >= bands) break;
          b = next_++;
          ++remaining_;
        }
        const uint32_t begin = b * band;
        const uint32_t end = (begin + band < height) ? begin + band : height;
        try {
          fn_(begin, end);
        } catch (...) {
          std::lock_guard<std::mutex> lk(m_);
          if (!error_) error_ = std::current_exception();
          next_ = bands;
        }
        {
          std::lock_guard<std::mutex> lk(m_);
          if (--remaining_ == 0) done_.notify_all();
        }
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
  std::exception_ptr error_;
  bool stop_ = false;
};

template <typename Fn>
void parallelRows(uint32_t height, Fn fn) {
  RowPool::get().run(height, fn);
}
}  // namespace vdlssg
