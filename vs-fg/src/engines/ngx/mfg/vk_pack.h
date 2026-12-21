#pragma once
// CPU helpers for the mfg provider's Vulkan channel: half-float conversion and the persistent
// row-parallel worker pool used by the frame pack/unpack kernels (split out of vk_dyn.h).

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace vdlssg {
namespace vkmfg {

// --- Half float ---------------------------------------------------------------------------------

inline float halfToFloat(uint16_t h) {
  const uint32_t sign = uint32_t(h & 0x8000u) << 16;
  const uint32_t exp = (h >> 10) & 0x1Fu;
  const uint32_t mant = h & 0x3FFu;
  uint32_t bits = 0;
  if (exp == 0) {
    if (mant == 0) {
      bits = sign;
    } else {
      // Subnormal half: normalize.
      uint32_t e = 127 - 15 + 1;
      uint32_t m = mant;
      while ((m & 0x400u) == 0) {
        m <<= 1;
        --e;
      }
      m &= 0x3FFu;
      bits = sign | (e << 23) | (m << 13);
    }
  } else if (exp == 0x1F) {
    bits = sign | 0x7F800000u | (mant << 13);
  } else {
    bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
  }
  float out = 0.0f;
  std::memcpy(&out, &bits, sizeof(out));
  return out;
}

inline uint16_t floatToHalf(float f) {
  uint32_t bits = 0;
  std::memcpy(&bits, &f, sizeof(bits));
  const uint16_t sign = uint16_t((bits >> 16) & 0x8000u);
  const int32_t exp = int32_t((bits >> 23) & 0xFFu) - 127 + 15;
  const uint32_t mant = bits & 0x7FFFFFu;
  if (((bits >> 23) & 0xFFu) == 0xFFu) {
    // Inf or NaN.
    if (mant == 0) return uint16_t(sign | 0x7C00u);
    return uint16_t(sign | 0x7C00u | (mant >> 13) | 1u);
  }
  if (exp <= 0) {
    if (exp < -10) return sign;
    const uint32_t m = (mant | 0x800000u) >> (1 - exp);
    return uint16_t(sign | (m >> 13));
  }
  if (exp >= 0x1F) return uint16_t(sign | 0x7C00u);
  return uint16_t(sign | (uint16_t(exp) << 10) | (mant >> 13));
}

// --- Row parallel helper ------------------------------------------------------------------------

// Persistent worker pool: the per-call thread creation of the first version cost roughly as much
// as the pack/unpack work itself on 1080p frames. The instance is intentionally leaked so its
// worker threads are never joined from a static destructor during DLL unload.
class ThreadPool {
 public:
  static ThreadPool& instance() {
    static ThreadPool* pool = new ThreadPool();
    return *pool;
  }

  // Runs fn(0..jobs-1) on the calling thread and the workers; serialised between callers. A job
  // that throws is captured, the remaining jobs still run, and run() rethrows the first exception
  // once every job finished so job_/active_ never stay stuck on the error path.
  void run(uint32_t jobs, const std::function<void(uint32_t)>& fn) {
    if (jobs == 0) return;
    if (jobs == 1) {
      fn(0);
      return;
    }
    std::lock_guard<std::mutex> runLock(runMu_);
    {
      std::lock_guard<std::mutex> lk(mu_);
      job_ = &fn;
      jobs_ = jobs;
      active_ = jobs;
      next_ = 0;
      firstException_ = nullptr;
      ++generation_;
    }
    cv_.notify_all();
    work();
    std::exception_ptr exception;
    {
      std::unique_lock<std::mutex> lk(mu_);
      cvDone_.wait(lk, [this] { return active_ == 0; });
      job_ = nullptr;
      exception = firstException_;
      firstException_ = nullptr;
    }
    if (exception) std::rethrow_exception(exception);
  }

 private:
  ThreadPool() {
    const uint32_t n = (std::max)(1u, (std::min)(16u, std::thread::hardware_concurrency()));
    workers_.reserve(n > 1 ? n - 1 : 0);
    for (uint32_t i = 1; i < n; ++i) workers_.emplace_back([this] { workerLoop(); });
  }

  void work() {
    for (;;) {
      uint32_t idx = 0;
      {
        std::lock_guard<std::mutex> lk(mu_);
        if (next_ >= jobs_) return;
        idx = next_++;
      }
      try {
        (*job_)(idx);
      } catch (...) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!firstException_) firstException_ = std::current_exception();
      }
      std::lock_guard<std::mutex> lk(mu_);
      if (--active_ == 0) cvDone_.notify_all();
    }
  }

  void workerLoop() {
    uint32_t seen = 0;
    for (;;) {
      {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [this, &seen] { return generation_ != seen; });
        seen = generation_;
      }
      work();
    }
  }

  std::mutex runMu_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::condition_variable cvDone_;
  std::vector<std::thread> workers_;
  const std::function<void(uint32_t)>* job_ = nullptr;
  uint32_t jobs_ = 0;
  uint32_t active_ = 0;
  uint32_t next_ = 0;
  uint32_t generation_ = 0;
  std::exception_ptr firstException_ = nullptr;
};

template <class Fn>
inline void parallelRows(uint32_t rows, Fn&& fn) {
  if (rows == 0) return;
  const uint32_t threads = (std::max)(1u, (std::min)(16u, std::thread::hardware_concurrency()));
  if (rows < 64 || threads <= 1) {
    fn(0u, rows);
    return;
  }
  const uint32_t chunk = (rows + threads - 1) / threads;
  const uint32_t chunks = (rows + chunk - 1) / chunk;
  ThreadPool::instance().run(chunks, [&fn, chunk, rows](uint32_t t) {
    const uint32_t y0 = t * chunk;
    const uint32_t y1 = (std::min)(rows, y0 + chunk);
    fn(y0, y1);
  });
}

}  // namespace vkmfg
}  // namespace vdlssg
