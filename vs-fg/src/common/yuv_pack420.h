#pragma once
// RGBA16F -> planar YUV packing and the YUV row writer, shared by every engine session. Included
// through common/yuv.h (the umbrella header); the matrix primitives and YUV -> RGB kernels live in
// common/yuv_matrix.h.

#include <algorithm>
#include <cstdint>
#include <cstring>

#if defined(_M_AVX2) || defined(__AVX2__)
#include <immintrin.h>
#endif

#include "common/yuv_matrix.h"

namespace fg {

// RGBA16F rows -> planar YUV: luma per pixel, chroma as the box average of each subW x subH block
// (what an encoder does, and what keeps a flat area neutral). `lut` non-null means the buffer holds
// linear light, so every sample goes through the transfer curve before the YUV matrix. `c0..c1` is
// a range of chroma rows, so callers can hand it to their row pool. `allowAvx2` exists for the
// bit-exactness test; production callers keep the default.
inline void unpackRgba16fToYuvRows(const PlaneSink& sink, const ColorFormat& format, int width,
                                   int height, const uint8_t* raw, size_t pitch, const float* lut,
                                   uint32_t c0, uint32_t c1, bool allowAvx2 = true) {
  const YuvQuant quant = yuvQuant(format.bits, format.fullRange);
  const YuvCoefficients co = yuvCoefficients(format.matrix);
  const int subW = format.subW, subH = format.subH;
  const int chromaWidth = (width + subW - 1) / subW;
  const int bytes = format.bytesPerSample();
  // Half index -> the value the YUV matrix sees (curve included when the buffer is linear light).
  const auto read = [&](uint16_t h) { return lut ? lut[h] : halfBitsToFloat(h); };
  for (uint32_t cy = c0; cy < c1; ++cy) {
    const uint32_t y0 = cy * uint32_t(subH);
    // Guard against an out-of-range chroma row: without this, height - y0 underflows to a huge
    // unsigned row count and the loop reads far past the frame.
    if (y0 >= uint32_t(height)) break;
    const uint32_t rows =
        (y0 + uint32_t(subH) <= uint32_t(height)) ? uint32_t(subH) : uint32_t(height) - y0;
    uint32_t cxStart = 0;
#if defined(_M_AVX2) || defined(__AVX2__)
    // 4:2:0 fast path: two luma rows per chroma row, 8 pixels (4 chroma samples) per AVX2 step.
    // Bit-identical to the scalar path: luma uses left-associative mul/add; chroma sums each row's
    // adjacent pixel pairs first, adds the two row totals (matching the scalar row-partial order),
    // scales by 0.25f, and divides by 2*(1-k) instead of multiplying a precomputed reciprocal.
    // Clamp/round semantics are the same (clamp to [0,max], +0.5, truncate).
    if (allowAvx2 && subW == 2 && subH == 2 && rows == 2 && width >= 8 &&
        (bytes == 1 || bytes == 2)) {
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
      const __m128 vCbDen = _mm_set1_ps(2.0f * (1.0f - co.kb));
      const __m128 vCrDen = _mm_set1_ps(2.0f * (1.0f - co.kr));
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
      // Sum one row's adjacent pixel pairs: lane i = row[2i] + row[2i+1].
      const auto pairSum = [&](__m256 v) {
        const __m256 ev = _mm256_shuffle_ps(v, v, _MM_SHUFFLE(2, 0, 2, 0));
        const __m256 od = _mm256_shuffle_ps(v, v, _MM_SHUFFLE(3, 1, 3, 1));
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
        const __m128 R = _mm_mul_ps(_mm_add_ps(pairSum(r0), pairSum(r1)), vQuarter);
        const __m128 G = _mm_mul_ps(_mm_add_ps(pairSum(g0), pairSum(g1)), vQuarter);
        const __m128 B = _mm_mul_ps(_mm_add_ps(pairSum(b0), pairSum(b1)), vQuarter);
        const __m128 Y = _mm_add_ps(_mm_add_ps(_mm_mul_ps(vKr128, R), _mm_mul_ps(vKg128, G)),
                                    _mm_mul_ps(vKb128, B));
        const __m128 cb = _mm_div_ps(_mm_sub_ps(B, Y), vCbDen);
        const __m128 cr = _mm_div_ps(_mm_sub_ps(R, Y), vCrDen);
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
        // Sum each row's pixels into a row partial first, then add the row totals: this is the
        // order the AVX2 pairSum path uses, so both produce identical float bits.
        float rowSr = 0.0f, rowSg = 0.0f, rowSb = 0.0f;
        for (uint32_t dx = 0; dx < cols; ++dx) {
          const float r = read(s[dx * 4 + 0]);
          const float g = read(s[dx * 4 + 1]);
          const float b = read(s[dx * 4 + 2]);
          const float Y = co.kr * r + co.kg * g + co.kb * b;
          yuvStoreSample(sink.data[0], sink.stride[0], int(x0 + dx), int(y), bytes,
                         yuvWriteClamp(quant.lumaOutOffset + Y * quant.lumaOutScale,
                                       quant.maxValue));
          rowSr += r;
          rowSg += g;
          rowSb += b;
        }
        sr += rowSr;
        sg += rowSg;
        sb += rowSb;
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
  // samples) per AVX2 step. Bit-identical to writeBlockScalar: luma is the same left-associative
  // mul/add; chroma averages horizontally per row (row0 pair sums, row1 pair sums, then add and
  // scale by 0.25f) and divides by 2*(1-k) instead of multiplying a precomputed reciprocal.
  // Clamp/round semantics match (clamp to [0,max], +0.5, truncate).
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
    const __m128 vCbDen = _mm_set1_ps(2.0f * (1.0f - co_.kb));
    const __m128 vCrDen = _mm_set1_ps(2.0f * (1.0f - co_.kr));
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
    // Sum one row's adjacent pixel pairs: lane i = row[2i] + row[2i+1].
    const auto pairSum = [&](const float* a) {
      const __m256 s = _mm256_loadu_ps(a);
      const __m256 ev = _mm256_shuffle_ps(s, s, _MM_SHUFFLE(2, 0, 2, 0));
      const __m256 od = _mm256_shuffle_ps(s, s, _MM_SHUFFLE(3, 1, 3, 1));
      const __m256 p = _mm256_add_ps(ev, od);
      const __m128 lo = _mm256_castps256_ps128(p);
      const __m128 hi = _mm256_extractf128_ps(p, 1);
      return _mm_shuffle_ps(lo, hi, _MM_SHUFFLE(1, 0, 1, 0));
    };
    const int width = width_;
    int x = 0;
    for (; x + 8 <= width; x += 8) {
      store8(yRow0 + x, luma8(r0 + x, g0 + x, b0 + x));
      store8(yRow1 + x, luma8(r1 + x, g1 + x, b1 + x));
      // Chroma: sum adjacent pairs within each row, add the two row partials, scale by 0.25f.
      const __m128 R = _mm_mul_ps(_mm_add_ps(pairSum(r0 + x), pairSum(r1 + x)), vQuarter128);
      const __m128 G = _mm_mul_ps(_mm_add_ps(pairSum(g0 + x), pairSum(g1 + x)), vQuarter128);
      const __m128 B = _mm_mul_ps(_mm_add_ps(pairSum(b0 + x), pairSum(b1 + x)), vQuarter128);
      const __m128 Y = _mm_add_ps(_mm_add_ps(_mm_mul_ps(vKr128, R), _mm_mul_ps(vKg128, G)),
                                  _mm_mul_ps(vKb128, B));
      const __m128 cb = _mm_div_ps(_mm_sub_ps(B, Y), vCbDen);
      const __m128 cr = _mm_div_ps(_mm_sub_ps(R, Y), vCrDen);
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
        // Row-partial sums match writeBlockScalar's order.
        float rowSr = 0.0f, rowSg = 0.0f, rowSb = 0.0f;
        for (int dx = 0; dx < 2 && xa + dx < width; ++dx) {
          rowSr += r[xa + dx];
          rowSg += g[xa + dx];
          rowSb += b[xa + dx];
          ++count;
        }
        sr += rowSr;
        sg += rowSg;
        sb += rowSb;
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
  // RGBA8 when it is true. Same lane arithmetic as unpackRow + writeBlockScalar, so the output is
  // bit-identical, but no float RGB rows are written to or read from memory. The caller guarantees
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
    const __m128 vCbDen = _mm_set1_ps(2.0f * (1.0f - co_.kb));
    const __m128 vCrDen = _mm_set1_ps(2.0f * (1.0f - co_.kr));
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
    // Sum one row's adjacent pixel pairs: lane i = row[2i] + row[2i+1].
    const auto pairSum = [&](__m256 v) {
      const __m256 ev = _mm256_shuffle_ps(v, v, _MM_SHUFFLE(2, 0, 2, 0));
      const __m256 od = _mm256_shuffle_ps(v, v, _MM_SHUFFLE(3, 1, 3, 1));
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
      const __m128 R = _mm_mul_ps(_mm_add_ps(pairSum(r0), pairSum(r1)), vQuarter128);
      const __m128 G = _mm_mul_ps(_mm_add_ps(pairSum(g0), pairSum(g1)), vQuarter128);
      const __m128 B = _mm_mul_ps(_mm_add_ps(pairSum(b0), pairSum(b1)), vQuarter128);
      const __m128 Y = _mm_add_ps(_mm_add_ps(_mm_mul_ps(vKr128, R), _mm_mul_ps(vKg128, G)),
                                  _mm_mul_ps(vKb128, B));
      const __m128 cb = _mm_div_ps(_mm_sub_ps(B, Y), vCbDen);
      const __m128 cr = _mm_div_ps(_mm_sub_ps(R, Y), vCrDen);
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
        // Row-partial sums match writeBlockScalar's order.
        float rowSr = 0.0f, rowSg = 0.0f, rowSb = 0.0f;
        for (int dx = 0; dx < 2 && xa + dx < width; ++dx) {
          float r, g, b;
          unpack1(in, xa + dx, r, g, b);
          rowSr += r;
          rowSg += g;
          rowSb += b;
          ++count;
        }
        sr += rowSr;
        sg += rowSg;
        sb += rowSb;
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

  // 10-bit 4:2:0 variant for packed R10G10B10A2 input and 16-bit planar YUV output. Same lane
  // arithmetic order as unpackRow + writeBlockScalar (left-associative luma, row-partial chroma
  // averaged with 1/4 exact and division by 2*(1-k)), so the samples are bit-identical to the
  // generic unpack -> float rows -> writeBlock path. Caller guarantees a complete two-row pair,
  // width_ >= 8 and bytes_ == 2; only SDR 10-bit 4:2:0 uses it.
  void writeBlock10Bit420PackedAvx2(int chromaRow, const unsigned* row0, const unsigned* row1,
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
    const __m128 vCbDen = _mm_set1_ps(2.0f * (1.0f - co_.kb));
    const __m128 vCrDen = _mm_set1_ps(2.0f * (1.0f - co_.kr));
    const __m128 vZero128 = _mm_setzero_ps();
    const __m128 vMax128 = _mm_set1_ps(float(quant_.maxValue));
    const __m128 vHalf128 = _mm_set1_ps(0.5f);
    // Eight floats -> eight 16-bit samples: clamp to [0,max], +0.5, truncate.
    const auto store8 = [&](uint8_t* dst, __m256 v) {
      v = _mm256_max_ps(v, vZero);
      v = _mm256_min_ps(v, vMax);
      const __m256i q = _mm256_cvttps_epi32(_mm256_add_ps(v, vHalf));
      const __m128i w = _mm_packus_epi32(_mm256_castsi256_si128(q), _mm256_extracti128_si256(q, 1));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), w);
    };
    const auto store4 = [&](uint8_t* dst, __m128 v) {
      v = _mm_max_ps(v, vZero128);
      v = _mm_min_ps(v, vMax128);
      const __m128i q = _mm_cvttps_epi32(_mm_add_ps(v, vHalf128));
      const __m128i w = _mm_packus_epi32(q, q);
      _mm_storel_epi64(reinterpret_cast<__m128i*>(dst), w);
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
    const auto pairSum = [&](__m256 v) {
      const __m256 ev = _mm256_shuffle_ps(v, v, _MM_SHUFFLE(2, 0, 2, 0));
      const __m256 od = _mm256_shuffle_ps(v, v, _MM_SHUFFLE(3, 1, 3, 1));
      const __m256 p = _mm256_add_ps(ev, od);
      const __m128 lo = _mm256_castps256_ps128(p);
      const __m128 hi = _mm256_extractf128_ps(p, 1);
      return _mm_shuffle_ps(lo, hi, _MM_SHUFFLE(1, 0, 1, 0));
    };
    const int width = width_;
    int x = 0;
    for (; x + 8 <= width; x += 8) {
      __m256 r0, g0, b0, r1, g1, b1;
      unpack8(row0 + x, r0, g0, b0);
      unpack8(row1 + x, r1, g1, b1);
      store8(yRow0 + x * 2, luma8(r0, g0, b0));
      store8(yRow1 + x * 2, luma8(r1, g1, b1));
      const __m128 R = _mm_mul_ps(_mm_add_ps(pairSum(r0), pairSum(r1)), vQuarter128);
      const __m128 G = _mm_mul_ps(_mm_add_ps(pairSum(g0), pairSum(g1)), vQuarter128);
      const __m128 B = _mm_mul_ps(_mm_add_ps(pairSum(b0), pairSum(b1)), vQuarter128);
      const __m128 Y = _mm_add_ps(_mm_add_ps(_mm_mul_ps(vKr128, R), _mm_mul_ps(vKg128, G)),
                                  _mm_mul_ps(vKb128, B));
      const __m128 cb = _mm_div_ps(_mm_sub_ps(B, Y), vCbDen);
      const __m128 cr = _mm_div_ps(_mm_sub_ps(R, Y), vCrDen);
      store4(uRow + (x >> 1) * 2, _mm_add_ps(vChromaOffset, _mm_mul_ps(cb, vChromaScale)));
      store4(vRow + (x >> 1) * 2, _mm_add_ps(vChromaOffset, _mm_mul_ps(cr, vChromaScale)));
    }
    const float invPacked = 1.0f / static_cast<float>(mask);
    const auto unpack1 = [&](const unsigned* in, int px, float& r, float& g, float& b) {
      const unsigned v = in[px];
      r = static_cast<float>(v & mask) * invPacked;
      g = static_cast<float>((v >> shift) & mask) * invPacked;
      b = static_cast<float>((v >> (2 * shift)) & mask) * invPacked;
    };
    // Tail pixels and the chroma sample that may straddle the vector edge stay scalar; the
    // stored sample goes through yuvStoreSample so rounding matches writeBlockScalar exactly.
    for (; x < width; ++x) {
      float r, g, b;
      unpack1(row0, x, r, g, b);
      const float Y0 = co_.kr * r + co_.kg * g + co_.kb * b;
      yuvStoreSample(dst_.data[0], dst_.stride[0], x, y0, 2,
                     yuvWriteClamp(quant_.lumaOutOffset + Y0 * quant_.lumaOutScale,
                                   quant_.maxValue));
      unpack1(row1, x, r, g, b);
      const float Y1 = co_.kr * r + co_.kg * g + co_.kb * b;
      yuvStoreSample(dst_.data[0], dst_.stride[0], x, y1, 2,
                     yuvWriteClamp(quant_.lumaOutOffset + Y1 * quant_.lumaOutScale,
                                   quant_.maxValue));
    }
    for (int cx = ((width & ~7) >> 1); cx < chromaWidth_; ++cx) {
      const int xa = cx * 2;
      float sr = 0.0f, sg = 0.0f, sb = 0.0f;
      int count = 0;
      for (int dy = 0; dy < 2; ++dy) {
        const unsigned* in = dy ? row1 : row0;
        float rowSr = 0.0f, rowSg = 0.0f, rowSb = 0.0f;
        for (int dx = 0; dx < 2 && xa + dx < width; ++dx) {
          float r, g, b;
          unpack1(in, xa + dx, r, g, b);
          rowSr += r;
          rowSg += g;
          rowSb += b;
          ++count;
        }
        sr += rowSr;
        sg += rowSg;
        sb += rowSb;
      }
      const float inv = 1.0f / float(count);
      const float R = sr * inv, G = sg * inv, B = sb * inv;
      const float Y = co_.kr * R + co_.kg * G + co_.kb * B;
      const float cb = (B - Y) / (2.0f * (1.0f - co_.kb));
      const float cr = (R - Y) / (2.0f * (1.0f - co_.kr));
      yuvStoreSample(dst_.data[1], dst_.stride[1], cx, chromaRow, 2,
                     yuvWriteClamp(quant_.chromaOutOffset + cb * quant_.chromaOutScale,
                                   quant_.maxValue));
      yuvStoreSample(dst_.data[2], dst_.stride[2], cx, chromaRow, 2,
                     yuvWriteClamp(quant_.chromaOutOffset + cr * quant_.chromaOutScale,
                                   quant_.maxValue));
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
    writeBlockScalar(chromaRow, rows, rowCount);
  }

  // Scalar reference for writeBlock. AVX2 fast paths are bit-identical to this (row-partial
  // chroma sums, division by 2*(1-k), left-associative luma matrix).
  void writeBlockScalar(int chromaRow, const float* const* rows, int rowCount) {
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
        // Row-partial sums: each row's pixels are added first, then the row totals are added.
        float rowSr = 0.0f, rowSg = 0.0f, rowSb = 0.0f;
        for (int dx = 0; dx < subW; ++dx) {
          const int x = cx * subW + dx;
          if (x >= width_) break;
          rowSr += hdr_ ? fromLinear(transfer_, r[x]) : r[x];
          rowSg += hdr_ ? fromLinear(transfer_, g[x]) : g[x];
          rowSb += hdr_ ? fromLinear(transfer_, b[x]) : b[x];
          ++count;
        }
        sr += rowSr;
        sg += rowSg;
        sb += rowSb;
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
