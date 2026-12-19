// Scene measurement for one source pair: the cut distance and the duplicate difference.
//
// Split out of frame_gen.cpp because it is the only part of the filter that reads pixels on the
// host: it has its own cost model (1 ms at 1080p, 4 ms at 4K) and its own tuning constants, and it
// is shared by every engine DLL unchanged.

#pragma once

#include "common/fg_types.h"

#include <VapourSynth4.h>

namespace fg {

// What one source pair says about a cut, measured without comparing brightness levels.
//
// A brightness difference cannot tell a cut from a flash, a light switch, a speed-line effect or a
// fast pan: all of them change the levels while the picture stays the same shot, and a threshold
// that catches cuts then has to hold on every effect too. Gradient *direction*, however, is
// invariant to gain and offset, so what survives is the structure: a cut replaces the orientation
// histogram, and everything else leaves it alone.
//
// hog is the L1/2 distance between the two 9-bin unsigned orientation histograms, each weighted by
// gradient magnitude (0 = same directions, 2 = no bin in common). Measured on real material: true
// cuts 0.17..0.39, specular flashes 0.03..0.07, motion/pans/speed-lines 0.00..0.05, duplicates 0.
//
// blockMax is the largest |luma difference| inside any 32x32-pixel block (luma in [0,1], so one
// 10-bit limited-range code value is 1/876). Two frames under a couple of code values apart
// everywhere are a duplicate pair: the runtime would only reproduce one of them, so the plugin
// copies the source frame instead of paying for an evaluation.
struct SceneMeasure {
  double hog = 0.0;
  double blockMax = 0.0;
};

// Measures both quantities for the pair (a, b) in one pass over a sampled luma grid.
//
// Sampling every few pixels keeps the cost at ~1 ms for 1080p and ~4 ms for 4K. YUV reads luma
// only: the chroma planes are subsampled, so walking them on the luma grid steps past their last
// row, and a cut shows in brightness structure anyway. RGBS is planar float, so all three planes
// are read and weighted into luma.
SceneMeasure measureScene(const VSAPI* vsapi, const VSFrame* a, const VSFrame* b, int width,
                          int height, const ColorFormat& format);

}  // namespace fg
