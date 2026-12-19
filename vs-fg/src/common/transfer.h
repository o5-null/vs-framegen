#pragma once
// Transfer functions for the colour pipeline.
//
// Why this exists: frame generation interpolates between two source frames. On SDR the code values
// are (close enough to) proportional to light, so a linear blend is also a linear-light blend. On
// HDR they are not: PQ (ST 2084) and HLG encode a strongly non-linear curve, so blending code values
// produces a midpoint that is visibly darker than the true half-way light level (measured on
// 测试数据\hdr10.mkv: code midpoint 616 vs linear-light midpoint 666 for a 100->1000 nit step).
//
// The fix is the textbook one: decode to linear light, let the engine blend there, and re-encode on
// the way out. This header is the only place the curves live; upload paths call
// `toLinear`/`fromLinear`, so every engine (DLSS, VFG, XeSS) and the mpv bridge shader use the same
// constants.
//
// Encoding ids are the VapourSynth / H.273 transfer_characteristics numbers, which is what the filter
// reads from _Transfer and what the mpv bridge already passes through in vdlssg_bridge_format.

#include <cmath>

namespace fg {

// H.273 transfer_characteristics values used here. Everything else (BT.1886, gamma curves, sRGB)
// keeps the existing code-value blending: those curves differ from linear by far less than PQ does,
// and converting them would also change the SDR look that the HDR work must not touch.
enum : int {
  kTransferUnspecified = 2,
  kTransferPQ = 16,   // ST 2084, HDR10 / HDR10+ / Dolby Vision P8
  kTransferHLG = 18,  // ITU-R BT.2100 HLG
};

// True when the curve is one this module converts. Kept as a single place so the sessions and the
// bridge agree on which transfers are linearised.
inline bool transferIsHdr(int transfer) {
  return transfer == kTransferPQ || transfer == kTransferHLG;
}

// ── PQ / ST 2084 ────────────────────────────────────────────────────────────────────────────────
namespace pq {
constexpr double m1 = 2610.0 / 16384.0;          // 0.1593017578125
constexpr double m2 = 2523.0 / 4096.0 * 128.0;   // 78.84375
constexpr double c1 = 3424.0 / 4096.0;           // 0.8359375
constexpr double c2 = 2413.0 / 4096.0 * 32.0;    // 18.8515625
constexpr double c3 = 2392.0 / 4096.0 * 32.0;    // 18.6875
}  // namespace pq

// Signal [0,1] -> linear light, normalized so 1.0 is 10000 nits. libplacebo keeps the same
// normalisation and divides by the SDR white level only at the display stage, so this matches what
// the rest of mpv sees.
inline float pqToLinear(float n) {
  if (!(n > 0.0f)) return 0.0f;
  if (n > 1.0f) n = 1.0f;
  const double p = std::pow(double(n), 1.0 / pq::m2);
  const double num = p - pq::c1;
  if (num <= 0.0) return 0.0f;
  const double den = pq::c2 - pq::c3 * p;
  if (den <= 0.0) return 1.0f;
  return float(std::pow(num / den, 1.0 / pq::m1));
}

// Linear light (1.0 = 10000 nits) -> signal [0,1].
inline float linearToPq(float y) {
  if (!(y > 0.0f)) return 0.0f;
  if (y > 1.0f) y = 1.0f;
  const double p = std::pow(double(y), pq::m1);
  return float(std::pow((pq::c1 + pq::c2 * p) / (1.0 + pq::c3 * p), pq::m2));
}

// ── HLG / BT.2100 ──────────────────────────────────────────────────────────────────────────────
// HLG is scene-referred: the OETF maps scene linear light into the signal, and the OOTF (system
// gamma) maps scene light to display light. Blending in scene light is the right thing for frame
// generation: it is linear in the scene, and a blend of two scene lights is exactly the intermediate
// scene that the camera would have seen.
namespace hlg {
constexpr float a = 0.17883277f;
constexpr float b = 0.28466892f;  // 1 - 4a
constexpr float c = 0.55991073f;  // 0.5 - a*ln(4a)
}  // namespace hlg

// Signal [0,1] -> scene linear light.
inline float inverseHlgOetf(float x) {
  if (!(x > 0.0f)) return 0.0f;
  if (x <= 0.5f) return x * x / 3.0f;
  const float e = (x - hlg::c) / hlg::a;
  return (std::exp(e) + hlg::b) / 12.0f;
}

// Scene linear light -> signal [0,1].
inline float hlgOetf(float y) {
  if (!(y > 0.0f)) return 0.0f;
  if (y <= 1.0f / 12.0f) return std::sqrt(3.0f * y);
  return hlg::a * std::log(12.0f * y - hlg::b) + hlg::c;
}

// Signal of the given transfer -> linear light in the domain the engine blends in.
inline float toLinear(int transfer, float code) {
  switch (transfer) {
    case kTransferPQ: return pqToLinear(code);
    case kTransferHLG: return inverseHlgOetf(code);
    default: return code;
  }
}

// The inverse of toLinear. Values that fall outside [0,1] in linear light are clamped: an engine
// may overshoot a little at edges, and PQ/HLG have no representation for their negative side.
inline float fromLinear(int transfer, float y) {
  switch (transfer) {
    case kTransferPQ: return linearToPq(y);
    case kTransferHLG: return hlgOetf(y);
    default: return y;
  }
}

}  // namespace fg
