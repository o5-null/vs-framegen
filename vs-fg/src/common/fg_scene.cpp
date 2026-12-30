// Scene measurement for one source pair. See fg_scene.h for what the two numbers mean.

#include "common/fg_scene.h"

#include "common/row_pool.h"
#include "common/yuv.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <mutex>
#include <vector>

namespace fg {

namespace {

using fg::yuvQuant;
using fg::yuvReadSample;
using fg::YuvQuant;

// Side of the duplicate-detection block on the sampled grid: 8 samples at a 4-pixel step is one
// 32x32-pixel block, the unit the runtime itself reasons about.
constexpr int kBlockSamples = 8;

// Orientation bins over 0..pi, and the four tangent boundaries that separate them.
constexpr int kBins = 9;
constexpr double kPi = 3.14159265358979323846;

// Bin of the unsigned gradient direction without an atan2 call per sample.
//
// The old expression was `ang = atan2(gy, gx); if (ang < 0) ang += pi; int(ang * bins/pi)`, so the
// bins are separated at k*pi/9: a bin is the number of boundaries the angle has passed. With the
// angle mirrored into [0, pi] and the tangent monotone on each half, counting `gy >= gx * tan(k*pi
// /9)` (positive gx) or `gy <= -gx * tan(k*pi/9)` (negative gx) lands on the same bin. `tanBin` is
// built once per call by the caller so the hot loop only multiplies.
inline int orientationBin(double gx, double gy, const double* tanBin) {
  // atan2(-0.0, x) returns -0.0 for a positive x and -pi otherwise; the shift turns both into
  // exactly 0, so a negative zero reads as bin 0 while the same direction with a positive zero
  // reads as pi and bin 8. Cheap to keep, and the histogram feeds a threshold.
  if (gy == 0.0 && std::signbit(gy)) return 0;
  if (gy < 0.0) {  // + pi: unsigned direction, so inverted contrast looks the same
    gx = -gx;
    gy = -gy;
  }
  if (gx > 0.0) {  // [0, pi/2): the first five bins
    int bin = 0;
    for (int k = 1; k <= 4; ++k) bin += (gy >= gx * tanBin[k]) ? 1 : 0;
    return bin;
  }
  if (gx < 0.0) {  // (pi/2, pi]: the last five bins
    const double left = -gx;
    int bin = 4;
    for (int k = 4; k >= 1; --k) bin += (gy <= left * tanBin[k]) ? 1 : 0;
    return bin;
  }
  return 4;  // gx == 0: exactly pi/2, which the truncation puts in bin 4
}

// What one row band accumulates. Each band keeps its own, so no two threads write the same doubles
// and the result does not depend on which band finished first except for the order of the final
// adds (double sums in a different order differ in the last bits, which the cut threshold never
// sees; the max and the counts are exact).
struct SceneAcc {
  double hist[2][kBins] = {};
  int covered[2] = {};
  double blockMax = 0.0;
  double sumA = 0.0, sumB = 0.0;
  double sumA2 = 0.0, sumB2 = 0.0;
  double sumAB = 0.0, sumAbsDiff = 0.0;
  void mergeInto(SceneAcc& out) const {
    for (int side = 0; side < 2; ++side) {
      for (int i = 0; i < kBins; ++i) out.hist[side][i] += hist[side][i];
      out.covered[side] += covered[side];
    }
    if (blockMax > out.blockMax) out.blockMax = blockMax;
    out.sumA += sumA;
    out.sumB += sumB;
    out.sumA2 += sumA2;
    out.sumB2 += sumB2;
    out.sumAB += sumAB;
    out.sumAbsDiff += sumAbsDiff;
  }
};

// Sampled luma for one pair: two grids of `count` floats side by side. A fresh 4 MB buffer per pair
// pays a zero-fill and its first pages on every measurement, but a buffer per thread is worse:
// VapourSynth hands successive frames to every worker in its pool (24 of them here), so at 4K that
// would park one 4 MB allocation on each while only a couple of calls are ever in flight. A small
// free list keeps the memory bounded and still avoids the fill.
struct LumaScratchPool {
  // Enough for a few filters measuring side by side; a call beyond that just gets its own buffer.
  static constexpr std::size_t kKeep = 4;
  std::mutex lock;
  std::vector<std::vector<float>> free;
  static LumaScratchPool& get() {
    static LumaScratchPool pool;
    return pool;
  }
};

// Holds one scratch buffer for the length of a call and hands it back to the pool on the way out.
class LumaScratchLease {
 public:
  explicit LumaScratchLease(std::size_t need) {
    LumaScratchPool& pool = LumaScratchPool::get();
    {
      std::lock_guard<std::mutex> lk(pool.lock);
      if (!pool.free.empty()) {
        buffer_ = std::move(pool.free.back());
        pool.free.pop_back();
      }
    }
    // resize only fills what is new, and every element is overwritten below.
    if (buffer_.size() < need) buffer_.resize(need);
  }
  ~LumaScratchLease() {
    LumaScratchPool& pool = LumaScratchPool::get();
    std::lock_guard<std::mutex> lk(pool.lock);
    if (pool.free.size() < LumaScratchPool::kKeep) pool.free.push_back(std::move(buffer_));
  }
  LumaScratchLease(const LumaScratchLease&) = delete;
  LumaScratchLease& operator=(const LumaScratchLease&) = delete;
  float* data() { return buffer_.data(); }

