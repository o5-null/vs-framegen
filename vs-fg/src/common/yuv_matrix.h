#pragma once
// YUV matrix/quantisation primitives, half-float helpers and YUV -> float RGB row kernels, shared
// by every engine session. Included through common/yuv.h (the umbrella header); the RGBA16F ->
// planar YUV packing side lives in common/yuv_pack420.h.
//
// The conventions match what VapourSynth hands us: samples are unsigned integers of `bits` bits
// (8-bit in bytes, wider in little-endian uint16), chroma is subsampled by subW/subH, and range and
// matrix come from the frame's _Range/_Matrix properties.

#include <algorithm>
#include <array>
#include <cassert>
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

// ── Half-float helpers (RGBA16F readback) ────────────────────────────────────────────────────────
// A half-float is the input of the transfer curve on the readback side, so fromLinear() over the
// 65536 bit patterns is a table lookup instead of a pow() per sample. The table holds exactly what
// fromLinear() returns for the decoded value, so the result is bit-identical to the scalar call.

// Half-float bit pattern -> float (matches F16C vcvtph2ps for every input, NaN included: both
// produce a quiet NaN with the half's 10-bit mantissa shifted into the float mantissa field).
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
    // Inf keeps a zero mantissa; NaN becomes a quiet NaN like F16C does.
    bits = sign | 0x7fc00000u | (man << 13);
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

// ── YUV -> float RGB row kernels ───────────────────────────────────────────────────────────────
// Converts one luma row to full-range float RGB. Stateless, so sessions may call it from their own
// row-parallel loops.
//
// The scalar reference below computes one pixel at a time with exact per-pixel bilinear weights
// (horizontal first, then vertical) and true division by kg. The AVX2 paths are bit-identical to
// it for every width (including non-multiples of 8 and odd sizes).

