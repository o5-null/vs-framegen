#pragma once
// Planar YUV <-> float RGB, shared by every engine session.
//
// Why this exists: the filter used to take and return VapourSynth RGBS only, so a YUV source paid
// two extra full-frame conversions (YUV -> RGBS before the filter, RGBS -> YUV after it) that cost
// about 12 ms per source frame at 1080p with multi=3. Every session already walks every pixel once
// to pack or unpack its own upload buffer, so the colour conversion rides along in those loops for
// the price of a few multiplies and saves both extra passes.
//
// The conventions match what VapourSynth hands us: samples are unsigned integers of `bits` bits
// (8-bit in bytes, wider in little-endian uint16), chroma is subsampled by subW/subH, and range and
// matrix come from the frame's _Range/_Matrix properties.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

#if defined(_M_AVX2) || defined(__AVX2__)
#include <immintrin.h>
#endif

#include "common/fg_types.h"
#include "common/transfer.h"

namespace fg {

struct YuvCoefficients {
  float kr, kg, kb;
};

// ITU matrix coefficients by VapourSynth's _Matrix id (the same numbering as H.273 matrix_coefficients).
inline YuvCoefficients yuvCoefficients(int matrix) {
  switch (matrix) {
    case 7:
      return {0.212f, 0.701f, 0.087f};  // SMPTE 240M
    case 4:
    case 5:
    case 6:
      return {0.299f, 0.587f, 0.114f};  // BT.601 / FCC / SMPTE 170M
    case 9:
    case 10:
      return {0.2627f, 0.6780f, 0.0593f};  // BT.2020 non-constant
    case 1:
    default:
      return {0.2126f, 0.7152f, 0.0722f};  // BT.709 (also the fallback for "unspecified")
  }
}

// One bit depth's offset/scale for both ranges: limited range is the 8-bit 16..235 / 16..240
// convention scaled up to the sample depth, full range spans 0..max. Luma normalizes to [0,1];
// chroma normalizes to the signed [-0.5, 0.5] the RGB formulas expect, so neutral (128 in 8-bit,
// half of max in full range) maps to exactly 0.
struct YuvQuant {
  float lumaOffset = 0.0f, lumaScale = 1.0f;    // sample -> [0,1]
  float chromaOffset = 0.0f, chromaScale = 1.0f;  // sample -> [-0.5,0.5]
  float lumaOutOffset = 0.0f, lumaOutScale = 1.0f;    // [0,1] -> sample
  float chromaOutOffset = 0.0f, chromaOutScale = 1.0f;
  int maxValue = 255;

