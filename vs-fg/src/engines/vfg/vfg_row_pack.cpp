// The row pack / unpack kernels (float RGB <-> R10G10B10A2 or RGBA8), split out of vfg_session.cpp.
//
// Both are declared in vfg_internal.h: the session's upload() and unpack() call them once per row.

#include "engines/vfg/vfg_internal.h"

#include <immintrin.h>

namespace vfg {

// ---------------------------------------------------------------- pack / unpack kernels
// The two passes over a whole frame that sit outside the model. Both were scalar; at 4K the pack
// alone cost ~5 ms, more than a third of a medium-tier in-between. Eight pixels at a time with AVX2
// (`/arch:AVX2` is already the build's floor) takes the pack to well under a millisecond.
//
// float RGB -> R10G10B10A2, or RGBA8 when eightBit. One row, `w` pixels, no padding.
void packRow(const float* r, const float* g, const float* b, unsigned* out, unsigned w, bool eightBit) {
  const unsigned max = eightBit ? 255u : 1023u;
  const unsigned shift = eightBit ? 8u : 10u;
  const unsigned alpha = eightBit ? 255u : 3u;
  const unsigned alphaShift = eightBit ? 24u : 30u;
  const __m256 vmax = _mm256_set1_ps(static_cast<float>(max));
  const __m256 half = _mm256_set1_ps(0.5f);
  const __m256 zero = _mm256_setzero_ps();
  const __m256 one = _mm256_set1_ps(1.0f);
  const __m256i top = _mm256_set1_epi32(int(max));
  const __m256i low = _mm256_setzero_si256();
  // NaN folds to 0 through maxps' second-operand rule, the same as the scalar "not > 0" test.
  const auto quant = [&](const float* src) {
    const __m256 v = _mm256_min_ps(_mm256_max_ps(_mm256_loadu_ps(src), zero), one);
    const __m256i q = _mm256_cvttps_epi32(_mm256_add_ps(_mm256_mul_ps(v, vmax), half));
    return _mm256_min_epi32(_mm256_max_epi32(q, low), top);
  };
  unsigned x = 0;
  for (; x + 8 <= w; x += 8) {
    const __m256i qr = quant(r + x), qg = quant(g + x), qb = quant(b + x);
    __m256i packed = _mm256_or_si256(qr, _mm256_slli_epi32(qg, int(shift)));
    packed = _mm256_or_si256(packed, _mm256_slli_epi32(qb, int(2 * shift)));
    packed = _mm256_or_si256(packed, _mm256_set1_epi32(int(alpha << alphaShift)));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + x), packed);
  }
  if (x < w) {
    const auto scalar = [&](float v) {
      if (!(v > 0.0f)) return 0u;
      if (v >= 1.0f) return max;
      return static_cast<unsigned>(v * static_cast<float>(max) + 0.5f);
    };
    for (; x < w; x++)
      out[x] = scalar(r[x]) | (scalar(g[x]) << shift) | (scalar(b[x]) << (2 * shift)) | (alpha << alphaShift);
  }
}

// The inverse: R10G10B10A2 (or RGBA8) -> float RGB.
void unpackRow(const unsigned* in, float* r, float* g, float* b, unsigned w, bool eightBit) {
  const unsigned mask = eightBit ? 255u : 1023u;
  const unsigned shift = eightBit ? 8u : 10u;
  const __m256i vmask = _mm256_set1_epi32(int(mask));
  const __m256 scale = _mm256_set1_ps(1.0f / static_cast<float>(mask));
  unsigned x = 0;
  for (; x + 8 <= w; x += 8) {
    const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(in + x));
    const __m256i cr = _mm256_and_si256(v, vmask);
    const __m256i cg = _mm256_and_si256(_mm256_srli_epi32(v, int(shift)), vmask);
    const __m256i cb = _mm256_and_si256(_mm256_srli_epi32(v, int(2 * shift)), vmask);
    _mm256_storeu_ps(r + x, _mm256_mul_ps(_mm256_cvtepi32_ps(cr), scale));
    _mm256_storeu_ps(g + x, _mm256_mul_ps(_mm256_cvtepi32_ps(cg), scale));
    _mm256_storeu_ps(b + x, _mm256_mul_ps(_mm256_cvtepi32_ps(cb), scale));
  }
  const float inv = 1.0f / static_cast<float>(mask);
  for (; x < w; x++) {
    const unsigned v = in[x];
    r[x] = static_cast<float>(v & mask) * inv;
    g[x] = static_cast<float>((v >> shift) & mask) * inv;
    b[x] = static_cast<float>((v >> (2 * shift)) & mask) * inv;
  }
}

}  // namespace vfg