// Scalar reference row converter: exact per-pixel bilinear weights (horizontal then vertical),
// matrix with division by kg, optional PQ/HLG decode. All AVX2 paths are bit-identical to this.
inline void yuvRowToRgbScalar(const PlaneView& src, const ColorFormat& format, int width, int height,
                              int y, const YuvQuant& quant, const YuvCoefficients& co,
                              float shiftX, float shiftY, float* r, float* g, float* b) {
  const int bytes = format.bytesPerSample();
  const int subW = format.subW, subH = format.subH;
  const int chromaWidth = (width + subW - 1) / subW;
  const int chromaHeight = (height + subH - 1) / subH;
  const float yv = float(y);
  const float cy = (yv - shiftY) / float(subH);
  const int cy0 = int(std::floor(cy));
  const float fy = cy - float(cy0);
  const int cya = std::clamp(cy0, 0, chromaHeight - 1);
  const int cyb = std::clamp(cy0 + 1, 0, chromaHeight - 1);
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

#if defined(_M_AVX2) || defined(__AVX2__)
// 8-bit 4:2:0 SDR row -> float RGB, eight pixels per AVX2 step. Bit-identical to the scalar
// reference: chroma is interpolated horizontally first (even pixel = a*1 + b*0 = a, odd pixel =
// a*0.5 + b*0.5), then vertically (top*(1-fy) + bottom*fy); the matrix uses true division by kg and
// the chroma formulas divide by 2*(1-k) with no precomputed reciprocal. The fast-path caller
// requires left-sited chroma (shiftX == 0); shiftY may be 0 (left) or 1 (top-sited).
inline void yuvRowToRgb8Bit420Avx2(const PlaneView& src, int width, int height, int y,
                                   const YuvQuant& quant, const YuvCoefficients& co,
                                   float shiftY, float* r, float* g, float* b) {
  const int cw = (width + 1) / 2;
  const int ch = (height + 1) / 2;
  const float cy = (float(y) - shiftY) / 2.0f;
  const int cy0 = int(std::floor(cy));
  const float fy = cy - float(cy0);
  const int cya = std::clamp(cy0, 0, ch - 1);
  const int cyb = std::clamp(cy0 + 1, 0, ch - 1);
  const float crDen = 2.0f * (1.0f - co.kr);
  const float cbDen = 2.0f * (1.0f - co.kb);
  const uint8_t* yRow = src.data[0] + std::ptrdiff_t(y) * src.stride[0];
  const uint8_t* uTop = src.data[1] + std::ptrdiff_t(cya) * src.stride[1];
  const uint8_t* uBot = src.data[1] + std::ptrdiff_t(cyb) * src.stride[1];
  const uint8_t* vTop = src.data[2] + std::ptrdiff_t(cya) * src.stride[2];
  const uint8_t* vBot = src.data[2] + std::ptrdiff_t(cyb) * src.stride[2];
  const __m256 vLumaOff = _mm256_set1_ps(quant.lumaOffset);
  const __m256 vLumaScale = _mm256_set1_ps(quant.lumaScale);
  const __m256 vChromaOff = _mm256_set1_ps(quant.chromaOffset);
  const __m256 vChromaScale = _mm256_set1_ps(quant.chromaScale);
  const __m256 vCbDen = _mm256_set1_ps(cbDen);
  const __m256 vCrDen = _mm256_set1_ps(crDen);
  const __m256 vKr = _mm256_set1_ps(co.kr);
  const __m256 vKb = _mm256_set1_ps(co.kb);
  const __m256 vKg = _mm256_set1_ps(co.kg);
  const __m256 vFyInv = _mm256_set1_ps(1.0f - fy);
  const __m256 vFy = _mm256_set1_ps(fy);
  const __m128 half4 = _mm_set1_ps(0.5f);
  int x = 0;
  // Four pairs (8 pixels) per AVX2 step. Horizontal blend for one row: a = [k..k+3],
  // b = [k+1..k+4] (clamped at cw-1); odd lanes are a*0.5 + b*0.5, even lanes are a.
  for (; x + 8 <= width; x += 8) {
    const int k = x / 2;
    const int k1 = (std::min)(k + 1, cw - 1);
    const int k2 = (std::min)(k + 2, cw - 1);
    const int k3 = (std::min)(k + 3, cw - 1);
    const int k4 = (std::min)(k + 4, cw - 1);
    const auto horiz = [&](const uint8_t* row) -> __m256 {
      const __m128 a = _mm_setr_ps(float(row[k]), float(row[k1]), float(row[k2]), float(row[k3]));
      const __m128 b = _mm_setr_ps(float(row[k1]), float(row[k2]), float(row[k3]), float(row[k4]));
      const __m128 odd = _mm_add_ps(_mm_mul_ps(a, half4), _mm_mul_ps(b, half4));
      const __m128 lo = _mm_unpacklo_ps(a, odd);  // a0, odd0, a1, odd1
      const __m128 hi = _mm_unpackhi_ps(a, odd);  // a2, odd2, a3, odd3
      return _mm256_insertf128_ps(_mm256_castps128_ps256(lo), hi, 1);
    };
    const __m256 uT = horiz(uTop);
    const __m256 uB = horiz(uBot);
    const __m256 vT = horiz(vTop);
    const __m256 vB = horiz(vBot);
    const __m256 U = _mm256_add_ps(_mm256_mul_ps(uT, vFyInv), _mm256_mul_ps(uB, vFy));
    const __m256 V = _mm256_add_ps(_mm256_mul_ps(vT, vFyInv), _mm256_mul_ps(vB, vFy));
    const __m256i y8 = _mm256_cvtepu8_epi32(
        _mm_loadl_epi64(reinterpret_cast<const __m128i*>(yRow + x)));
    const __m256 Y = _mm256_mul_ps(_mm256_sub_ps(_mm256_cvtepi32_ps(y8), vLumaOff), vLumaScale);
    const __m256 Uq = _mm256_mul_ps(_mm256_sub_ps(U, vChromaOff), vChromaScale);
    const __m256 Vq = _mm256_mul_ps(_mm256_sub_ps(V, vChromaOff), vChromaScale);
    const __m256 bv = _mm256_add_ps(Y, _mm256_mul_ps(vCbDen, Uq));
    const __m256 rv = _mm256_add_ps(Y, _mm256_mul_ps(vCrDen, Vq));
    const __m256 gv = _mm256_div_ps(
        _mm256_sub_ps(_mm256_sub_ps(Y, _mm256_mul_ps(vKr, rv)), _mm256_mul_ps(vKb, bv)), vKg);
    _mm256_storeu_ps(r + x, rv);
    _mm256_storeu_ps(g + x, gv);
    _mm256_storeu_ps(b + x, bv);
  }
  // Tail pixels (and an odd final pixel) use the same horizontal-then-vertical formula as the
  // scalar reference, including its exact per-pixel weights.
  for (; x < width; ++x) {
    const float cx = float(x) / 2.0f;  // fast path requires left-sited chroma (shiftX == 0)
    const int cx0 = int(std::floor(cx));
    const float fx = cx - float(cx0);
    const int cxa = std::clamp(cx0, 0, cw - 1);
    const int cxb = std::clamp(cx0 + 1, 0, cw - 1);
    const auto bil = [&](const uint8_t* top, const uint8_t* bot) {
      const float t = float(top[cxa]) * (1.0f - fx) + float(top[cxb]) * fx;
      const float bt = float(bot[cxa]) * (1.0f - fx) + float(bot[cxb]) * fx;
      return t * (1.0f - fy) + bt * fy;
    };
    const float Y = quant.luma(float(yRow[x]));
    const float Uq = quant.chroma(bil(uTop, uBot));
    const float Vq = quant.chroma(bil(vTop, vBot));
    const float bv = Y + cbDen * Uq;
    const float rv = Y + crDen * Vq;
    const float gv = (Y - co.kr * rv - co.kb * bv) / co.kg;
    r[x] = rv;
    g[x] = gv;
    b[x] = bv;
  }
}

// 4:2:0 8/10-bit row (PQ/HLG when ApplyCurve, SDR otherwise): same arithmetic and operation order
// as yuvRowToRgbScalar (horizontal chroma blend with separate mul/add, then the vertical blend,
// then the matrix with true division by kg), and fg::simd::toLinear8 matches toLinear bit for bit
// when ApplyCurve, so the whole row is bit-identical to the scalar path. Prologue/tail pixels use
// the scalar per-pixel formula.
template <bool ApplyCurve>
inline void yuvRowToRgb420Avx2(const PlaneView& src, const ColorFormat& format, int width,
                               int height, int y, const YuvQuant& quant,
                               const YuvCoefficients& co, float* r, float* g, float* b) {
  assert(format.chromaLocation >= 0 && format.chromaLocation <= 3 &&
         "unsupported chromaLocation (only left/center/top-left/top are implemented)");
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
    if constexpr (ApplyCurve) {
      r[x] = toLinear(format.transfer, rv);
      g[x] = toLinear(format.transfer, gv);
      b[x] = toLinear(format.transfer, bv);
    } else {
      r[x] = rv;
      g[x] = gv;
      b[x] = bv;
    }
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
    if constexpr (ApplyCurve) {
      _mm256_storeu_ps(r + x, fg::simd::toLinear8(rv, format.transfer));
      _mm256_storeu_ps(g + x, fg::simd::toLinear8(gv, format.transfer));
      _mm256_storeu_ps(b + x, fg::simd::toLinear8(bv, format.transfer));
    } else {
      _mm256_storeu_ps(r + x, rv);
      _mm256_storeu_ps(g + x, gv);
      _mm256_storeu_ps(b + x, bv);
    }
  }
  for (; x < width; ++x) scalarPixel(x);
}
#endif