  float luma(float sample) const { return (sample - lumaOffset) * lumaScale; }
  float chroma(float sample) const { return (sample - chromaOffset) * chromaScale; }
};

inline YuvQuant yuvQuant(int bits, bool fullRange) {
  YuvQuant q;
  const int maxValue = (1 << bits) - 1;
  q.maxValue = maxValue;
  if (fullRange) {
    // Full-range chroma is still centred on the sample midpoint (127.5 in 8-bit, 511.5 in 10-bit):
    // neutral is only at 0 if that offset is subtracted, otherwise every pixel shifts towards
    // magenta by half a chroma unit.
    q.lumaScale = 1.0f / float(maxValue);
    q.chromaOffset = float(maxValue) * 0.5f;
    q.chromaScale = q.lumaScale;
    q.lumaOutScale = float(maxValue);
    q.chromaOutOffset = q.chromaOffset;
    q.chromaOutScale = float(maxValue);
  } else {
    const float step = float(1 << (bits - 8));  // one 8-bit step in samples
    q.lumaOffset = 16.0f * step;
    q.lumaScale = 1.0f / (219.0f * step);
    q.chromaOffset = 128.0f * step;
    q.chromaScale = 1.0f / (224.0f * step);
    q.lumaOutScale = 219.0f * step;
    q.lumaOutOffset = q.lumaOffset;
    q.chromaOutScale = 224.0f * step;
    q.chromaOutOffset = q.chromaOffset;
  }
  return q;
}

inline float yuvReadSample(const uint8_t* plane, std::ptrdiff_t stride, int x, int y, int bytes) {
  const uint8_t* p = plane + std::ptrdiff_t(y) * stride + std::ptrdiff_t(x) * bytes;
  if (bytes == 1) return float(*p);
  uint16_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return float(v);
}

inline float yuvWriteClamp(float v, int maxValue) {
  if (!(v > 0.0f)) return 0.0f;  // also catches NaN
  if (v > float(maxValue)) return float(maxValue);
  return v;
}

inline void yuvStoreSample(uint8_t* plane, std::ptrdiff_t stride, int x, int y, int bytes,
                           float value) {
  uint8_t* p = plane + std::ptrdiff_t(y) * stride + std::ptrdiff_t(x) * bytes;
  if (bytes == 1) {
    *p = uint8_t(value + 0.5f);
    return;
  }
  const uint16_t v = uint16_t(value + 0.5f);
  std::memcpy(p, &v, sizeof(v));
}

// ── RGBA16F readback -> caller planes ───────────────────────────────────────────────────────────
// The engine writes RGBA16F (linear light, or PQ/HLG code with VDLSSG_HDR_RGB10). Both the Vulkan
// channel (NgxVkRunner::unpackColor) and the D3D12 readback (ngx_color_io.cpp) turn that into the
// caller's planes with the same arithmetic; the helpers below are the one implementation, so the
// two channels cannot drift apart and both get the AVX2 fast paths.
//
// A half-float is the input of the transfer curve on the readback side, so fromLinear() over the
// 65536 bit patterns is a table lookup instead of a pow() per sample. The table holds exactly what
// fromLinear() returns for the decoded value, so the result is bit-identical to the scalar call.

// Half-float bit pattern -> float (matches F16C vcvtph2ps for every input, NaN payloads included).
inline float halfBitsToFloat(uint16_t h) {
#if defined(_M_AVX2) || defined(__AVX2__)
  return _mm_cvtss_f32(_mm_cvtph_ps(_mm_cvtsi32_si128(int(h))));
#else
  const uint32_t sign = uint32_t(h & 0x8000u) << 16;
  const uint32_t exp = uint32_t(h >> 10) & 0x1fu;
  uint32_t man = h & 0x3ffu;
  uint32_t bits = 0;
  if (exp == 0) {
    if (man != 0) {
      int e = 127 - 15 + 1;
      while ((man & 0x400u) == 0) {
        man <<= 1;
        --e;
      }
      man &= 0x3ffu;
      bits = sign | (uint32_t(e) << 23) | (man << 13);
    } else {
      bits = sign;
    }
  } else if (exp == 31) {
    bits = sign | 0x7f800000u | (man << 13);
  } else {
    bits = sign | ((exp + (127 - 15)) << 23) | (man << 13);
  }
  float f = 0.0f;
  std::memcpy(&f, &bits, sizeof(f));
  return f;
#endif
}

inline std::array<float, 65536> buildHalfCurveTable(int transfer) {
  std::array<float, 65536> table{};
  for (uint32_t i = 0; i < 65536; ++i) table[i] = fromLinear(transfer, halfBitsToFloat(uint16_t(i)));
  return table;
}

// fromLinear() of every half-float bit pattern, built once per transfer; nullptr for transfers
// that need no curve (BT.1886 and friends keep code-value blending).
inline const float* halfFromLinearLut(int transfer) {
  if (transfer == kTransferPQ) {
    static const std::array<float, 65536> table = buildHalfCurveTable(kTransferPQ);
    return table.data();
  }
  if (transfer == kTransferHLG) {
    static const std::array<float, 65536> table = buildHalfCurveTable(kTransferHLG);
    return table.data();
  }
  return nullptr;
}

#if defined(_M_AVX2) || defined(__AVX2__)
// Eight RGBA16F pixels (64 bytes) -> the 8-wide float R/G/B vectors. `lut` non-null applies the
// transfer curve table through a gather; nullptr just widens the halves with F16C.
inline void unpackRgbaHalf8(const uint16_t* q, const float* lut, __m256& r, __m256& g, __m256& b) {
  const __m128i p0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q));
  const __m128i p1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 8));
  const __m128i p2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 16));
  const __m128i p3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 24));
  // Byte masks pick the R/G/B halves of the two pixels packed in each 16-byte load.
  const __m128i maskR = _mm_setr_epi8(0, 1, 8, 9, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
  const __m128i maskG = _mm_setr_epi8(2, 3, 10, 11, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
  const __m128i maskB = _mm_setr_epi8(4, 5, 12, 13, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
  const auto gatherHalf = [&](const __m128i mask) {
    const __m128i lo =
        _mm_unpacklo_epi32(_mm_shuffle_epi8(p0, mask), _mm_shuffle_epi8(p1, mask));
    const __m128i hi =
        _mm_unpacklo_epi32(_mm_shuffle_epi8(p2, mask), _mm_shuffle_epi8(p3, mask));
    return _mm_unpacklo_epi64(lo, hi);
  };
  const __m128i hr = gatherHalf(maskR);
  const __m128i hg = gatherHalf(maskG);
  const __m128i hb = gatherHalf(maskB);
  if (lut) {
    r = _mm256_i32gather_ps(lut, _mm256_cvtepu16_epi32(hr), 4);
    g = _mm256_i32gather_ps(lut, _mm256_cvtepu16_epi32(hg), 4);
    b = _mm256_i32gather_ps(lut, _mm256_cvtepu16_epi32(hb), 4);
  } else {
    r = _mm256_cvtph_ps(hr);
    g = _mm256_cvtph_ps(hg);
    b = _mm256_cvtph_ps(hb);
  }
}
#endif

// One RGBA16F row -> three float planes (RGBS readback). `lut` non-null applies the transfer curve
// on the way out (linear light -> code values); nullptr just widens the halves.
inline void unpackRgba16fRowRgb(const uint8_t* rawRow, int width, float* r, float* g, float* b,
                                const float* lut) {
  const auto* s = reinterpret_cast<const uint16_t*>(rawRow);
  int x = 0;
#if defined(_M_AVX2) || defined(__AVX2__)
  for (; x + 8 <= width; x += 8) {
    __m256 rv, gv, bv;
    unpackRgbaHalf8(s + size_t(x) * 4, lut, rv, gv, bv);
    _mm256_storeu_ps(r + x, rv);
    _mm256_storeu_ps(g + x, gv);
    _mm256_storeu_ps(b + x, bv);
  }
#endif
  for (; x < width; ++x) {
    const uint16_t* p = s + size_t(x) * 4;
    r[x] = lut ? lut[p[0]] : halfBitsToFloat(p[0]);
    g[x] = lut ? lut[p[1]] : halfBitsToFloat(p[1]);
    b[x] = lut ? lut[p[2]] : halfBitsToFloat(p[2]);
  }
}

// RGBA16F rows -> planar YUV: luma per pixel, chroma as the box average of each subW x subH block
// (what an encoder does, and what keeps a flat area neutral). `lut` non-null means the buffer holds
// linear light, so every sample goes through the transfer curve before the YUV matrix. `c0..c1` is
// a range of chroma rows, so callers can hand it to their row pool.
inline void unpackRgba16fToYuvRows(const PlaneSink& sink, const ColorFormat& format, int width,
                                   int height, const uint8_t* raw, size_t pitch, const float* lut,
                                   uint32_t c0, uint32_t c1) {
  const YuvQuant quant = yuvQuant(format.bits, format.fullRange);
  const YuvCoefficients co = yuvCoefficients(format.matrix);
  const int subW = format.subW, subH = format.subH;
  const int chromaWidth = (width + subW - 1) / subW;
  const int bytes = format.bytesPerSample();
  // Half index -> the value the YUV matrix sees (curve included when the buffer is linear light).
  const auto read = [&](uint16_t h) { return lut ? lut[h] : halfBitsToFloat(h); };
  for (uint32_t cy = c0; cy < c1; ++cy) {
    const uint32_t y0 = cy * uint32_t(subH);
    const uint32_t rows =
        (y0 + uint32_t(subH) <= uint32_t(height)) ? uint32_t(subH) : uint32_t(height) - y0;
    uint32_t cxStart = 0;
#if defined(_M_AVX2) || defined(__AVX2__)
    // 4:2:0 fast path: two luma rows per chroma row, 8 pixels (4 chroma samples) per AVX2 step.
    // Same clamp/round semantics as the scalar path (clamp to [0,max], +0.5, truncate); only the
    // float summation order of the 2x2 average differs.
    if (subW == 2 && subH == 2 && rows == 2 && width >= 8 && (bytes == 1 || bytes == 2)) {
      const uint32_t y1 = y0 + 1;
      const auto* s0 = reinterpret_cast<const uint16_t*>(raw + size_t(y0) * pitch);
      const auto* s1 = reinterpret_cast<const uint16_t*>(raw + size_t(y1) * pitch);
      uint8_t* yRow0 = sink.data[0] + std::ptrdiff_t(y0) * sink.stride[0];
      uint8_t* yRow1 = sink.data[0] + std::ptrdiff_t(y1) * sink.stride[0];
      uint8_t* uRow = sink.data[1] + std::ptrdiff_t(cy) * sink.stride[1];
      uint8_t* vRow = sink.data[2] + std::ptrdiff_t(cy) * sink.stride[2];
      const __m256 vKr = _mm256_set1_ps(co.kr);
      const __m256 vKg = _mm256_set1_ps(co.kg);
      const __m256 vKb = _mm256_set1_ps(co.kb);
      const __m256 vLumaScale = _mm256_set1_ps(quant.lumaOutScale);
      const __m256 vLumaOffset = _mm256_set1_ps(quant.lumaOutOffset);
      const __m256 vZero = _mm256_setzero_ps();
      const __m256 vMax = _mm256_set1_ps(float(quant.maxValue));
      const __m256 vHalf = _mm256_set1_ps(0.5f);
      const __m128 vQuarter = _mm_set1_ps(0.25f);
      const __m128 vKr128 = _mm_set1_ps(co.kr);
      const __m128 vKg128 = _mm_set1_ps(co.kg);
      const __m128 vKb128 = _mm_set1_ps(co.kb);
      const __m128 vChromaScale = _mm_set1_ps(quant.chromaOutScale);
      const __m128 vChromaOffset = _mm_set1_ps(quant.chromaOutOffset);
      const __m128 vCbK = _mm_set1_ps(1.0f / (2.0f * (1.0f - co.kb)));
      const __m128 vCrK = _mm_set1_ps(1.0f / (2.0f * (1.0f - co.kr)));
      const __m128 vZero128 = _mm_setzero_ps();
      const __m128 vMax128 = _mm_set1_ps(float(quant.maxValue));
      const __m128 vHalf128 = _mm_set1_ps(0.5f);
      // Eight floats -> eight samples (bytes wide each): clamp to [0,max], +0.5, truncate.
      const auto store8 = [&](uint8_t* dst, __m256 v) {
        v = _mm256_max_ps(v, vZero);
        v = _mm256_min_ps(v, vMax);
        const __m256i q = _mm256_cvttps_epi32(_mm256_add_ps(v, vHalf));
        const __m128i lo = _mm256_castsi256_si128(q);
        const __m128i hi = _mm256_extracti128_si256(q, 1);
        if (bytes == 1) {
          const __m128i w = _mm_packus_epi32(lo, hi);
          const __m128i b8 = _mm_packus_epi16(w, w);
          _mm_storel_epi64(reinterpret_cast<__m128i*>(dst), b8);
        } else {
          _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), _mm_packus_epi32(lo, hi));
        }
      };
      const auto store4 = [&](uint8_t* dst, __m128 v) {
        v = _mm_max_ps(v, vZero128);
        v = _mm_min_ps(v, vMax128);
        const __m128i q = _mm_cvttps_epi32(_mm_add_ps(v, vHalf128));
        const __m128i w = _mm_packus_epi32(q, q);
        if (bytes == 1) {
          const __m128i b8 = _mm_packus_epi16(w, w);
          const uint32_t word = uint32_t(_mm_cvtsi128_si32(b8));
          std::memcpy(dst, &word, 4);
        } else {
          _mm_storel_epi64(reinterpret_cast<__m128i*>(dst), w);
        }
      };
      const auto luma8 = [&](__m256 r, __m256 g, __m256 b) {
        const __m256 Y = _mm256_add_ps(
            _mm256_add_ps(_mm256_mul_ps(vKr, r), _mm256_mul_ps(vKg, g)), _mm256_mul_ps(vKb, b));
        return _mm256_add_ps(_mm256_mul_ps(Y, vLumaScale), vLumaOffset);
      };
      const auto pairSum = [&](__m256 a, __m256 b) {
        const __m256 s = _mm256_add_ps(a, b);
        const __m256 ev = _mm256_shuffle_ps(s, s, _MM_SHUFFLE(2, 0, 2, 0));
        const __m256 od = _mm256_shuffle_ps(s, s, _MM_SHUFFLE(3, 1, 3, 1));
        const __m256 p = _mm256_add_ps(ev, od);
        const __m128 lo = _mm256_castps256_ps128(p);
        const __m128 hi = _mm256_extractf128_ps(p, 1);
        return _mm_shuffle_ps(lo, hi, _MM_SHUFFLE(1, 0, 1, 0));
      };
      int x = 0;
      for (; x + 8 <= width; x += 8) {
        __m256 r0, g0, b0, r1, g1, b1;
        unpackRgbaHalf8(s0 + size_t(x) * 4, lut, r0, g0, b0);
        unpackRgbaHalf8(s1 + size_t(x) * 4, lut, r1, g1, b1);
        store8(yRow0 + size_t(x) * bytes, luma8(r0, g0, b0));
        store8(yRow1 + size_t(x) * bytes, luma8(r1, g1, b1));
        const __m128 R = _mm_mul_ps(pairSum(r0, r1), vQuarter);
        const __m128 G = _mm_mul_ps(pairSum(g0, g1), vQuarter);
        const __m128 B = _mm_mul_ps(pairSum(b0, b1), vQuarter);
        const __m128 Y = _mm_add_ps(_mm_add_ps(_mm_mul_ps(vKr128, R), _mm_mul_ps(vKg128, G)),
                                    _mm_mul_ps(vKb128, B));
        const __m128 cb = _mm_mul_ps(_mm_sub_ps(B, Y), vCbK);
        const __m128 cr = _mm_mul_ps(_mm_sub_ps(R, Y), vCrK);
        store4(uRow + size_t(x >> 1) * bytes, _mm_add_ps(vChromaOffset, _mm_mul_ps(cb, vChromaScale)));
        store4(vRow + size_t(x >> 1) * bytes, _mm_add_ps(vChromaOffset, _mm_mul_ps(cr, vChromaScale)));
      }
      cxStart = uint32_t(x >> 1);
    }
#endif
    // Scalar blocks: the whole chroma row for layouts the fast path does not cover, or the tail
    // (pixels from cxStart*subW on) after the vector loop.
    for (uint32_t cx = cxStart; cx < uint32_t(chromaWidth); ++cx) {
      const uint32_t x0 = cx * uint32_t(subW);
      const uint32_t cols =
          (x0 + uint32_t(subW) <= uint32_t(width)) ? uint32_t(subW) : uint32_t(width) - x0;
      float sr = 0.0f, sg = 0.0f, sb = 0.0f;
      for (uint32_t dy = 0; dy < rows; ++dy) {
        const uint32_t y = y0 + dy;
        const auto* s = reinterpret_cast<const uint16_t*>(raw + size_t(y) * pitch) + size_t(x0) * 4;
        for (uint32_t dx = 0; dx < cols; ++dx) {
          const float r = read(s[dx * 4 + 0]);
          const float g = read(s[dx * 4 + 1]);
          const float b = read(s[dx * 4 + 2]);
          const float Y = co.kr * r + co.kg * g + co.kb * b;
          yuvStoreSample(sink.data[0], sink.stride[0], int(x0 + dx), int(y), bytes,
                         yuvWriteClamp(quant.lumaOutOffset + Y * quant.lumaOutScale,
                                       quant.maxValue));
          sr += r;
          sg += g;
          sb += b;
        }
      }
      const float inv = 1.0f / float(rows * cols);
      const float R = sr * inv, G = sg * inv, B = sb * inv;
      const float Y = co.kr * R + co.kg * G + co.kb * B;
      const float cb = (B - Y) / (2.0f * (1.0f - co.kb));
      const float cr = (R - Y) / (2.0f * (1.0f - co.kr));
      yuvStoreSample(sink.data[1], sink.stride[1], int(cx), int(cy), bytes,
                     yuvWriteClamp(quant.chromaOutOffset + cb * quant.chromaOutScale,
                                   quant.maxValue));
      yuvStoreSample(sink.data[2], sink.stride[2], int(cx), int(cy), bytes,
                     yuvWriteClamp(quant.chromaOutOffset + cr * quant.chromaOutScale,
                                   quant.maxValue));
    }
  }
}

