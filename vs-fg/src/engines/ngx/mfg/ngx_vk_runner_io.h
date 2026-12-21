#pragma once
// CPU <-> GPU frame packing/unpacking for NgxVkRunner (split out of ngx_vk_runner.h). Included by
// ngx_vk_runner.h inside namespace vdlssg after the class declaration.

inline void NgxVkRunner::packColor(const fg::PlaneView& frame, const fg::ColorFormat& format,
                                   uint16_t* dst) {
  const __m128i alpha = _mm_set1_epi16(0x3C00);  // 1.0 in half
  const bool yuv = format.isYuv();
  const bool hdr = fg::transferIsHdr(format.transfer);
  const int transfer = format.transfer;
  // Colour-buffer convention, kept in step with the D3D12 path (ngx_color_io.cpp):
  //  - RGBA16F (default): linear light. yuv.h already decodes PQ/HLG; RGBS arrives still encoded and
  //    is decoded here with toLinear().
  //  - VDLSSG_HDR_RGB10 (rgb10_): DLSSG.ColorBuffersHDR is set and the buffer holds PQ/HLG code
  //    values (the HDR10 convention). RGBS is already code; yuv.h's linear output is re-encoded.
  const bool decodeRgb = hdr && !yuv && !rgb10_;
  const bool encodeYuv = hdr && yuv && rgb10_;
  const fg::YuvQuant quant = yuv ? fg::yuvQuant(format.bits, format.fullRange) : fg::YuvQuant{};
  const fg::YuvCoefficients co = yuv ? fg::yuvCoefficients(format.matrix) : fg::YuvCoefficients{};
  vkmfg::parallelRows(height_, [&](uint32_t y0, uint32_t y1) {
    // YUV rows are converted into float RGB first, so the packing loop below reads the same layout
    // for either input kind.
    std::vector<float> rgb(yuv ? size_t(width_) * 3 : 0);
    float* rowR = yuv ? rgb.data() : nullptr;
    float* rowG = yuv ? rgb.data() + width_ : nullptr;
    float* rowB = yuv ? rgb.data() + size_t(width_) * 2 : nullptr;
    for (uint32_t y = y0; y < y1; ++y) {
      const float* r;
      const float* g;
      const float* b;
      if (yuv) {
        yuvRowToRgb(frame, format, int(width_), int(height_), int(y), quant, co, rowR, rowG,
                          rowB);
        r = rowR;
        g = rowG;
        b = rowB;
      } else {
        r = reinterpret_cast<const float*>(frame.data[0] + ptrdiff_t(y) * frame.stride[0]);
        g = reinterpret_cast<const float*>(frame.data[1] + ptrdiff_t(y) * frame.stride[1]);
        b = reinterpret_cast<const float*>(frame.data[2] + ptrdiff_t(y) * frame.stride[2]);
      }
      uint16_t* d = dst + size_t(y) * width_ * 4;
      uint32_t x = 0;
      if (decodeRgb) {
        // RGBS HDR arrives still PQ/HLG-encoded: decode eight pixels at a time through the AVX2
        // curve, then the same truncating conversion the scalar vkmfg::floatToHalf performs
        // (cvtps_ph toward zero).
        for (; x + 8 <= width_; x += 8) {
          packRgba16f8<true>(fg::simd::toLinear8(_mm256_loadu_ps(r + x), transfer),
                             fg::simd::toLinear8(_mm256_loadu_ps(g + x), transfer),
                             fg::simd::toLinear8(_mm256_loadu_ps(b + x), transfer),
                             d + size_t(x) * 4);
        }
        for (; x < width_; ++x) {
          d[4 * x + 0] = vkmfg::floatToHalf(fg::toLinear(transfer, r[x]));
          d[4 * x + 1] = vkmfg::floatToHalf(fg::toLinear(transfer, g[x]));
          d[4 * x + 2] = vkmfg::floatToHalf(fg::toLinear(transfer, b[x]));
          d[4 * x + 3] = 0x3C00u;  // alpha = 1.0
        }
        continue;
      }
      if (encodeYuv) {
        // YUV HDR under VDLSSG_HDR_RGB10: re-encode linear light back to PQ/HLG code values (the
        // opt-in HDR10 convention). Rare path, kept scalar.
        for (; x < width_; ++x) {
          d[4 * x + 0] = vkmfg::floatToHalf(fg::fromLinear(transfer, r[x]));
          d[4 * x + 1] = vkmfg::floatToHalf(fg::fromLinear(transfer, g[x]));
          d[4 * x + 2] = vkmfg::floatToHalf(fg::fromLinear(transfer, b[x]));
          d[4 * x + 3] = 0x3C00u;  // alpha = 1.0
        }
        continue;
      }
      // 8 pixels at a time: F16C converts r/g/b to half (truncation toward zero, matching the
      // scalar vkmfg::floatToHalf tail and the decodeRgb path), unpack/shuffle interleaves RGBA16F.
      for (; x + 8 <= width_; x += 8) {
        const __m128i hr = _mm256_cvtps_ph(_mm256_loadu_ps(r + x), _MM_FROUND_TO_ZERO);
        const __m128i hg = _mm256_cvtps_ph(_mm256_loadu_ps(g + x), _MM_FROUND_TO_ZERO);
        const __m128i hb = _mm256_cvtps_ph(_mm256_loadu_ps(b + x), _MM_FROUND_TO_ZERO);
        const __m128i rgLo = _mm_unpacklo_epi16(hr, hg);
        const __m128i rgHi = _mm_unpackhi_epi16(hr, hg);
        const __m128i baLo = _mm_unpacklo_epi16(hb, alpha);
        const __m128i baHi = _mm_unpackhi_epi16(hb, alpha);
        uint16_t* o = d + size_t(x) * 4;
        _mm_storeu_si128(reinterpret_cast<__m128i*>(o), _mm_unpacklo_epi32(rgLo, baLo));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(o + 8), _mm_unpackhi_epi32(rgLo, baLo));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(o + 16), _mm_unpacklo_epi32(rgHi, baHi));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(o + 24), _mm_unpackhi_epi32(rgHi, baHi));
      }
      for (; x < width_; ++x) {
        d[4 * x + 0] = vkmfg::floatToHalf(r[x]);
        d[4 * x + 1] = vkmfg::floatToHalf(g[x]);
        d[4 * x + 2] = vkmfg::floatToHalf(b[x]);
        d[4 * x + 3] = 0x3C00u;  // alpha = 1.0
      }
    }
  });
}