inline void yuvRowToRgb(const PlaneView& src, const ColorFormat& format, int width, int height,
                        int y, const YuvQuant& quant, const YuvCoefficients& co, float* r,
                        float* g, float* b) {
  const int bytes = format.bytesPerSample();
  const int subW = format.subW, subH = format.subH;
  // Chroma location: 0 left, 1 center, 2 top-left, 3 top. Bottom-sited locations 4/5 are not
  // implemented; assert instead of silently falling back to left-sited chroma.
  assert(format.chromaLocation >= 0 && format.chromaLocation <= 3 &&
         "unsupported chromaLocation (only left/center/top-left/top are implemented)");
  // Chroma sample k sits at luma index k*subW (left-sited) or k*subW + subW/2 (center-sited).
  const float shiftX = (format.chromaLocation == 1 || format.chromaLocation == 3) ? 0.5f * subW : 0.0f;
  const float shiftY = (format.chromaLocation == 2 || format.chromaLocation == 3) ? 0.5f * subH : 0.0f;
#if defined(_M_AVX2) || defined(__AVX2__)
  if (bytes == 1 && subW == 2 && subH == 2 && !transferIsHdr(format.transfer) && shiftX == 0.0f &&
      width >= 8) {
    yuvRowToRgb8Bit420Avx2(src, width, height, y, quant, co, shiftY, r, g, b);
    return;
  }
  if ((bytes == 1 || bytes == 2) && subW == 2 && subH == 2 && transferIsHdr(format.transfer) &&
      width >= 8) {
    // PQ/HLG 4:2:0 rows: the curve is the bottleneck here, so the whole blend + matrix + curve is
    // vectorised. The kernel covers every chroma location, so this works for left and centre
    // sited chroma alike.
    yuvRowToRgb420Avx2<true>(src, format, width, height, y, quant, co, r, g, b);
    return;
  }
  if (bytes == 2 && subW == 2 && subH == 2 && width >= 8) {
    // SDR 10/12/16-bit 4:2:0 serial YUV rows: vectorised blend + matrix without a transfer curve
    // (the same kernel, curve disabled), matching the scalar path bit for bit.
    yuvRowToRgb420Avx2<false>(src, format, width, height, y, quant, co, r, g, b);
    return;
  }
#endif
  yuvRowToRgbScalar(src, format, width, height, y, quant, co, shiftX, shiftY, r, g, b);
}

}  // namespace fg