// Converts one luma row to full-range float RGB. Stateless, so sessions may call it from their own
// row-parallel loops.
//
// The 8-bit 4:2:0 SDR case (the common clip) is where this loop dominates the CPU upload cost: vvfg
// bind and vdlssg up_ms both spend most of their time here. The scalar loop below computes one
// pixel at a time; the fast path below computes eight pixels at once with AVX2, treating chroma as
// pairs (even x takes v[k], odd x takes the midpoint of v[k] and v[k+1]) instead of re-deriving
// the bilinear weights per pixel. The arithmetic is the same order as the scalar path, so the
// output differs at most in the last bits. Other layouts fall through to the scalar loop.
#if defined(_M_AVX2) || defined(__AVX2__)
inline void yuvRowToRgb8Bit420Avx2(const PlaneView& src, int width, int height, int y,
                                   const YuvQuant& quant, const YuvCoefficients& co,
                                   int cya, int cyb, float fy, float* r, float* g, float* b) {
  const int cw = (width + 1) / 2;
  const float crK = 2.0f * (1.0f - co.kr);
  const float cbK = 2.0f * (1.0f - co.kb);
  const float invKg = 1.0f / co.kg;
  const uint8_t* yRow = src.data[0] + std::ptrdiff_t(y) * src.stride[0];
  const uint8_t* uTop = src.data[1] + std::ptrdiff_t(cya) * src.stride[1];
  const uint8_t* uBot = src.data[1] + std::ptrdiff_t(cyb) * src.stride[1];
  const uint8_t* vTop = src.data[2] + std::ptrdiff_t(cya) * src.stride[2];
  const uint8_t* vBot = src.data[2] + std::ptrdiff_t(cyb) * src.stride[2];
  // Vertical interpolation is constant across the row: precompute the chroma values once.
  const float fyInv = 1.0f - fy;
  const auto vert = [&](const uint8_t* top, const uint8_t* bot, int k) {
    return float(top[k]) * fyInv + float(bot[k]) * fy;
  };
  const __m256 vLumaOff = _mm256_set1_ps(quant.lumaOffset);
  const __m256 vLumaScale = _mm256_set1_ps(quant.lumaScale);
  const __m256 vChromaOff = _mm256_set1_ps(quant.chromaOffset);
  const __m256 vChromaScale = _mm256_set1_ps(quant.chromaScale);
  const __m256 vCbK = _mm256_set1_ps(cbK);
  const __m256 vCrK = _mm256_set1_ps(crK);
  const __m256 vKr = _mm256_set1_ps(co.kr);
  const __m256 vKb = _mm256_set1_ps(co.kb);
  const __m256 vInvKg = _mm256_set1_ps(invKg);
  int x = 0;
  // Four pairs (8 pixels) per AVX2 step. Chroma is gathered as four vertical-interpolated values
  // for pair k..k+3; the odd pixel of each pair uses the midpoint with the next pair's value.
  for (; x + 8 <= width; x += 8) {
    const int k = x / 2;
    // Guard the read of the vertical-interpolated pair past the right chroma edge: clamp to cw-1.
    const int k1 = (std::min)(k + 1, cw - 1);
    const int k2 = (std::min)(k + 2, cw - 1);
    const int k3 = (std::min)(k + 3, cw - 1);
    const int k4 = (std::min)(k + 4, cw - 1);
    const float ua[4] = {vert(uTop, uBot, k), vert(uTop, uBot, k1), vert(uTop, uBot, k2),
                         vert(uTop, uBot, k3)};
    const float ub[4] = {vert(uTop, uBot, k1), vert(uTop, uBot, k2), vert(uTop, uBot, k3),
                         vert(uTop, uBot, k4)};
    // Pixel x uses ua[0]; x+1 uses 0.5*(ua[0]+ub[0]); x+2 uses ua[1]; ... laid out 8 lanes.
    const __m256 U = _mm256_setr_ps(ua[0], 0.5f * (ua[0] + ub[0]), ua[1], 0.5f * (ua[1] + ub[1]),
                                    ua[2], 0.5f * (ua[2] + ub[2]), ua[3], 0.5f * (ua[3] + ub[3]));
    const float va[4] = {vert(vTop, vBot, k), vert(vTop, vBot, k1), vert(vTop, vBot, k2),
                         vert(vTop, vBot, k3)};
    const float vb[4] = {vert(vTop, vBot, k1), vert(vTop, vBot, k2), vert(vTop, vBot, k3),
                         vert(vTop, vBot, k4)};
    const __m256 V = _mm256_setr_ps(va[0], 0.5f * (va[0] + vb[0]), va[1], 0.5f * (va[1] + vb[1]),
                                    va[2], 0.5f * (va[2] + vb[2]), va[3], 0.5f * (va[3] + vb[3]));
    const __m256i y8 = _mm256_cvtepu8_epi32(
        _mm_loadl_epi64(reinterpret_cast<const __m128i*>(yRow + x)));
    const __m256 Y = _mm256_mul_ps(_mm256_sub_ps(_mm256_cvtepi32_ps(y8), vLumaOff), vLumaScale);
    const __m256 Uq = _mm256_mul_ps(_mm256_sub_ps(U, vChromaOff), vChromaScale);
    const __m256 Vq = _mm256_mul_ps(_mm256_sub_ps(V, vChromaOff), vChromaScale);
    const __m256 bv = _mm256_add_ps(Y, _mm256_mul_ps(vCbK, Uq));
    const __m256 rv = _mm256_add_ps(Y, _mm256_mul_ps(vCrK, Vq));
    const __m256 gv = _mm256_mul_ps(
        _mm256_sub_ps(_mm256_sub_ps(Y, _mm256_mul_ps(vKr, rv)), _mm256_mul_ps(vKb, bv)), vInvKg);
    _mm256_storeu_ps(r + x, rv);
    _mm256_storeu_ps(g + x, gv);
    _mm256_storeu_ps(b + x, bv);
  }
  // Tail pixels (and an odd final pixel) with the scalar formula, using the same pair layout.
  // The scalar reference path uses exact per-pixel bilinear weights, so the tail computes the
  // same way the original did (through yuvReadSample at the left-sited chroma position).
  for (; x < width; ++x) {
    const int k = (std::min)(x / 2, cw - 1);
    const int kNext = (std::min)(k + 1, cw - 1);
    const float U = (x & 1) ? 0.5f * (vert(uTop, uBot, k) + vert(uTop, uBot, kNext))
                            : vert(uTop, uBot, k);
    const float V = (x & 1) ? 0.5f * (vert(vTop, vBot, k) + vert(vTop, vBot, kNext))
                            : vert(vTop, vBot, k);
    const float Y = quant.luma(float(yRow[x]));
    const float Uq = quant.chroma(U);
    const float Vq = quant.chroma(V);
    const float bv = Y + cbK * Uq;
    const float rv = Y + crK * Vq;
    const float gv = (Y - co.kr * rv - co.kb * bv) * invKg;
    r[x] = rv;
    g[x] = gv;
    b[x] = bv;
  }
}