inline void NgxVkRunner::packMotion(const fg::PlaneView& mv, uint16_t* dst, uint32_t fieldW,
                                    uint32_t fieldH) {
  if (fieldW == 0) fieldW = motionWidth_;
  if (fieldH == 0) fieldH = motionHeight_;
  vkmfg::parallelRows(motionHeight_, [&](uint32_t y0, uint32_t y1) {
    for (uint32_t y = y0; y < y1; ++y) {
      const uint32_t sy = (std::min)(fieldH - 1, uint32_t(uint64_t(y) * fieldH / motionHeight_));
      const float* u = reinterpret_cast<const float*>(mv.data[0] + ptrdiff_t(sy) * mv.stride[0]);
      const float* v = reinterpret_cast<const float*>(mv.data[1] + ptrdiff_t(sy) * mv.stride[1]);
      uint16_t* d = dst + size_t(y) * motionWidth_ * 2;
      for (uint32_t x = 0; x < motionWidth_; ++x) {
        const uint32_t sx = (std::min)(fieldW - 1, uint32_t(uint64_t(x) * fieldW / motionWidth_));
        d[2 * x + 0] = vkmfg::floatToHalf(u[sx]);
        d[2 * x + 1] = vkmfg::floatToHalf(v[sx]);
      }
    }
  });
}

inline void NgxVkRunner::unpackColor(const fg::PlaneSink& sink, const fg::ColorFormat& format,
                                     int b) {
  // RGBA16F readback -> caller planes. Shared with the D3D12 readback (common/yuv.h): linear light
  // only goes back through the transfer curve when the buffer holds linear light (not the
  // VDLSSG_HDR_RGB10 code-value convention).
  const bool hdr = fg::transferIsHdr(format.transfer) && !rgb10_;
  const float* lut = hdr ? fg::halfFromLinearLut(format.transfer) : nullptr;
  const auto* raw = static_cast<const uint8_t*>(readPtr_[b]);
  const size_t pitch = size_t(width_) * 8;
  if (format.isYuv()) {
    const uint32_t chromaHeight =
        (height_ + uint32_t(format.subH) - 1) / uint32_t(format.subH);
    vkmfg::parallelRows(chromaHeight, [&](uint32_t c0, uint32_t c1) {
      fg::unpackRgba16fToYuvRows(sink, format, int(width_), int(height_), raw, pitch, lut, c0, c1);
    });
    return;
  }
  // RGBS float planes.
  vkmfg::parallelRows(height_, [&](uint32_t y0, uint32_t y1) {
    for (uint32_t y = y0; y < y1; ++y) {
      float* r = reinterpret_cast<float*>(sink.data[0] + ptrdiff_t(y) * sink.stride[0]);
      float* g = reinterpret_cast<float*>(sink.data[1] + ptrdiff_t(y) * sink.stride[1]);
      float* b = reinterpret_cast<float*>(sink.data[2] + ptrdiff_t(y) * sink.stride[2]);
      fg::unpackRgba16fRowRgb(raw + size_t(y) * pitch, int(width_), r, g, b, lut);
    }
  });
}
