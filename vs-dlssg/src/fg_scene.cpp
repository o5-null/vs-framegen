// Scene measurement for one source pair. See fg_scene.h for what the two numbers mean.

#include "fg_scene.h"

#include "yuv.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace fg {

namespace {

using fg::yuvQuant;
using fg::yuvReadSample;
using fg::YuvQuant;

// Side of the duplicate-detection block on the sampled grid: 8 samples at a 4-pixel step is one
// 32x32-pixel block, the unit the runtime itself reasons about.
constexpr int kBlockSamples = 8;

}  // namespace

SceneMeasure measureScene(const VSAPI* vsapi, const VSFrame* a, const VSFrame* b, int width,
                          int height, const ColorFormat& format) {
  constexpr int step = 4;      // luma sample grid, in pixels
  constexpr int bins = 9;      // orientation bins over 0..pi
  constexpr double minMag = 0.02;      // gradient magnitude gate, luma units
  constexpr double minCoverage = 0.05;  // share of samples that must clear minMag
  constexpr double kPi = 3.14159265358979323846;

  SceneMeasure measure;
  const int cols = (width + step - 1) / step;
  const int rows = (height + step - 1) / step;
  if (cols < 3 || rows < 3) return measure;

  // Both frames' sampled luma, side by side: one allocation per pair.
  const std::size_t count = std::size_t(cols) * std::size_t(rows);
  std::vector<float> lum(count * 2);
  float* la = lum.data();
  float* lb = la + count;
  if (format.isYuv()) {
    const YuvQuant quant = yuvQuant(format.bits, format.fullRange);
    const int bytes = format.bytesPerSample();
    const uint8_t* pa = vsapi->getReadPtr(a, 0);
    const uint8_t* pb = vsapi->getReadPtr(b, 0);
    const std::ptrdiff_t sa = vsapi->getStride(a, 0);
    const std::ptrdiff_t sb = vsapi->getStride(b, 0);
    for (int y = 0; y < rows; ++y) {
      const int sy = (std::min)(y * step, height - 1);
      for (int x = 0; x < cols; ++x) {
        const int sx = (std::min)(x * step, width - 1);
        la[std::size_t(y) * cols + x] = quant.luma(yuvReadSample(pa, sa, sx, sy, bytes));
        lb[std::size_t(y) * cols + x] = quant.luma(yuvReadSample(pb, sb, sx, sy, bytes));
      }
    }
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
    for (int y = 0; y < rows; ++y) {
      const int sy = (std::min)(y * step, height - 1);
      for (int x = 0; x < cols; ++x) {
        const int sx = (std::min)(x * step, width - 1);
        float va = 0.0f;
        float vb = 0.0f;
        for (int plane = 0; plane < 3; ++plane) {
          va += weight[plane] * pa[plane][std::ptrdiff_t(sy) * sa[plane] + sx];
          vb += weight[plane] * pb[plane][std::ptrdiff_t(sy) * sb[plane] + sx];
        }
        la[std::size_t(y) * cols + x] = va;
        lb[std::size_t(y) * cols + x] = vb;
      }
    }
  }

  // Duplicate test first: it is a plain max over blocks, and a repeated frame is also the case
  // where the runtime has nothing to invent.
  for (int by = 0; by < rows; by += kBlockSamples) {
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
      if (m > measure.blockMax) measure.blockMax = m;
    }
  }

  // Orientation histograms over forward differences between neighbouring samples, so the sampling
  // grid doubles as the gradient spacing.
  double histA[bins] = {};
  double histB[bins] = {};
  int coveredA = 0;
  int coveredB = 0;
  const int sampleCount = (cols - 1) * (rows - 1);
  for (int y = 0; y + 1 < rows; ++y) {
    const std::size_t row = std::size_t(y) * cols;
    const std::size_t next = row + cols;
    for (int x = 0; x + 1 < cols; ++x) {
      for (int side = 0; side < 2; ++side) {
        const float* l = side == 0 ? la : lb;
        const double gx = double(l[row + x + 1]) - double(l[row + x]);
        const double gy = double(l[next + x]) - double(l[row + x]);
        const double mag = std::sqrt(gx * gx + gy * gy);
        if (!(mag > minMag)) continue;
        double ang = std::atan2(gy, gx);
        if (ang < 0.0) ang += kPi;  // unsigned: 0..pi, so inverted contrast looks the same
        int idx = int(ang * (double(bins) / kPi));
        if (idx < 0) idx = 0;
        if (idx >= bins) idx = bins - 1;
        (side == 0 ? histA : histB)[idx] += mag;
        (side == 0 ? coveredA : coveredB) += 1;
      }
    }
  }
  // A near-black or flat frame has no directions, only noise: its histogram must not be read as
  // evidence either way. Fades therefore never cut; the runtime blends across them.
  if (sampleCount <= 0 || coveredA < minCoverage * sampleCount ||
      coveredB < minCoverage * sampleCount) {
    measure.hog = 0.0;
    return measure;
  }
  double totalA = 0.0;
  double totalB = 0.0;
  for (int i = 0; i < bins; ++i) {
    totalA += histA[i];
    totalB += histB[i];
  }
  if (totalA <= 1e-8 || totalB <= 1e-8) {
    measure.hog = 0.0;
    return measure;
  }
  double distance = 0.0;
  for (int i = 0; i < bins; ++i) {
    distance += std::fabs(histA[i] / totalA - histB[i] / totalB);
  }
  measure.hog = 0.5 * distance;
  return measure;
}

}  // namespace fg