// 4:2:0 8/10-bit HDR row (PQ/HLG): same arithmetic and operation order as the scalar loop below
// (horizontal chroma blend with separate mul/add, then the vertical blend, then the matrix), so
// the only difference is the curve, which is evaluated in double precision through
// fg::simd::toLinear8. Prologue/tail pixels use the scalar per-pixel formula.
inline void yuvRowToRgbHdr420Avx2(const PlaneView& src, const ColorFormat& format, int width,
                                  int height, int y, const YuvQuant& quant,
                                  const YuvCoefficients& co, float* r, float* g, float* b) {
  const int bytes = format.bytesPerSample();
  const float shiftX = (format.chromaLocation == 1 || format.chromaLocation == 3) ? 1.0f : 0.0f;
  const float shiftY = (format.chromaLocation == 2 || format.chromaLocation == 3) ? 1.0f : 0.0f;
  const int cw = (width + 1) / 2;
  const int ch = (height + 1) / 2;
  const float yv = float(y);
  const float cy = (yv - shiftY) / 2.0f;
  const int cy0 = int(std::floor(cy));
  const float fy = cy - float(cy0);
  const int cya = std::clamp(cy0, 0, ch - 1);
  const int cyb = std::clamp(cy0 + 1, 0, ch - 1);
  const float crK = 2.0f * (1.0f - co.kr);
  const float cbK = 2.0f * (1.0f - co.kb);
  const bool centerX = shiftX != 0.0f;
  const uint8_t* yRow = src.data[0] + std::ptrdiff_t(y) * src.stride[0];
  const uint8_t* uTop = src.data[1] + std::ptrdiff_t(cya) * src.stride[1];
  const uint8_t* uBot = src.data[1] + std::ptrdiff_t(cyb) * src.stride[1];
  const uint8_t* vTop = src.data[2] + std::ptrdiff_t(cya) * src.stride[2];
  const uint8_t* vBot = src.data[2] + std::ptrdiff_t(cyb) * src.stride[2];

  const auto readSample = [&](const uint8_t* row, int k) -> float {
    if (bytes == 1) return float(row[k]);
    uint16_t v = 0;
    std::memcpy(&v, row + std::ptrdiff_t(k) * 2, sizeof(v));
    return float(v);
  };
  // Reference per-pixel formula (same expression order as the scalar loop) for prologue/tail.
  auto scalarPixel = [&](int x) {
    const float cx = (float(x) - shiftX) / 2.0f;
    const int cx0 = int(std::floor(cx));
    const float fx = cx - float(cx0);
    const int cxa = std::clamp(cx0, 0, cw - 1);
    const int cxb = std::clamp(cx0 + 1, 0, cw - 1);
    const auto bil = [&](const uint8_t* top, const uint8_t* bot) {
      const float t = readSample(top, cxa) * (1.0f - fx) + readSample(top, cxb) * fx;
      const float bt = readSample(bot, cxa) * (1.0f - fx) + readSample(bot, cxb) * fx;
      return t * (1.0f - fy) + bt * fy;
    };
    const float Y = quant.luma(readSample(yRow, x));
    const float U = quant.chroma(bil(uTop, uBot));
    const float V = quant.chroma(bil(vTop, vBot));
    const float bv = Y + cbK * U;
    const float rv = Y + crK * V;
    const float gv = (Y - co.kr * rv - co.kb * bv) / co.kg;
    r[x] = toLinear(format.transfer, rv);
    g[x] = toLinear(format.transfer, gv);
    b[x] = toLinear(format.transfer, bv);
  };
  // Four consecutive chroma samples converted to float.
  const auto load4 = [&](const uint8_t* row, int k) -> __m128 {
    if (bytes == 1) {
      int32_t v = 0;
      std::memcpy(&v, row + k, 4);
      return _mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_cvtsi32_si128(v)));
    }
    const __m128i v = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(row + std::ptrdiff_t(k) * 2));
    return _mm_cvtepi32_ps(_mm_cvtepu16_epi32(v));
  };
  const auto join = [](__m128 lo, __m128 hi) {
    return _mm256_insertf128_ps(_mm256_castps128_ps256(lo), hi, 1);
  };
  // The two horizontal chroma neighbours per pixel. Left-sited: even pixel takes a[i], odd pixel
  // the midpoint with b[i] = a[i+1]. Centre-sited: even pixel averages a[i-1] and b[i] = a[i],
  // odd pixel takes a[i].
  struct Chroma8 {
    __m256 a;
    __m256 b;
  };
  const auto chroma8 = [&](const uint8_t* row, int k0) -> Chroma8 {
    Chroma8 c;
    if (centerX) {
      const __m128 A = load4(row, k0 - 1);
      const __m128 B = load4(row, k0 + 1);
      c.a = join(_mm_shuffle_ps(A, A, _MM_SHUFFLE(2, 1, 1, 0)),
                 _mm_shuffle_ps(B, B, _MM_SHUFFLE(2, 1, 1, 0)));
      c.b = join(_mm_shuffle_ps(A, A, _MM_SHUFFLE(2, 2, 1, 1)),
                 _mm_shuffle_ps(B, B, _MM_SHUFFLE(2, 2, 1, 1)));
      return c;
    }
    const __m128 A = load4(row, k0);
    const __m128 B = load4(row, k0 + 1);
    c.a = join(_mm_shuffle_ps(A, A, _MM_SHUFFLE(1, 1, 0, 0)),
               _mm_shuffle_ps(A, A, _MM_SHUFFLE(3, 3, 2, 2)));
    c.b = join(_mm_shuffle_ps(A, A, _MM_SHUFFLE(2, 2, 1, 1)),
               _mm_shuffle_ps(B, B, _MM_SHUFFLE(3, 3, 2, 2)));
    return c;
  };
  const __m256 fx = _mm256_setr_ps(centerX ? 0.5f : 0.0f, centerX ? 0.0f : 0.5f,
                                   centerX ? 0.5f : 0.0f, centerX ? 0.0f : 0.5f,
                                   centerX ? 0.5f : 0.0f, centerX ? 0.0f : 0.5f,
                                   centerX ? 0.5f : 0.0f, centerX ? 0.0f : 0.5f);
  const __m256 wx0 = _mm256_sub_ps(_mm256_set1_ps(1.0f), fx);
  const __m256 wy0 = _mm256_set1_ps(1.0f - fy);
  const __m256 wy1 = _mm256_set1_ps(fy);
  const __m256 vLumaOff = _mm256_set1_ps(quant.lumaOffset);
  const __m256 vLumaScale = _mm256_set1_ps(quant.lumaScale);
  const __m256 vChromaOff = _mm256_set1_ps(quant.chromaOffset);
  const __m256 vChromaScale = _mm256_set1_ps(quant.chromaScale);
  const __m256 vCbK = _mm256_set1_ps(cbK);
  const __m256 vCrK = _mm256_set1_ps(crK);
  const __m256 vKr = _mm256_set1_ps(co.kr);
  const __m256 vKb = _mm256_set1_ps(co.kb);
  const __m256 vKg = _mm256_set1_ps(co.kg);
  auto hblend = [&](const Chroma8& c) {
    return _mm256_add_ps(_mm256_mul_ps(c.a, wx0), _mm256_mul_ps(c.b, fx));
  };
  int x = 0;
  if (centerX && width >= 8) {
    // Pixel 0 reads the chroma sample left of index 0, which has no vector-safe neighbour.
    const int head = (std::min)(8, width);
    for (; x < head; ++x) scalarPixel(x);
  }
  for (; x + 8 <= width && (x / 2) + 5 <= cw; x += 8) {
    const int k0 = x / 2;
    const __m256 uT = hblend(chroma8(uTop, k0));
    const __m256 uB = hblend(chroma8(uBot, k0));
    const __m256 vT = hblend(chroma8(vTop, k0));
    const __m256 vB = hblend(chroma8(vBot, k0));
    const __m256 U = _mm256_add_ps(_mm256_mul_ps(uT, wy0), _mm256_mul_ps(uB, wy1));
    const __m256 V = _mm256_add_ps(_mm256_mul_ps(vT, wy0), _mm256_mul_ps(vB, wy1));
    __m256 Yf;
    if (bytes == 1) {
      Yf = _mm256_cvtepi32_ps(
          _mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(yRow + x))));
    } else {
      Yf = _mm256_cvtepi32_ps(_mm256_cvtepu16_epi32(
          _mm_loadu_si128(reinterpret_cast<const __m128i*>(yRow + std::ptrdiff_t(x) * 2))));
    }
    const __m256 Y = _mm256_mul_ps(_mm256_sub_ps(Yf, vLumaOff), vLumaScale);
    const __m256 Uq = _mm256_mul_ps(_mm256_sub_ps(U, vChromaOff), vChromaScale);
    const __m256 Vq = _mm256_mul_ps(_mm256_sub_ps(V, vChromaOff), vChromaScale);
    const __m256 bv = _mm256_add_ps(Y, _mm256_mul_ps(vCbK, Uq));
    const __m256 rv = _mm256_add_ps(Y, _mm256_mul_ps(vCrK, Vq));
    const __m256 gv = _mm256_div_ps(
        _mm256_sub_ps(_mm256_sub_ps(Y, _mm256_mul_ps(vKr, rv)), _mm256_mul_ps(vKb, bv)), vKg);
    _mm256_storeu_ps(r + x, fg::simd::toLinear8(rv, format.transfer));
    _mm256_storeu_ps(g + x, fg::simd::toLinear8(gv, format.transfer));
    _mm256_storeu_ps(b + x, fg::simd::toLinear8(bv, format.transfer));
  }
  for (; x < width; ++x) scalarPixel(x);
}
#endif

