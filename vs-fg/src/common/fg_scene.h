// Scene measurement for one source pair: the cut distance and the duplicate difference.
//
// Split out of frame_gen.cpp because it is the only part of the filter that reads pixels on the
// host: it has its own cost model (1 ms at 1080p, 4 ms at 4K) and its own tuning constants, and it
// is shared by every engine DLL unchanged.

#pragma once

#include "common/fg_types.h"

#include <VapourSynth4.h>

#include <mutex>

namespace fg {

// What one source pair says about a cut and a duplicate pair.
//
// The primary cut detector is still the orientation histogram: gradient *direction* is invariant
// to gain and offset, so a cut replaces the orientation distribution while a flash, a light
// switch, a speed-line effect or a fast pan mostly leaves it alone. A second, luma-based fallback
// catches the cases where the orientation histogram is blind (flat close-ups that fail the
// gradient coverage gate, or two shots with similar edge directions): Pearson correlation and
// mean absolute luma difference, with a near-uniform white frame excluded so a white flash is not
// mistaken for a cut.
//
// hog is the L1/2 distance between the two 9-bin unsigned orientation histograms, each weighted by
// gradient magnitude (0 = same directions, 2 = no bin in common). Measured on real material: true
// cuts 0.17..0.39, specular flashes 0.03..0.07, motion/pans/speed-lines 0.00..0.05, duplicates 0.
//
// blockMax is the largest |luma difference| inside any 32x32-pixel block (luma in [0,1], so one
// 10-bit limited-range code value is 1/876). Two frames under a couple of code values apart
// everywhere are a duplicate pair: the runtime would only reproduce one of them, so the plugin
// copies the source frame instead of paying for an evaluation.
//
// mae and corr are the same sampled luma grid's mean absolute difference and Pearson correlation.
// They are the fallback for cuts whose direction histogram is uninformative: flat close-ups that
// fail the gradient coverage gate, or two shots with similar edge orientation but unrelated luma
// layouts. corr is gain/offset invariant, so a flash or exposure change stays correlated; mae is
// only used together with a low corr, and whiteFlash excludes a frame that is nearly uniform white.
struct SceneMeasure {
  double hog = 0.0;
  double blockMax = 0.0;
  double mae = 0.0;       // mean |lumaA - lumaB| over the sampled grid, in [0,1]
  double corr = 1.0;      // Pearson correlation of the sampled luma, in [-1,1]
  bool whiteFlash = false;
};

// Nearly uniform bright frame: the fallback must not read a white flash as a cut. The stddev
// tolerance is 1e-3 because the GPU sums are float and cancel to ~1e-7 variance on a uniform
// frame; a 10-bit code step is ~1.1e-3, while real textured frames sit far above it.
inline bool isWhiteFlash(double mean, double stddev) {
  return stddev < 1e-3 && mean > 0.9;
}

// Fused cut test shared by every consumer of SceneMeasure. HOG remains the primary detector; the
// fallback tightens with scene_threshold (0.12 is the historical default) and is disabled for
// thresholds <= 0 or >= 1, matching the existing "1.0 turns detection off" convention.
inline bool sceneCutFromMeasure(const SceneMeasure& m, double threshold) {
  if (!(threshold > 0.0) || threshold >= 1.0) return false;
  if (m.hog >= threshold) return true;
  if (m.whiteFlash) return false;
  const double scale = threshold / 0.12;
  const double maeMin = 0.10 * scale;
  const double corrMax = 0.75 / scale;
  return m.mae >= maeMin && m.corr <= corrMax;
}

// Measures all quantities for the pair (a, b) over one sampled luma grid.
//
// Sampling every few pixels keeps the cost at ~1 ms for 1080p and ~4 ms for 4K. YUV reads luma
// only: the chroma planes are subsampled, so walking them on the luma grid steps past their last
// row, and a cut shows in brightness structure anyway. RGBS is planar float, so all three planes
// are read and weighted into luma.
SceneMeasure measureScene(const VSAPI* vsapi, const VSFrame* a, const VSFrame* b, int width,
                          int height, const ColorFormat& format);

// Bounded cache of recent pair measurements, keyed by the pair's first frame number and the
// colour format it was measured under. FrameGen asks for the same source pair once per output slot
// (and the cadence window re-measures neighbouring pairs), so without this every slot pays a full
// measureScene pass. Frame content is immutable for a given number, so entries stay valid across
// seeks; a small ring is enough because consumers only look at the current and neighbouring pairs.
struct SceneMeasureCache {
  static constexpr int kSlots = 4;
  struct Entry {
    int first = -1;
    ColorFormat format;
    SceneMeasure measure;
    bool valid = false;
  };
  std::mutex lock;
  Entry entries[kSlots];
  int next = 0;
};

// Returns the cached measurement for pair (first, first + 1) when present, otherwise measures the
// pair and stores it.
SceneMeasure measureSceneCached(const VSAPI* vsapi, SceneMeasureCache& cache, int first,
                                const VSFrame* a, const VSFrame* b, int width, int height,
                                const ColorFormat& format);

}  // namespace fg
