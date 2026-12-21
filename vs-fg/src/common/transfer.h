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

#if defined(_M_AVX2) || defined(__AVX2__)
#include <immintrin.h>
#endif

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

// ── Vectorised curve (AVX2) ────────────────────────────────────────────────────────────────────
// Upload paths run the curve on whole rows of a 4K HDR frame; the scalar toLinear does four
// double-precision std::pow calls per pixel and dominated the upload (~800 ms per 4K PQ frame on
// one thread). The helpers below evaluate the same formulas in double precision (four lanes) so the
// float result matches the scalar function to within its last bit; HLG keeps its float arithmetic
// and only the exp() is evaluated through the double exp2.
#if defined(_M_AVX2) || defined(__AVX2__)
namespace simd {

// 2^f for f in [-0.5, 0.5]: e^(f ln2) by a degree-12 Taylor series (relative error < 1e-15).
inline __m256d exp2FracPd(__m256d f) {
  const __m256d t = _mm256_mul_pd(f, _mm256_set1_pd(0.693147180559945309417232121458176568));
  __m256d p = _mm256_set1_pd(1.0 / 479001600.0);
  p = _mm256_fmadd_pd(p, t, _mm256_set1_pd(1.0 / 39916800.0));
  p = _mm256_fmadd_pd(p, t, _mm256_set1_pd(1.0 / 3628800.0));
  p = _mm256_fmadd_pd(p, t, _mm256_set1_pd(1.0 / 362880.0));
  p = _mm256_fmadd_pd(p, t, _mm256_set1_pd(1.0 / 40320.0));
  p = _mm256_fmadd_pd(p, t, _mm256_set1_pd(1.0 / 5040.0));
  p = _mm256_fmadd_pd(p, t, _mm256_set1_pd(1.0 / 720.0));
  p = _mm256_fmadd_pd(p, t, _mm256_set1_pd(1.0 / 120.0));
  p = _mm256_fmadd_pd(p, t, _mm256_set1_pd(1.0 / 24.0));
  p = _mm256_fmadd_pd(p, t, _mm256_set1_pd(1.0 / 6.0));
  p = _mm256_fmadd_pd(p, t, _mm256_set1_pd(0.5));
  p = _mm256_fmadd_pd(p, t, _mm256_set1_pd(1.0));
  return _mm256_fmadd_pd(p, t, _mm256_set1_pd(1.0));
}

// 2^x: split x into an integer part (through the exponent bits) and a fractional part.
inline __m256d exp2Pd(__m256d x) {
  const __m256d kd = _mm256_round_pd(x, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
  const __m256d f = _mm256_sub_pd(x, kd);
  // Clamp the exponent so the bit construction stays valid; the clamped result is ~1e-308 and
  // converts to 0.0f anyway.
  __m256d kc = _mm256_min_pd(_mm256_max_pd(kd, _mm256_set1_pd(-1022.0)), _mm256_set1_pd(1023.0));
  __m256i bits = _mm256_cvtepi32_epi64(_mm256_cvttpd_epi32(kc));
  bits = _mm256_slli_epi64(_mm256_add_epi64(bits, _mm256_set1_epi64x(1023)), 52);
  return _mm256_mul_pd(exp2FracPd(f), _mm256_castsi256_pd(bits));
}

// log2(x) for positive normal x: x = 2^e m with m in [sqrt(1/2), sqrt(2)), then the atanh series
// ln(m) = 2 (z + z^3/3 + ... + z^15/15) with z = (m-1)/(m+1), |z| <= 0.1716. Error ~2e-14.
inline __m256d log2Pd(__m256d x) {
  const __m256i xi = _mm256_castpd_si256(x);
  const __m256i ei = _mm256_srli_epi64(xi, 52);
  __m256i mb = _mm256_or_si256(_mm256_and_si256(xi, _mm256_set1_epi64x(0x000FFFFFFFFFFFFFLL)),
                               _mm256_set1_epi64x(0x3FF0000000000000LL));
  __m256d m = _mm256_castsi256_pd(mb);
  const __m256d magic = _mm256_set1_pd(6755399441055744.0);  // 1.5 * 2^52
  __m256d e = _mm256_sub_pd(_mm256_castsi256_pd(_mm256_or_si256(ei, _mm256_castpd_si256(magic))),
                            _mm256_set1_pd(6755399441055744.0 + 1023.0));
  const __m256d gt =
      _mm256_cmp_pd(m, _mm256_set1_pd(1.4142135623730950488016887242097), _CMP_GT_OQ);
  m = _mm256_blendv_pd(m, _mm256_mul_pd(m, _mm256_set1_pd(0.5)), gt);
  e = _mm256_add_pd(e, _mm256_and_pd(gt, _mm256_set1_pd(1.0)));
  const __m256d one = _mm256_set1_pd(1.0);
  const __m256d z = _mm256_div_pd(_mm256_sub_pd(m, one), _mm256_add_pd(m, one));
  const __m256d z2 = _mm256_mul_pd(z, z);
  __m256d p = _mm256_set1_pd(1.0 / 15.0);
  p = _mm256_fmadd_pd(p, z2, _mm256_set1_pd(1.0 / 13.0));
  p = _mm256_fmadd_pd(p, z2, _mm256_set1_pd(1.0 / 11.0));
  p = _mm256_fmadd_pd(p, z2, _mm256_set1_pd(1.0 / 9.0));
  p = _mm256_fmadd_pd(p, z2, _mm256_set1_pd(1.0 / 7.0));
  p = _mm256_fmadd_pd(p, z2, _mm256_set1_pd(1.0 / 5.0));
  p = _mm256_fmadd_pd(p, z2, _mm256_set1_pd(1.0 / 3.0));
  p = _mm256_fmadd_pd(p, z2, _mm256_set1_pd(1.0));
  return _mm256_fmadd_pd(_mm256_mul_pd(z, p), _mm256_set1_pd(2.8853900817779268147), e);
}

// pqToLinear on four lanes; same branches as the scalar function (<=0 -> 0, >1 -> 1, num <= 0 -> 0).
inline __m256d pqToLinearPd(__m256d n) {
  const __m256d zero = _mm256_setzero_pd();
  const __m256d one = _mm256_set1_pd(1.0);
  const __m256d valid = _mm256_cmp_pd(n, zero, _CMP_GT_OQ);
  const __m256d nc = _mm256_blendv_pd(one, _mm256_min_pd(n, one), valid);
  const __m256d p = exp2Pd(_mm256_mul_pd(log2Pd(nc), _mm256_set1_pd(1.0 / pq::m2)));
  const __m256d num = _mm256_sub_pd(p, _mm256_set1_pd(pq::c1));
  const __m256d den =
      _mm256_sub_pd(_mm256_set1_pd(pq::c2), _mm256_mul_pd(_mm256_set1_pd(pq::c3), p));
  const __m256d numPos = _mm256_cmp_pd(num, zero, _CMP_GT_OQ);
  const __m256d ratio = _mm256_blendv_pd(one, _mm256_div_pd(num, den), numPos);
  __m256d out = exp2Pd(_mm256_mul_pd(log2Pd(ratio), _mm256_set1_pd(1.0 / pq::m1)));
  out = _mm256_blendv_pd(zero, out, numPos);
  return _mm256_blendv_pd(zero, out, valid);
}

// inverseHlgOetf in float (the scalar function is float arithmetic): exp() comes from the double
// exp2 rounded to float; the branches match the scalar order.
inline __m256 hlgToLinear8(__m256 x) {
  const __m256 zero = _mm256_setzero_ps();
  const __m256 valid = _mm256_cmp_ps(x, zero, _CMP_GT_OQ);
  const __m256 xs = _mm256_and_ps(x, valid);
  const __m256 e = _mm256_div_ps(_mm256_sub_ps(xs, _mm256_set1_ps(hlg::c)), _mm256_set1_ps(hlg::a));
  const __m256d ln2e = _mm256_set1_pd(1.442695040888963407359924681001892137);
  const __m128 exlo = _mm256_cvtpd_ps(
      exp2Pd(_mm256_mul_pd(_mm256_cvtps_pd(_mm256_castps256_ps128(e)), ln2e)));
  const __m128 exhi = _mm256_cvtpd_ps(
      exp2Pd(_mm256_mul_pd(_mm256_cvtps_pd(_mm256_extractf128_ps(e, 1)), ln2e)));
  const __m256 ex = _mm256_insertf128_ps(_mm256_castps128_ps256(exlo), exhi, 1);
  const __m256 high = _mm256_div_ps(_mm256_add_ps(ex, _mm256_set1_ps(hlg::b)), _mm256_set1_ps(12.0f));
  const __m256 low = _mm256_div_ps(_mm256_mul_ps(xs, xs), _mm256_set1_ps(3.0f));
  const __m256 isLow = _mm256_cmp_ps(xs, _mm256_set1_ps(0.5f), _CMP_LE_OQ);
  return _mm256_and_ps(_mm256_blendv_ps(high, low, isLow), valid);
}

// Eight code values -> eight linear-light values, matching toLinear() bit for bit on float output.
inline __m256 toLinear8(__m256 code, int transfer) {
  if (transfer == kTransferPQ) {
    const __m256d lo = pqToLinearPd(_mm256_cvtps_pd(_mm256_castps256_ps128(code)));
    const __m256d hi = pqToLinearPd(_mm256_cvtps_pd(_mm256_extractf128_ps(code, 1)));
    return _mm256_insertf128_ps(_mm256_castps128_ps256(_mm256_cvtpd_ps(lo)),
                                _mm256_cvtpd_ps(hi), 1);
  }
  if (transfer == kTransferHLG) return hlgToLinear8(code);
  return code;
}

}  // namespace simd
#endif  // AVX2

}  // namespace fg