inline void yuvRowToRgb(const PlaneView& src, const ColorFormat& format, int width, int height,
                        int y, const YuvQuant& quant, const YuvCoefficients& co, float* r,
                        float* g, float* b) {
  const int bytes = format.bytesPerSample();
  const int subW = format.subW, subH = format.subH;
  const int chromaWidth = (width + subW - 1) / subW;
  const int chromaHeight = (height + subH - 1) / subH;
  // Chroma sample k sits at luma index k*subW (left-sited) or k*subW + subW/2 (center-sited).
  const float shiftX = (format.chromaLocation == 1 || format.chromaLocation == 3) ? 0.5f * subW : 0.0f;
  const float shiftY = (format.chromaLocation == 2 || format.chromaLocation == 3) ? 0.5f * subH : 0.0f;

  const float yv = float(y);
  const float cy = (yv - shiftY) / float(subH);
  const int cy0 = int(std::floor(cy));
  const float fy = cy - float(cy0);
  const int cya = std::clamp(cy0, 0, chromaHeight - 1);
  const int cyb = std::clamp(cy0 + 1, 0, chromaHeight - 1);
#if defined(_M_AVX2) || defined(__AVX2__)
  if (bytes == 1 && subW == 2 && subH == 2 && !transferIsHdr(format.transfer) && shiftX == 0.0f &&
      width >= 8) {
    yuvRowToRgb8Bit420Avx2(src, width, height, y, quant, co, cya, cyb, fy, r, g, b);
    return;
  }
  if ((bytes == 1 || bytes == 2) && subW == 2 && subH == 2 && transferIsHdr(format.transfer) &&
      width >= 8) {
    // PQ/HLG 4:2:0 rows: the curve is the bottleneck here, so the whole blend + matrix + curve is
    // vectorised. The kernel covers every chroma location, so this works for left and centre
    // sited chroma alike.
    yuvRowToRgbHdr420Avx2(src, format, width, height, y, quant, co, r, g, b);
    return;
  }
#endif

  const float crK = 2.0f * (1.0f - co.kr);
  const float cbK = 2.0f * (1.0f - co.kb);

  for (int x = 0; x < width; ++x) {
    const float cx = (float(x) - shiftX) / float(subW);
    const int cx0 = int(std::floor(cx));
    const float fx = cx - float(cx0);
    const int cxa = std::clamp(cx0, 0, chromaWidth - 1);
    const int cxb = std::clamp(cx0 + 1, 0, chromaWidth - 1);

    const auto bilinear = [&](const uint8_t* plane, std::ptrdiff_t stride) {
      const float top = yuvReadSample(plane, stride, cxa, cya, bytes) * (1.0f - fx) +
                        yuvReadSample(plane, stride, cxb, cya, bytes) * fx;
      const float bottom = yuvReadSample(plane, stride, cxa, cyb, bytes) * (1.0f - fx) +
                           yuvReadSample(plane, stride, cxb, cyb, bytes) * fx;
      return top * (1.0f - fy) + bottom * fy;
    };

    const float Y = quant.luma(yuvReadSample(src.data[0], src.stride[0], x, y, bytes));
    // quant.chroma already returns the signed [-0.5,0.5] that the formulas below want.
    const float U = quant.chroma(bilinear(src.data[1], src.stride[1]));
    const float V = quant.chroma(bilinear(src.data[2], src.stride[2]));

    const float bv = Y + cbK * U;
    const float rv = Y + crK * V;
    // Green comes out of the same identity: Y = Kr R + Kg G + Kb B.
    const float gv = (Y - co.kr * rv - co.kb * bv) / co.kg;
    // Decode the transfer here, at the end of the YUV -> RGB step, so every engine receives linear
    // light for PQ/HLG and plain code values for everything else. This is the reason blending a
    // pair of HDR frames gives the light half-way point instead of the code half-way point.
    if (transferIsHdr(format.transfer)) {
      r[x] = toLinear(format.transfer, rv);
      g[x] = toLinear(format.transfer, gv);
      b[x] = toLinear(format.transfer, bv);
    } else {
      r[x] = rv;
      g[x] = gv;
      b[x] = bv;
    }
  }
}

