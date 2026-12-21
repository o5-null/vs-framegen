// Row pack/unpack for the colour upload and readback buffers: RGBA half in and out, and the
// 8/10-bit expansion used when the frame is narrower than the buffer.
// Lives in a header because both transfer paths need it -- fg_io.cpp (the filter's own readback)
// and ngx_session.cpp (the DLSS-G/XeSS-FG readback) carried byte-identical copies that would
// drift apart the first time one of them was tuned.
#pragma once

#include <immintrin.h>

#include <cstdint>

#include "d3d12/d3d12_ctx.h"  // floatToHalfFast

namespace vdlssg {
// Two RGBA half pixels (one 16-byte load) -> r0 g0 b0 a0 r1 g1 b1 a1. The half conversion is the
// expensive part; doing two pixels at once halves it on the 4:2:0 path.
inline void loadRgba2(const uint16_t* src, float out[8]) {
#if defined(_M_AVX2) || defined(__AVX2__)
  _mm256_storeu_ps(out, half8ToFloat8(src));
#else
  for (int i = 0; i < 8; ++i) out[i] = halfToFloatFast(src[i]);
#endif
}

// Four RGBA half pixels (one 32-byte load) -> planar float. The stack array is L1-resident and lets
// the compiler turn the channel picks into cheap moves.
inline void unpackRgba4(const uint16_t* src, float* r, float* g, float* b) {
  float t[16];
#if defined(_M_AVX2) || defined(__AVX2__)
  const __m256i h = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src));
  _mm256_storeu_ps(t, _mm256_cvtph_ps(_mm256_castsi256_si128(h)));
  _mm256_storeu_ps(t + 8, _mm256_cvtph_ps(_mm256_extracti128_si256(h, 1)));
#else
  for (int i = 0; i < 16; ++i) t[i] = halfToFloatFast(src[i]);
#endif
  for (int i = 0; i < 4; ++i) {
    r[i] = t[i * 4 + 0];
    g[i] = t[i * 4 + 1];
    b[i] = t[i * 4 + 2];
  }
}

// Planar float -> four RGBA half pixels (A = 1). The AVX2 branch builds the two 8-float vectors
// straight into registers: going through a `t[16]` array and reloading it cost as much as the
// half conversion itself (2.2 ms vs 1.0 ms for a 2160p picture in the bench_pack benchmark).
inline void packRgba4(const float* r, const float* g, const float* b, uint16_t* dst) {
#if defined(_M_AVX2) || defined(__AVX2__)
  const __m256 a = _mm256_setr_ps(r[0], g[0], b[0], 1.0f, r[1], g[1], b[1], 1.0f);
  const __m256 c = _mm256_setr_ps(r[2], g[2], b[2], 1.0f, r[3], g[3], b[3], 1.0f);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(dst),
                   _mm256_cvtps_ph(a, _MM_FROUND_TO_NEAREST_INT));
  _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 8),
                   _mm256_cvtps_ph(c, _MM_FROUND_TO_NEAREST_INT));
#else
  float t[16];
  for (int i = 0; i < 4; ++i) {
    t[i * 4 + 0] = r[i];
    t[i * 4 + 1] = g[i];
    t[i * 4 + 2] = b[i];
    t[i * 4 + 3] = 1.0f;
  }
  for (int i = 0; i < 16; ++i) dst[i] = floatToHalfFast(t[i]);
#endif
}