 private:
  std::vector<float> buffer_;
};

}  // namespace

SceneMeasure measureScene(const VSAPI* vsapi, const VSFrame* a, const VSFrame* b, int width,
                          int height, const ColorFormat& format) {
  constexpr int step = 4;      // luma sample grid, in pixels
  constexpr double minMag = 0.02;      // gradient magnitude gate, luma units
  constexpr double minCoverage = 0.05;  // share of samples that must clear minMag

  SceneMeasure measure;
  const int cols = (width + step - 1) / step;
  const int rows = (height + step - 1) / step;
  if (cols < 3 || rows < 3) return measure;

  // Both frames' sampled luma, side by side, out of the shared scratch pool.
  const std::size_t count = std::size_t(cols) * std::size_t(rows);
  LumaScratchLease scratch(count * 2);
  float* la = scratch.data();
  float* lb = la + count;
  // Rows are the natural unit: the sampling pass reads the source and writes disjoint rows, and a
  // live VSFrame is immutable, so no band needs a lock around its reads.
  const uint32_t bandRows = uint32_t(rows);
  if (format.isYuv()) {
    const YuvQuant quant = yuvQuant(format.bits, format.fullRange);
    const int bytes = format.bytesPerSample();
    // The plane pointers are taken here, on the thread that owns the VSAPI call; the workers below
    // only read through them.
    const uint8_t* pa = vsapi->getReadPtr(a, 0);
    const uint8_t* pb = vsapi->getReadPtr(b, 0);
    const std::ptrdiff_t sa = vsapi->getStride(a, 0);
    const std::ptrdiff_t sb = vsapi->getStride(b, 0);
    vdlssg::parallelRows(bandRows, [&](uint32_t y0, uint32_t y1) {
      for (uint32_t y = y0; y < y1; ++y) {
        const int sy = (std::min)(int(y) * step, height - 1);
        const std::size_t base = std::size_t(y) * std::size_t(cols);
        for (int x = 0; x < cols; ++x) {
          const int sx = (std::min)(x * step, width - 1);
          la[base + std::size_t(x)] = quant.luma(yuvReadSample(pa, sa, sx, sy, bytes));
          lb[base + std::size_t(x)] = quant.luma(yuvReadSample(pb, sb, sx, sy, bytes));
        }
      }
    });
  } else {
    constexpr float weight[3] = {0.2126f, 0.7152f, 0.0722f};
    const float* pa[3];
    const float* pb[3];
    ptrdiff_t sa[3];
    ptrdiff_t sb[3];
    for (int plane = 0; plane < 3; ++plane) {
      pa[plane] = reinterpret_cast<const float*>(vsapi->getReadPtr(a, plane));
      pb[plane] = reinterpret_cast<const float*>(vsapi->getReadPtr(b, plane));
      sa[plane] = vsapi->getStride(a, plane) / sizeof(float);
      sb[plane] = vsapi->getStride(b, plane) / sizeof(float);
    }
    vdlssg::parallelRows(bandRows, [&](uint32_t y0, uint32_t y1) {
      for (uint32_t y = y0; y < y1; ++y) {
        const int sy = (std::min)(int(y) * step, height - 1);
        const std::size_t base = std::size_t(y) * std::size_t(cols);
        for (int x = 0; x < cols; ++x) {
          const int sx = (std::min)(x * step, width - 1);
          float va = 0.0f;
          float vb = 0.0f;
          for (int plane = 0; plane < 3; ++plane) {
            va += weight[plane] * pa[plane][std::ptrdiff_t(sy) * sa[plane] + sx];
            vb += weight[plane] * pb[plane][std::ptrdiff_t(sy) * sb[plane] + sx];
          }
          la[base + std::size_t(x)] = va;
          lb[base + std::size_t(x)] = vb;
        }
      }
    });
  }

  // One pass over the bands decides all numbers. The duplicate test comes first because it is a
  // plain max over blocks: a band therefore evaluates the blocks that straddle its edges as well,
  // which recomputes a few rows without changing the answer. The luma sums are accumulated in a
  // separate exact-row loop so overlapping block edges never double-count them.
  const double tanBin[5] = {0.0,
                            std::tan(kPi / 9.0),
                            std::tan(2.0 * kPi / 9.0),
                            std::tan(3.0 * kPi / 9.0),
                            std::tan(4.0 * kPi / 9.0)};
  SceneAcc total;
  {
    // Each band merges its own counters once, at its end: at most sixteen short critical sections
    // per pair, and no assumption about how the pool splits the rows.
    std::mutex mergeLock;
    vdlssg::parallelRows(bandRows, [&](uint32_t y0, uint32_t y1) {
      SceneAcc acc;
      const int firstBlock = int(y0) - int(y0) % kBlockSamples;
      for (int by = firstBlock; by < int(y1); by += kBlockSamples) {
        const int yEnd = (std::min)(by + kBlockSamples, rows);
        for (int bx = 0; bx < cols; bx += kBlockSamples) {
          const int xEnd = (std::min)(bx + kBlockSamples, cols);
          double m = 0.0;
          for (int y = by; y < yEnd; ++y) {
            const std::size_t base = std::size_t(y) * cols;
            for (int x = bx; x < xEnd; ++x) {
              const double d = std::fabs(double(la[base + x]) - double(lb[base + x]));
              if (d > m) m = d;
            }
          }
          if (m > acc.blockMax) acc.blockMax = m;
        }
      }
      // Global luma statistics over the exact band rows (the block pass above may overlap a row
      // shared with the previous band, which is harmless for a max but would double-count sums).
      for (uint32_t y = y0; y < y1; ++y) {
        const std::size_t base = std::size_t(y) * std::size_t(cols);
        for (int x = 0; x < cols; ++x) {
          const double a = double(la[base + std::size_t(x)]);
          const double b = double(lb[base + std::size_t(x)]);
          acc.sumA += a;
          acc.sumB += b;
          acc.sumA2 += a * a;
          acc.sumB2 += b * b;
          acc.sumAB += a * b;
          acc.sumAbsDiff += std::fabs(a - b);
        }
      }
      // Orientation histograms over forward differences between neighbouring samples, so the
      // sampling grid doubles as the gradient spacing. Row y reads row y + 1, which the sampling
      // pass above has already written for every band.
      const uint32_t yLast = (y1 < bandRows - 1) ? y1 : uint32_t(rows - 1);
      for (uint32_t y = y0; y < yLast; ++y) {
        const std::size_t row = std::size_t(y) * std::size_t(cols);
        const std::size_t next = row + std::size_t(cols);
        for (int x = 0; x + 1 < cols; ++x) {
          for (int side = 0; side < 2; ++side) {
            const float* l = side == 0 ? la : lb;
            const double gx = double(l[row + x + 1]) - double(l[row + x]);
            const double gy = double(l[next + x]) - double(l[row + x]);
            const double mag = std::sqrt(gx * gx + gy * gy);
            if (!(mag > minMag)) continue;
            const int idx = orientationBin(gx, gy, tanBin);
            acc.hist[side][idx] += mag;
            acc.covered[side] += 1;
          }
        }
      }
      std::lock_guard<std::mutex> lk(mergeLock);
      acc.mergeInto(total);
    });
  }
  measure.blockMax = total.blockMax;
  // Correlation / MAE are computed before the HOG coverage gate: flat close-ups fail that gate
  // while still being clear cuts, and the fallback needs their luma statistics.
  const double nSamples = double(cols) * double(rows);
  const double meanA = total.sumA / nSamples;
  const double meanB = total.sumB / nSamples;
  const double varA = std::max(0.0, total.sumA2 / nSamples - meanA * meanA);
  const double varB = std::max(0.0, total.sumB2 / nSamples - meanB * meanB);
  const double stdA = std::sqrt(varA);
  const double stdB = std::sqrt(varB);
  const double cov = total.sumAB / nSamples - meanA * meanB;
  measure.mae = total.sumAbsDiff / nSamples;
  measure.whiteFlash = isWhiteFlash(meanA, stdA) || isWhiteFlash(meanB, stdB);
  if (stdA < 1e-6 || stdB < 1e-6)
    measure.corr = std::fabs(meanA - meanB) < 1e-6 ? 1.0 : 0.0;
  else
    measure.corr = std::clamp(cov / (stdA * stdB), -1.0, 1.0);
  const int sampleCount = (cols - 1) * (rows - 1);
  // A near-black or flat frame has no directions, only noise: its histogram must not be read as
  // evidence either way. Fades therefore never cut; the runtime blends across them.
  if (sampleCount <= 0 || total.covered[0] < minCoverage * sampleCount ||
      total.covered[1] < minCoverage * sampleCount) {
    measure.hog = 0.0;
    return measure;
  }
  double totalA = 0.0;
  double totalB = 0.0;
  for (int i = 0; i < kBins; ++i) {
    totalA += total.hist[0][i];
    totalB += total.hist[1][i];
  }
  if (totalA <= 1e-8 || totalB <= 1e-8) {
    measure.hog = 0.0;
    return measure;
  }
  double distance = 0.0;
  for (int i = 0; i < kBins; ++i) {
    distance += std::fabs(total.hist[0][i] / totalA - total.hist[1][i] / totalB);
  }
  measure.hog = 0.5 * distance;
  return measure;
}

SceneMeasure measureSceneCached(const VSAPI* vsapi, SceneMeasureCache& cache, int first,
                                const VSFrame* a, const VSFrame* b, int width, int height,
                                const ColorFormat& format) {
  {
    std::lock_guard<std::mutex> lk(cache.lock);
    for (const auto& e : cache.entries) {
      if (e.valid && e.first == first && e.format.matches(format)) return e.measure;
    }
  }
  const SceneMeasure m = measureScene(vsapi, a, b, width, height, format);
  {
    std::lock_guard<std::mutex> lk(cache.lock);
    // Another worker may have measured the same pair while this one was running: keep the first
    // stored value and skip the write.
    for (const auto& e : cache.entries) {
      if (e.valid && e.first == first && e.format.matches(format)) return e.measure;
    }
    SceneMeasureCache::Entry& slot = cache.entries[cache.next];
    cache.next = (cache.next + 1) % SceneMeasureCache::kSlots;
    slot.first = first;
    slot.format = format;
    slot.measure = m;
    slot.valid = true;
  }
  return m;
}

}  // namespace fg