// Writes generated float RGB back as planar YUV. Luma is written per row; chroma is averaged over
// the subW x subH block, which is what every encoder's box filter does, so the two round trips
// agree to the sample.
class YuvRowWriter {
 public:
  void bind(const PlaneSink& dst, const ColorFormat& format, int width, int height) {
    dst_ = dst;
    format_ = format;
    width_ = width;
    height_ = height;
    quant_ = yuvQuant(format.bits, format.fullRange);
    co_ = yuvCoefficients(format.matrix);
    bytes_ = format.bytesPerSample();
    chromaWidth_ = (width + format.subW - 1) / format.subW;
    hdr_ = transferIsHdr(format.transfer);
    transfer_ = format.transfer;
  }

#if defined(_M_AVX2) || defined(__AVX2__)
  // 8-bit 4:2:0 SDR fast path: two valid luma rows per chroma row, 8 luma pixels (4 chroma
  // samples) per AVX2 step. Same clamp/round semantics as the scalar path (clamp to [0,max],
  // +0.5, truncate), so it is bit-identical except for float summation order in the 2x2 average.
  void writeBlock8Bit420Avx2(int chromaRow, const float* const* rows) {
    const int y0 = chromaRow * 2;
    const int y1 = y0 + 1;
    uint8_t* yRow0 = dst_.data[0] + std::ptrdiff_t(y0) * dst_.stride[0];
    uint8_t* yRow1 = dst_.data[0] + std::ptrdiff_t(y1) * dst_.stride[0];
    uint8_t* uRow = dst_.data[1] + std::ptrdiff_t(chromaRow) * dst_.stride[1];
    uint8_t* vRow = dst_.data[2] + std::ptrdiff_t(chromaRow) * dst_.stride[2];
    const float* r0 = rows[0];
    const float* g0 = rows[1];
    const float* b0 = rows[2];
    const float* r1 = rows[3];
    const float* g1 = rows[4];
    const float* b1 = rows[5];
    const __m256 vKr = _mm256_set1_ps(co_.kr);
    const __m256 vKg = _mm256_set1_ps(co_.kg);
    const __m256 vKb = _mm256_set1_ps(co_.kb);
    const __m256 vLumaScale = _mm256_set1_ps(quant_.lumaOutScale);
    const __m256 vLumaOffset = _mm256_set1_ps(quant_.lumaOutOffset);
    const __m256 vZero = _mm256_setzero_ps();
    const __m256 vMax = _mm256_set1_ps(float(quant_.maxValue));
    const __m256 vHalf = _mm256_set1_ps(0.5f);
    const __m128 vQuarter128 = _mm_set1_ps(0.25f);
    const __m128 vKr128 = _mm_set1_ps(co_.kr);
    const __m128 vKg128 = _mm_set1_ps(co_.kg);
    const __m128 vKb128 = _mm_set1_ps(co_.kb);
    const __m128 vChromaScale = _mm_set1_ps(quant_.chromaOutScale);
    const __m128 vChromaOffset = _mm_set1_ps(quant_.chromaOutOffset);
    const __m128 vCbK = _mm_set1_ps(1.0f / (2.0f * (1.0f - co_.kb)));
    const __m128 vCrK = _mm_set1_ps(1.0f / (2.0f * (1.0f - co_.kr)));
    const __m128 vZero128 = _mm_setzero_ps();
    const __m128 vMax128 = _mm_set1_ps(float(quant_.maxValue));
    const __m128 vHalf128 = _mm_set1_ps(0.5f);
    // Eight floats -> eight bytes: clamp to [0,max], +0.5, truncate.
    const auto store8 = [&](uint8_t* dst, __m256 v) {
      v = _mm256_max_ps(v, vZero);
      v = _mm256_min_ps(v, vMax);
      const __m256i q = _mm256_cvttps_epi32(_mm256_add_ps(v, vHalf));
      const __m128i w = _mm_packus_epi32(_mm256_castsi256_si128(q), _mm256_extracti128_si256(q, 1));
      const __m128i b8 = _mm_packus_epi16(w, w);
      _mm_storel_epi64(reinterpret_cast<__m128i*>(dst), b8);
    };
    const auto luma8 = [&](const float* r, const float* g, const float* b) {
      const __m256 Y = _mm256_add_ps(
          _mm256_add_ps(_mm256_mul_ps(vKr, _mm256_loadu_ps(r)),
                        _mm256_mul_ps(vKg, _mm256_loadu_ps(g))),
          _mm256_mul_ps(vKb, _mm256_loadu_ps(b)));
      return _mm256_add_ps(_mm256_mul_ps(Y, vLumaScale), vLumaOffset);
    };
    const int width = width_;
    int x = 0;
    for (; x + 8 <= width; x += 8) {
      store8(yRow0 + x, luma8(r0 + x, g0 + x, b0 + x));
      store8(yRow1 + x, luma8(r1 + x, g1 + x, b1 + x));
      // Chroma: sum the two rows, then adjacent luma pairs -> four 2x2 averages in 128 bits.
      const auto pairSum = [&](const float* a, const float* b) {
        const __m256 s = _mm256_add_ps(_mm256_loadu_ps(a), _mm256_loadu_ps(b));
        const __m256 ev = _mm256_shuffle_ps(s, s, _MM_SHUFFLE(2, 0, 2, 0));
        const __m256 od = _mm256_shuffle_ps(s, s, _MM_SHUFFLE(3, 1, 3, 1));
        const __m256 p = _mm256_add_ps(ev, od);
        const __m128 lo = _mm256_castps256_ps128(p);
        const __m128 hi = _mm256_extractf128_ps(p, 1);
        return _mm_shuffle_ps(lo, hi, _MM_SHUFFLE(1, 0, 1, 0));
      };
      const __m128 R = _mm_mul_ps(pairSum(r0 + x, r1 + x), vQuarter128);
      const __m128 G = _mm_mul_ps(pairSum(g0 + x, g1 + x), vQuarter128);
      const __m128 B = _mm_mul_ps(pairSum(b0 + x, b1 + x), vQuarter128);
      const __m128 Y = _mm_add_ps(_mm_add_ps(_mm_mul_ps(vKr128, R), _mm_mul_ps(vKg128, G)),
                                  _mm_mul_ps(vKb128, B));
      const __m128 cb = _mm_mul_ps(_mm_sub_ps(B, Y), vCbK);
      const __m128 cr = _mm_mul_ps(_mm_sub_ps(R, Y), vCrK);
      const auto store4 = [&](uint8_t* dst, __m128 v) {
        v = _mm_max_ps(v, vZero128);
        v = _mm_min_ps(v, vMax128);
        const __m128i q = _mm_cvttps_epi32(_mm_add_ps(v, vHalf128));
        const __m128i w = _mm_packus_epi32(q, q);
        const __m128i b8 = _mm_packus_epi16(w, w);
        const uint32_t word = uint32_t(_mm_cvtsi128_si32(b8));
        std::memcpy(dst, &word, 4);
      };
      store4(uRow + (x >> 1), _mm_add_ps(vChromaOffset, _mm_mul_ps(cb, vChromaScale)));
      store4(vRow + (x >> 1), _mm_add_ps(vChromaOffset, _mm_mul_ps(cr, vChromaScale)));
    }
    // Tail pixels (and the chroma sample that may straddle the vector edge) stay scalar.
    for (; x < width; ++x) {
      const float Y0 = co_.kr * r0[x] + co_.kg * g0[x] + co_.kb * b0[x];
      yRow0[x] = uint8_t(yuvWriteClamp(quant_.lumaOutOffset + Y0 * quant_.lumaOutScale,
                                       quant_.maxValue) +
                         0.5f);
      const float Y1 = co_.kr * r1[x] + co_.kg * g1[x] + co_.kb * b1[x];
      yRow1[x] = uint8_t(yuvWriteClamp(quant_.lumaOutOffset + Y1 * quant_.lumaOutScale,
                                       quant_.maxValue) +
                         0.5f);
    }
    for (int cx = ((width & ~7) >> 1); cx < chromaWidth_; ++cx) {
      const int xa = cx * 2;
      float sr = 0.0f, sg = 0.0f, sb = 0.0f;
      int count = 0;
      for (int dy = 0; dy < 2; ++dy) {
        const float* r = dy ? r1 : r0;
        const float* g = dy ? g1 : g0;
        const float* b = dy ? b1 : b0;
        for (int dx = 0; dx < 2 && xa + dx < width; ++dx) {
          sr += r[xa + dx];
          sg += g[xa + dx];
          sb += b[xa + dx];
          ++count;
        }
      }
      const float inv = 1.0f / float(count);
      const float R = sr * inv, G = sg * inv, B = sb * inv;
      const float Y = co_.kr * R + co_.kg * G + co_.kb * B;
      const float cb = (B - Y) / (2.0f * (1.0f - co_.kb));
      const float cr = (R - Y) / (2.0f * (1.0f - co_.kr));
      uRow[cx] = uint8_t(yuvWriteClamp(quant_.chromaOutOffset + cb * quant_.chromaOutScale,
                                       quant_.maxValue) +
                         0.5f);
      vRow[cx] = uint8_t(yuvWriteClamp(quant_.chromaOutOffset + cr * quant_.chromaOutScale,
                                       quant_.maxValue) +
                         0.5f);
    }
  }