// The whole vs-fg build is compiled with /arch:AVX2 (vs-fg/src/CMakeLists.txt adds it globally), so
// _M_AVX2 is defined in every translation unit. Callers such as ngx_color_io.cpp and
// mfg/ngx_vk_runner.h call packRgba16f8 without their own #if guard; a target built without AVX2
// would need guards at those call sites (the scalar alternatives live in packRgba4 / the else
// branches above).
#if defined(_M_AVX2) || defined(__AVX2__)
// Eight planar float pixels -> eight RGBA16F pixels (A = 1). Truncate selects the half rounding:
// false = round to nearest even, matching d3d12's floatToHalfFast / floatToHalf bit for bit (both
// are now true ties-to-even on normal and subnormal paths); true = truncation toward zero
// (the Vulkan channel's software vkmfg::floatToHalf).
template <bool Truncate>
inline void packRgba16f8(__m256 r, __m256 g, __m256 b, uint16_t* dst) {
  // VCVTPS2PH takes a 3-bit immediate: bits [1:0] select the rounding, bit 2 selects MXCSR control.
  constexpr int rnd = Truncate ? _MM_FROUND_TO_ZERO : _MM_FROUND_TO_NEAREST_INT;
  const __m128i alpha = _mm_set1_epi16(0x3C00);  // 1.0 in half
  const __m128i hr = _mm256_cvtps_ph(r, rnd);
  const __m128i hg = _mm256_cvtps_ph(g, rnd);
  const __m128i hb = _mm256_cvtps_ph(b, rnd);
  const __m128i rgLo = _mm_unpacklo_epi16(hr, hg);
  const __m128i rgHi = _mm_unpackhi_epi16(hr, hg);
  const __m128i baLo = _mm_unpacklo_epi16(hb, alpha);
  const __m128i baHi = _mm_unpackhi_epi16(hb, alpha);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), _mm_unpacklo_epi32(rgLo, baLo));
  _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 8), _mm_unpackhi_epi32(rgLo, baLo));
  _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 16), _mm_unpacklo_epi32(rgHi, baHi));
  _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 24), _mm_unpackhi_epi32(rgHi, baHi));
}
#endif

// wider. Replicate the high bits (255 -> 1023/4095/65535) so a forced-8-bit transfer does not also
// darken the image by leaving the low bits at zero.
inline uint16_t expand8To(uint32_t v, int bits) {
  switch (bits) {
    case 8: return uint16_t(v);
    case 10: return uint16_t((v << 2) | (v >> 6));
    case 12: return uint16_t((v << 4) | (v >> 4));
    case 16: return uint16_t((v << 8) | v);
    default: return uint16_t((v * 65535u + 127u) / 255u);
  }
}

// Expand a row of packed 8-bit luma samples to 16-bit lanes. The row is contiguous bytes, so
// SSE2 can widen eight samples per step for the bit-replication depths (10/12/16); the scalar
// path handles the last <8 pixels and every other bit depth (including 8 and the rounded default).
inline void expand8RowTo16(const uint8_t* src, uint16_t* dst, uint32_t count, int bits) {
  const __m128i zero = _mm_setzero_si128();
  uint32_t x = 0;
  if (bits == 16) {
    for (; x + 8 <= count; x += 8) {
      __m128i v = _mm_unpacklo_epi8(
          _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src + x)), zero);
      v = _mm_or_si128(v, _mm_slli_epi16(v, 8));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x), v);
    }
  } else if (bits == 10 || bits == 12) {
    const int left = bits - 8;   // 10 -> 2, 12 -> 4
    const int right = 8 - left;  // replicate the high bits into the new low bits
    for (; x + 8 <= count; x += 8) {
      __m128i v = _mm_unpacklo_epi8(
          _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src + x)), zero);
      v = _mm_or_si128(_mm_slli_epi16(v, left), _mm_srli_epi16(v, right));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x), v);
    }
  }
  for (; x < count; ++x) dst[x] = expand8To(src[x], bits);
}

// 10-bit packed values need the same expansion when the output is 12/16-bit.
inline uint16_t expand10To(uint32_t v, int bits) {
  v &= 0x3ffu;
  switch (bits) {
    case 8: return uint16_t((v * 255u + 511u) / 1023u);
    case 10: return uint16_t(v);
    case 12: return uint16_t((v << 2) | (v >> 8));
    case 16: return uint16_t((v << 6) | (v >> 4));
    default: return uint16_t((v * 65535u + 511u) / 1023u);
  }
}
// Float [0,1] -> 10-bit UNORM, round to nearest.
inline uint32_t to10(float value) {
  if (!(value > 0.0f)) return 0;
  if (value >= 1.0f) return 1023;
  return uint32_t(value * 1023.0f + 0.5f);
}

// One packed R10G10B10A2 word: red in the low ten bits, then green, blue, alpha.
inline uint32_t packRgb10(float r, float g, float b) {
  return to10(r) | (to10(g) << 10) | (to10(b) << 20) | (3u << 30);
}

inline float from10(uint32_t value) { return float(value & 1023u) * (1.0f / 1023.0f); }
}  // namespace vdlssg
