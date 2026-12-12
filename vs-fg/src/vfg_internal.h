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
#include <cstdint>
#include <cstdio>
#include <exception>
#include <thread>
#include <vector>

namespace vfg {

// Retag the model DLL import slots (vfg_plugin_pin.cpp). Returns the number of rewritten slots.
int patchIat(HMODULE module);

// One row of float RGB <-> R10G10B10A2 (or RGBA8), w pixels, no padding (vfg_row_pack.cpp).
void packRow(const float* r, const float* g, const float* b, unsigned* out, unsigned w, bool eightBit);
void unpackRow(const unsigned* in, float* r, float* g, float* b, unsigned w, bool eightBit);

// The pack and unpack loops below are pure memory shuffling and one thread only sustains about
// 1 GB/s of it; over the cores the same work is limited by the memory bus instead.
template <typename Fn>
void parallelRows(uint32_t height, Fn fn) {
  // A C++ exception escaping a std::thread is std::terminate, and inside a VapourSynth filter there
  // is nobody to report it to: the process abort()s (the ucrtbase ! abort stack seen after a few
  // minutes of VFG playback). The packing loops only touch POD planes, but a bad_alloc from the
  // per-band scratch vectors is still possible at 4K, so every band runs through one wrapper that
  // logs and lets the frame come out partially written instead of taking the host down.
  std::atomic<bool> failed{false};
  const auto runBand = [&fn, &failed](uint32_t begin, uint32_t end) {
    try {
      fn(begin, end);
    } catch (const std::exception& e) {
      if (!failed.exchange(true))
        std::fprintf(stderr, "[vvfg] parallelRows: band threw %s (frame left partially packed)\n", e.what());
      std::fflush(stderr);
    } catch (...) {
      if (!failed.exchange(true))
        std::fprintf(stderr, "[vvfg] parallelRows: band threw an unknown exception (frame left partially packed)\n");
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
  std::vector<std::thread> pool;
  pool.reserve(threads - 1);
  for (uint32_t t = 1; t < threads; ++t) {
    const uint32_t begin = t * band;
    if (begin >= height) break;
    // No std::min here: windows.h defines a min macro unless NOMINMAX is set.
    const uint32_t end = (begin + band < height) ? begin + band : height;
    pool.emplace_back([&runBand, begin, end] { runBand(begin, end); });
  }
  const uint32_t firstEnd = (band < height) ? band : height;
  runBand(0u, firstEnd);
  for (auto& worker : pool) worker.join();
}

}  // namespace vfg