  // 8-bit 4:2:0 SDR fast path straight from packed RGBA rows: R10G10B10A2 when eightBit is false,
  // RGBA8 when it is true. Same lane arithmetic as unpackRow + writeBlock8Bit420Avx2, so the output
  // is bit-identical, but no float RGB rows are written to or read from memory. The caller guarantees
  // a complete two-row pair (chromaRow * 2 + 1 < height_) and width_ >= 8.
  void writeBlock8Bit420PackedAvx2(int chromaRow, const unsigned* row0, const unsigned* row1,
                                   bool eightBit) {
    const int y0 = chromaRow * 2;
    const int y1 = y0 + 1;
    uint8_t* yRow0 = dst_.data[0] + std::ptrdiff_t(y0) * dst_.stride[0];
    uint8_t* yRow1 = dst_.data[0] + std::ptrdiff_t(y1) * dst_.stride[0];
    uint8_t* uRow = dst_.data[1] + std::ptrdiff_t(chromaRow) * dst_.stride[1];
    uint8_t* vRow = dst_.data[2] + std::ptrdiff_t(chromaRow) * dst_.stride[2];
    const unsigned mask = eightBit ? 255u : 1023u;
    const unsigned shift = eightBit ? 8u : 10u;
    const __m256i vPackedMask = _mm256_set1_epi32(int(mask));
    const __m256 vPackedScale = _mm256_set1_ps(1.0f / static_cast<float>(mask));
    const __m256 vKr = _mm256_set1_ps(co_.kr);
    const __m256 vKg = _mm256_set1_ps(co_.kg);
    const __m256 vKb = _mm256_set1_ps(co_.kb);
    const __m256 vLumaScale = _mm256_set1_ps(quant_.lumaOutScale);
    const __m256 vLumaOffset = _mm256_set1_ps(quant_.lumaOutOffset);
    const __m256 vZero = _mm256_setzero_ps();
    const __m256 vMax = _mm256_set1_ps(float(quant_.maxValue));
    const __m256 vHalf = _mm256_set1_ps(0.5f);
    const __m128 vQuarter128 = _mm_set1_ps(0.25f);
    const __m128 vKr128 = _mm_set1_ps(co_.kr);
    const __m128 vKg128 = _mm_set1_ps(co_.kg);
    const __m128 vKb128 = _mm_set1_ps(co_.kb);
    const __m128 vChromaScale = _mm_set1_ps(quant_.chromaOutScale);
    const __m128 vChromaOffset = _mm_set1_ps(quant_.chromaOutOffset);
    const __m128 vCbK = _mm_set1_ps(1.0f / (2.0f * (1.0f - co_.kb)));
    const __m128 vCrK = _mm_set1_ps(1.0f / (2.0f * (1.0f - co_.kr)));
    const __m128 vZero128 = _mm_setzero_ps();
    const __m128 vMax128 = _mm_set1_ps(float(quant_.maxValue));
    const __m128 vHalf128 = _mm_set1_ps(0.5f);
    // Eight floats -> eight bytes: clamp to [0,max], +0.5, truncate.
    const auto store8 = [&](uint8_t* dst, __m256 v) {
      v = _mm256_max_ps(v, vZero);
      v = _mm256_min_ps(v, vMax);
      const __m256i q = _mm256_cvttps_epi32(_mm256_add_ps(v, vHalf));
      const __m128i w = _mm_packus_epi32(_mm256_castsi256_si128(q), _mm256_extracti128_si256(q, 1));
      const __m128i b8 = _mm_packus_epi16(w, w);
      _mm_storel_epi64(reinterpret_cast<__m128i*>(dst), b8);
    };
    const auto unpack8 = [&](const unsigned* in, __m256& r, __m256& g, __m256& b) {
      const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(in));
      const __m256i cr = _mm256_and_si256(v, vPackedMask);
      const __m256i cg = _mm256_and_si256(_mm256_srli_epi32(v, int(shift)), vPackedMask);
      const __m256i cb = _mm256_and_si256(_mm256_srli_epi32(v, int(2 * shift)), vPackedMask);
      r = _mm256_mul_ps(_mm256_cvtepi32_ps(cr), vPackedScale);
      g = _mm256_mul_ps(_mm256_cvtepi32_ps(cg), vPackedScale);
      b = _mm256_mul_ps(_mm256_cvtepi32_ps(cb), vPackedScale);
    };
    const auto luma8 = [&](__m256 r, __m256 g, __m256 b) {
      const __m256 Y = _mm256_add_ps(
          _mm256_add_ps(_mm256_mul_ps(vKr, r), _mm256_mul_ps(vKg, g)),
          _mm256_mul_ps(vKb, b));
      return _mm256_add_ps(_mm256_mul_ps(Y, vLumaScale), vLumaOffset);
    };
    const auto pairSum = [&](__m256 a, __m256 b) {
      const __m256 s = _mm256_add_ps(a, b);
      const __m256 ev = _mm256_shuffle_ps(s, s, _MM_SHUFFLE(2, 0, 2, 0));
      const __m256 od = _mm256_shuffle_ps(s, s, _MM_SHUFFLE(3, 1, 3, 1));
      const __m256 p = _mm256_add_ps(ev, od);
      const __m128 lo = _mm256_castps256_ps128(p);
      const __m128 hi = _mm256_extractf128_ps(p, 1);
      return _mm_shuffle_ps(lo, hi, _MM_SHUFFLE(1, 0, 1, 0));
    };
    const auto store4 = [&](uint8_t* dst, __m128 v) {
      v = _mm_max_ps(v, vZero128);
      v = _mm_min_ps(v, vMax128);
      const __m128i q = _mm_cvttps_epi32(_mm_add_ps(v, vHalf128));
      const __m128i w = _mm_packus_epi32(q, q);
      const __m128i b8 = _mm_packus_epi16(w, w);
      const uint32_t word = uint32_t(_mm_cvtsi128_si32(b8));
      std::memcpy(dst, &word, 4);
    };
    const int width = width_;
    int x = 0;
    for (; x + 8 <= width; x += 8) {
      __m256 r0, g0, b0, r1, g1, b1;
      unpack8(row0 + x, r0, g0, b0);
      unpack8(row1 + x, r1, g1, b1);
      store8(yRow0 + x, luma8(r0, g0, b0));
      store8(yRow1 + x, luma8(r1, g1, b1));
      const __m128 R = _mm_mul_ps(pairSum(r0, r1), vQuarter128);
      const __m128 G = _mm_mul_ps(pairSum(g0, g1), vQuarter128);
      const __m128 B = _mm_mul_ps(pairSum(b0, b1), vQuarter128);
      const __m128 Y = _mm_add_ps(_mm_add_ps(_mm_mul_ps(vKr128, R), _mm_mul_ps(vKg128, G)),
                                  _mm_mul_ps(vKb128, B));
      const __m128 cb = _mm_mul_ps(_mm_sub_ps(B, Y), vCbK);
      const __m128 cr = _mm_mul_ps(_mm_sub_ps(R, Y), vCrK);
      store4(uRow + (x >> 1), _mm_add_ps(vChromaOffset, _mm_mul_ps(cb, vChromaScale)));
      store4(vRow + (x >> 1), _mm_add_ps(vChromaOffset, _mm_mul_ps(cr, vChromaScale)));
    }
    const float invPacked = 1.0f / static_cast<float>(mask);
    const auto unpack1 = [&](const unsigned* in, int px, float& r, float& g, float& b) {
      const unsigned v = in[px];
      r = static_cast<float>(v & mask) * invPacked;
      g = static_cast<float>((v >> shift) & mask) * invPacked;
      b = static_cast<float>((v >> (2 * shift)) & mask) * invPacked;
    };
    // Tail pixels and the chroma sample that may straddle the vector edge stay scalar.
    for (; x < width; ++x) {
      float r, g, b;
      unpack1(row0, x, r, g, b);
      const float Y0 = co_.kr * r + co_.kg * g + co_.kb * b;
      yRow0[x] = uint8_t(yuvWriteClamp(quant_.lumaOutOffset + Y0 * quant_.lumaOutScale,
                                       quant_.maxValue) +
                         0.5f);
      unpack1(row1, x, r, g, b);
      const float Y1 = co_.kr * r + co_.kg * g + co_.kb * b;
      yRow1[x] = uint8_t(yuvWriteClamp(quant_.lumaOutOffset + Y1 * quant_.lumaOutScale,
                                       quant_.maxValue) +
                         0.5f);
    }
    for (int cx = ((width & ~7) >> 1); cx < chromaWidth_; ++cx) {
      const int xa = cx * 2;
      float sr = 0.0f, sg = 0.0f, sb = 0.0f;
      int count = 0;
      for (int dy = 0; dy < 2; ++dy) {
        const unsigned* in = dy ? row1 : row0;
        for (int dx = 0; dx < 2 && xa + dx < width; ++dx) {
          float r, g, b;
          unpack1(in, xa + dx, r, g, b);
          sr += r;
          sg += g;
          sb += b;
          ++count;
        }
      }
      const float inv = 1.0f / float(count);
      const float R = sr * inv, G = sg * inv, B = sb * inv;
      const float Y = co_.kr * R + co_.kg * G + co_.kb * B;
      const float cb = (B - Y) / (2.0f * (1.0f - co_.kb));
      const float cr = (R - Y) / (2.0f * (1.0f - co_.kr));
      uRow[cx] = uint8_t(yuvWriteClamp(quant_.chromaOutOffset + cb * quant_.chromaOutScale,
                                       quant_.maxValue) +
                         0.5f);
      vRow[cx] = uint8_t(yuvWriteClamp(quant_.chromaOutOffset + cr * quant_.chromaOutScale,
                                       quant_.maxValue) +
                         0.5f);
    }
  }
#endif

  // y0/y1 must be row ranges aligned to subH; callers iterate chroma rows and expand.
  void writeBlock(int chromaRow, const float* const* rows, int rowCount) {
#if defined(_M_AVX2) || defined(__AVX2__)
    if (!hdr_ && bytes_ == 1 && format_.subW == 2 && format_.subH == 2 && rowCount == 2 &&
        chromaRow * 2 + 1 < height_ && width_ >= 8) {
      writeBlock8Bit420Avx2(chromaRow, rows);
      return;
    }
#endif
    const int subW = format_.subW;
    const int subH = format_.subH;
    for (int dy = 0; dy < rowCount; ++dy) {
      const int y = chromaRow * subH + dy;
      if (y >= height_) break;
      const float* r = rows[dy * 3 + 0];
      const float* g = rows[dy * 3 + 1];
      const float* b = rows[dy * 3 + 2];
      for (int x = 0; x < width_; ++x) {
        // The engine blended in linear light; put the curve back before quantising to YCbCr.
        const float rr = hdr_ ? fromLinear(transfer_, r[x]) : r[x];
        const float gg = hdr_ ? fromLinear(transfer_, g[x]) : g[x];
        const float bb = hdr_ ? fromLinear(transfer_, b[x]) : b[x];
        const float Y = co_.kr * rr + co_.kg * gg + co_.kb * bb;
        yuvStoreSample(dst_.data[0], dst_.stride[0], x, y, bytes_,
                       yuvWriteClamp(quant_.lumaOutOffset + Y * quant_.lumaOutScale,
                                     quant_.maxValue));
      }
    }
    // Chroma: average the block's RGB first, then convert, so a flat block stays neutral.
    for (int cx = 0; cx < chromaWidth_; ++cx) {
      float sr = 0.0f, sg = 0.0f, sb = 0.0f;
      int count = 0;
      for (int dy = 0; dy < rowCount; ++dy) {
        const int y = chromaRow * subH + dy;
        if (y >= height_) break;
        const float* r = rows[dy * 3 + 0];
        const float* g = rows[dy * 3 + 1];
        const float* b = rows[dy * 3 + 2];
        for (int dx = 0; dx < subW; ++dx) {
          const int x = cx * subW + dx;
          if (x >= width_) break;
          sr += hdr_ ? fromLinear(transfer_, r[x]) : r[x];
          sg += hdr_ ? fromLinear(transfer_, g[x]) : g[x];
          sb += hdr_ ? fromLinear(transfer_, b[x]) : b[x];
          ++count;
        }
      }
      if (count == 0) continue;
      const float inv = 1.0f / float(count);
      const float R = sr * inv, G = sg * inv, B = sb * inv;
      const float Y = co_.kr * R + co_.kg * G + co_.kb * B;
      const float cb = (B - Y) / (2.0f * (1.0f - co_.kb));
      const float cr = (R - Y) / (2.0f * (1.0f - co_.kr));
      const int cy = chromaRow;
      yuvStoreSample(dst_.data[1], dst_.stride[1], cx, cy, bytes_,
                     yuvWriteClamp(quant_.chromaOutOffset + cb * quant_.chromaOutScale,
                                   quant_.maxValue));
      yuvStoreSample(dst_.data[2], dst_.stride[2], cx, cy, bytes_,
                     yuvWriteClamp(quant_.chromaOutOffset + cr * quant_.chromaOutScale,
                                   quant_.maxValue));
    }
  }

  int chromaRows() const { return (height_ + format_.subH - 1) / format_.subH; }
  int subH() const { return format_.subH; }

 private:
  PlaneSink dst_{};
  ColorFormat format_{};
  YuvQuant quant_{};
  YuvCoefficients co_{};
  int width_ = 0, height_ = 0, bytes_ = 1, chromaWidth_ = 0;
  bool hdr_ = false;
  int transfer_ = 2;
};

}  // namespace fg
