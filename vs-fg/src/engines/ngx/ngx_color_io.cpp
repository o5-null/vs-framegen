// NGX/DLSS-G session. The call order mirrors spike/main.cpp, which is proven against the
// dlssg_for_sm86 proxy on an sm_86 card:
//   Init -> GetCapabilityParameters -> AllocateParameters -> CREATE_DLSSG -> two Eval passes.
// Never switch to the static nvsdk_ngx_s.lib: the dynamic loader is what brings the real
// _nvngx.dll in from the DriverStore so the proxy can hook Feature creation.

#include "engines/ngx/ngx_session.h"
#include "engines/ngx/ngx_internal.h"
#include "common/row_pool.h"

#include "gpu/d3d12/d3d12_ctx.h"
#include "common/fg_debug_log.h"
#include "common/fg_log.h"
#include "common/fg_props.h"
#include "common/color_pack.h"
#include "common/mat4.h"
#include "engines/ngx/ngx_lease.h"
#if defined(FG_PLUGIN_VDLSSG)
#include "engines/ngx/sr_session.h"
#endif
#include "gpu/d3d12/nvof_motion.h"
#include "common/yuv.h"

using fg::fromLinear;
using fg::toLinear;
using fg::transferIsHdr;
using fg::YuvCoefficients;
using fg::YuvQuant;
using fg::YuvRowWriter;
using fg::yuvCoefficients;
using fg::yuvQuant;
using fg::yuvRowToRgb;
using fg::yuvStoreSample;
using fg::yuvWriteClamp;

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <emmintrin.h>
#if defined(_M_AVX2) || defined(__AVX2__)
#include <immintrin.h>
#endif
#include <wrl/client.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers_dlssg.h>
#include <nvsdk_ngx_helpers_dlssg_d3d.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <thread>
#include <vector>

// The colour/motion transfer between the caller's planes and the GPU: upload, readback, and the
// constant inputs a video source has instead of engine motion vectors. Split out of
// ngx_session.cpp; the public entry points are the wrappers in ngx_session.h.
namespace vdlssg {
// RGBS planes, or planar YUV converted on the way, -> the colour upload buffer (A = 1). Rows go
// through the copy pitch, which is padded. The texture's format decides the packing: RGBA half for
// DLSS-G, packed 10:10:10:2 for XeSS-FG.
// `width`/`height` are the destination texture's, `srcWidth`/`srcHeight` the caller's planes. They
// differ with sr_order 0, where the engine runs at the target while the filter still delivers
// clip-sized frames: each row is read at the source geometry and written into the target's pitch.
// GPU YUV upload: copy the three planes as raw samples [Y | U | V] into the staging buffer and
// let kYuvBufferToRgbShader convert them (the same arithmetic as yuvRowToRgb on the host).
// `bytes` per sample matches the caller's bit depth; the planes are tightly packed.
bool UploadYuvGpu(Gpu& gpu, const PlaneView& frame, uint32_t width, uint32_t height,
                  const ColorFormat& format, std::string& error) {
  uint8_t* base = gpu.mapYuvIn(error);
  if (!base) return false;
  const size_t bps = size_t(format.bytesPerSample());
  const uint32_t cw = width / 2, ch = height / 2;
  const size_t yBytes = size_t(width) * height * bps;
  const size_t cBytes = size_t(cw) * ch * bps;
  uint8_t* yDst = base;
  uint8_t* uDst = base + yBytes;
  uint8_t* vDst = uDst + cBytes;
  const bool upTiming = std::getenv("VDLSSG_UP_TIMING") != nullptr;
  const auto upT0 = upTiming ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  const auto copyPlane = [&](const uint8_t* src, std::ptrdiff_t srcStride, uint8_t* dst,
                             uint32_t w, uint32_t h) {
    const size_t rowBytes = size_t(w) * bps;
    if (size_t(srcStride) == rowBytes) {
      std::memcpy(dst, src, rowBytes * h);
      return;
    }
    for (uint32_t y = 0; y < h; ++y)
      std::memcpy(dst + size_t(y) * rowBytes, src + std::ptrdiff_t(y) * srcStride, rowBytes);
  };
  parallelRows(height, [&](uint32_t y0, uint32_t y1) {
    const size_t rowBytes = size_t(width) * bps;
    for (uint32_t y = y0; y < y1; ++y)
      std::memcpy(yDst + size_t(y) * rowBytes, frame.data[0] + std::ptrdiff_t(y) * frame.stride[0],
                  rowBytes);
  });
  // Chroma rows are independent too and are a quarter of the luma bytes.
  const size_t cRow = size_t(cw) * bps;
  if (size_t(frame.stride[1]) == cRow && size_t(frame.stride[2]) == cRow) {
    std::memcpy(uDst, frame.data[1], cBytes);
    std::memcpy(vDst, frame.data[2], cBytes);
  } else {
    for (uint32_t y = 0; y < ch; ++y) {
      std::memcpy(uDst + size_t(y) * cRow, frame.data[1] + std::ptrdiff_t(y) * frame.stride[1],
                  cRow);
      std::memcpy(vDst + size_t(y) * cRow, frame.data[2] + std::ptrdiff_t(y) * frame.stride[2],
                  cRow);
    }
  }
  (void)copyPlane;
  if (upTiming) {
    const auto upT1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(upT1 - upT0).count();
    FGLOG_I("vdlssg", "gpu yuv upload memcpy %.3f ms (%ux%u)", ms, width, height);
  }
  gpu.unmapYuvIn();
  gpu.markGpuYuvUpload(format);
  return true;
}


bool UploadColorImpl(Gpu& gpu, const PlaneView& frame, uint32_t srcWidth, uint32_t srcHeight,
                     uint32_t width, uint32_t height, const ColorFormat& format, std::string& error,
                     const SrTarget* sr) {
  // GPU-side conversion: the host only memcpys the raw YUV planes to the staging buffer and the
  // colour texture is filled by the compute pass in recordUploadColor. Needs the same geometry as
  // the destination (the shader indexes whole frame), the RGBA16F colour texture, and no SR
  // target (the SR session uploads its own planes).
  if (format.isYuv() && gpu.gpuYuvUploadEnabled() && !sr && srcWidth == width &&
      srcHeight == height && gpu.colorFormat() == DXGI_FORMAT_R16G16B16A16_FLOAT &&
      std::getenv("VDLSSG_GPU_UPLOAD") != nullptr) {
    if (UploadYuvGpu(gpu, frame, width, height, format, error)) return true;
    if (!error.empty()) return false;
  }
  uint8_t* base = sr ? gpu.mapSrIn(error) : gpu.mapColor(error);
  if (!base) return false;
  const size_t pitch = size_t(sr ? gpu.srInRowPitch() : gpu.colorRowPitch());
  const bool tenBit = gpu.colorFormat() == DXGI_FORMAT_R10G10B10A2_UNORM;
  const bool yuv = format.isYuv();
  const YuvQuant quant = yuvQuant(format.bits, format.fullRange);
  const YuvCoefficients co = yuvCoefficients(format.matrix);
  const bool hdr = transferIsHdr(format.transfer);
  const int transfer = format.transfer;
  // The RGB10 HDR path follows the HDR10 convention: the buffer holds PQ/HLG code values, not
  // linear light. `yuvRowToRgb` gives us linear RGB, so put the curve back before packing.
  const bool rgb10Hdr =
      tenBit && hdr && std::getenv("VDLSSG_HDR_RGB10") != nullptr;
  const auto code = [&](float v) { return rgb10Hdr ? fromLinear(transfer, v) : v; };
  // yuvRowToRgb already decoded the curve; only RGBS arrives still encoded.
  const auto lin = [&](float v) { return (!yuv && hdr) ? toLinear(transfer, v) : v; };
  if (yuv && (srcWidth != width || srcHeight != height)) {
    // The YUV converter maps a whole picture, so it cannot serve a size change.
    error = "vdlssg: a super resolution upload cannot rescale planar YUV input";
    return false;
  }
  const bool upTiming = std::getenv("VDLSSG_UP_TIMING") != nullptr;
  const auto upT0 = upTiming ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  parallelRows(srcHeight, [&](uint32_t y0, uint32_t y1) {
    // A YUV source is converted a row at a time into these, so the packing loop below reads the
    // same layout either way.
    std::vector<float> rgb(yuv ? size_t(srcWidth) * 3 : 0);
    float* rowR = yuv ? rgb.data() : nullptr;
    float* rowG = yuv ? rgb.data() + srcWidth : nullptr;
    float* rowB = yuv ? rgb.data() + size_t(srcWidth) * 2 : nullptr;
    for (uint32_t y = y0; y < y1 && y < srcHeight; ++y) {
      const float* r;
      const float* g;
      const float* b;
      if (yuv) {
        yuvRowToRgb(frame, format, int(srcWidth), int(srcHeight), int(y), quant, co, rowR, rowG,
                    rowB);
        r = rowR;
        g = rowG;
        b = rowB;
      } else {
        r = reinterpret_cast<const float*>(frame.data[0] + y * frame.stride[0]);
        g = reinterpret_cast<const float*>(frame.data[1] + y * frame.stride[1]);
        b = reinterpret_cast<const float*>(frame.data[2] + y * frame.stride[2]);
      }
      if (tenBit) {
        auto* dst = reinterpret_cast<uint32_t*>(base + size_t(y) * pitch);
        for (uint32_t x = 0; x < srcWidth; ++x)
          dst[x] = packRgb10(code(lin(r[x])), code(lin(g[x])), code(lin(b[x])));
        continue;
      }
      auto* dst = reinterpret_cast<uint16_t*>(base + size_t(y) * pitch);
      uint32_t x = 0;
      if (hdr && !yuv) {
        // RGBS reaches us still PQ/HLG-encoded; decode before the engine sees it.
        for (; x < srcWidth; ++x) {
          dst[size_t(x) * 4 + 0] = floatToHalfFast(toLinear(transfer, r[x]));
          dst[size_t(x) * 4 + 1] = floatToHalfFast(toLinear(transfer, g[x]));
          dst[size_t(x) * 4 + 2] = floatToHalfFast(toLinear(transfer, b[x]));
          dst[size_t(x) * 4 + 3] = 0x3c00u;  // half(1.0)
        }
        continue;
      }
      for (; x + 4 <= srcWidth; x += 4) packRgba4(r + x, g + x, b + x, dst + size_t(x) * 4);
      for (; x < srcWidth; ++x) {
        dst[size_t(x) * 4 + 0] = floatToHalfFast(r[x]);
        dst[size_t(x) * 4 + 1] = floatToHalfFast(g[x]);
        dst[size_t(x) * 4 + 2] = floatToHalfFast(b[x]);
        dst[size_t(x) * 4 + 3] = 0x3c00u;  // half(1.0)
      }
    }
  });
  if (upTiming) {
    const auto upT1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(upT1 - upT0).count();
    const size_t srcHeld = srcWidth * srcHeight;
    FGLOG_I("vdlssg", "up8 yuv+pack %.3f ms (%ux%u %s)", ms, srcWidth, srcHeight, yuv ? "yuv" : "rgb");
  }
  if (sr) {
    gpu.unmapSrIn();
  } else {
    gpu.unmapColor();
  }
  return true;
}

// 8-bit packed values are stored at full 8-bit precision; the output frame may still be 10-bit or



// The colour texture the engine wrote -> the caller's planes. RGBS comes back unchanged; a YUV
// caller gets planar YUV, with chroma as a box average of the subW x subH block (what an encoder
// does, and what keeps a flat area neutral).
// `sr` reads the SR output readback instead of the frame-sized one: that is the upscaled frame,
// at a different size than the engine's colour texture.
bool ReadbackColorImpl(Gpu& gpu, const PlaneSink& out, uint32_t width, uint32_t height,
                       const ColorFormat& format, std::string& error, const SrTarget* sr) {
  // DLSS-G only: the engine's RGBA16F or RGB10 HDR buffer was already converted to packed planar
  // 4:2:0 on the GPU, so the PCIe transfer is 3.1 MB (8-bit) or 6.2 MB (10-bit) instead of 16.6 MB.
  // The host only unpacks the words and, when the output is wider than the packed depth, expands
  // the samples; RGB10 HDR samples are already PQ/HLG code, so no curve is applied here.
  if (!sr && gpu.yuv420Enabled() && format.isYuv()) {
    const uint8_t* packed = gpu.mapYuvReadback(error);
    if (!packed) return false;
    const auto* ysrc = reinterpret_cast<const uint32_t*>(packed);
    const uint32_t chromaWidth = width / 2;
    const uint32_t chromaHeight = height / 2;
    const int bytes = format.bytesPerSample();
    const int outBits = format.bits;
    const bool rbTiming = std::getenv("VDLSSG_RB_TIMING") != nullptr;
    auto rbT0 = rbTiming ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    auto rbT1 = rbT0;

    if (gpu.yuvBits() == 8) {
      // Four luma samples per uint, and two chroma pairs (U0|V0<<8|U1<<16|V1<<24) per uint.
      const uint32_t yWords = width / 4;
      const auto* uvs = ysrc + size_t(width) * height / 4;
      // Luma rows are independent (each writes only its own destination row from its own source
      // row), so hand them to the row pool the same way the float/HDR branches below do.
      if (bytes == 1) {
        // When the destination is tightly packed (the common VS YUV420P8 frame), the whole luma
        // plane is one contiguous block: a single memcpy avoids height row calls (2160 at 4K).
        if (out.stride[0] == std::ptrdiff_t(width)) {
          std::memcpy(out.data[0], ysrc, size_t(width) * height);
        } else {
          parallelRows(height, [&](uint32_t y0, uint32_t y1) {
            for (uint32_t y = y0; y < y1; ++y) {
              std::memcpy(out.data[0] + size_t(y) * out.stride[0], ysrc + size_t(y) * yWords, width);
            }
          });
        }
      } else {
        parallelRows(height, [&](uint32_t y0, uint32_t y1) {
          for (uint32_t y = y0; y < y1; ++y) {
            auto* row = reinterpret_cast<uint16_t*>(out.data[0] + size_t(y) * out.stride[0]);
            expand8RowTo16(reinterpret_cast<const uint8_t*>(ysrc + size_t(y) * yWords), row,
                           width, outBits);
          }
        });
      }
      // A 256-entry table keeps the chroma deinterleave cheap when the output is wider than 8 bit.
      // Built once outside the parallel region and only read inside it, so every band sees the
      // same table without a per-band copy.
      uint16_t lut8[256];
      if (bytes != 1) {
        for (int i = 0; i < 256; ++i) lut8[i] = expand8To(uint32_t(i), outBits);
      }
      const uint32_t uvWords = chromaWidth / 2;
      rbT1 = rbTiming ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
      parallelRows(chromaHeight, [&](uint32_t c0, uint32_t c1) {
        for (uint32_t cy = c0; cy < c1; ++cy) {
          uint8_t* uRow = out.data[1] + size_t(cy) * out.stride[1];
          uint8_t* vRow = out.data[2] + size_t(cy) * out.stride[2];
          const uint32_t* src = uvs + size_t(cy) * uvWords;
          uint32_t cx = 0;
#if defined(_M_AVX2) || defined(__AVX2__)
          // 8-bit case: the packed word is U0|V0<<8|U1<<16|V1<<24, so a 32-byte load holds eight
          // words (16 output chroma samples per plane). Two pshufb passes pick the even bytes into
          // one xmm for U and the odd bytes into another for V; that is ~10x the scalar loop.
          if (bytes == 1) {
            const __m128i uMask =
                _mm_setr_epi8(0, 2, 4, 6, 8, 10, 12, 14, -1, -1, -1, -1, -1, -1, -1, -1);
            const __m128i vMask =
                _mm_setr_epi8(1, 3, 5, 7, 9, 11, 13, 15, -1, -1, -1, -1, -1, -1, -1, -1);
            for (; cx + 8 <= uvWords; cx += 8) {
              const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + cx));
              const __m128i lo = _mm256_castsi256_si128(a);
              const __m128i hi = _mm256_extracti128_si256(a, 1);
              const __m128i u = _mm_unpacklo_epi64(_mm_shuffle_epi8(lo, uMask),
                                                   _mm_shuffle_epi8(hi, uMask));
              const __m128i vv = _mm_unpacklo_epi64(_mm_shuffle_epi8(lo, vMask),
                                                    _mm_shuffle_epi8(hi, vMask));
              _mm_storeu_si128(reinterpret_cast<__m128i*>(uRow + 2 * cx), u);
              _mm_storeu_si128(reinterpret_cast<__m128i*>(vRow + 2 * cx), vv);
            }
          }
#endif
          for (; cx < uvWords; ++cx) {
            const uint32_t v = src[cx];
            const uint32_t u0 = v & 0xffu, v0 = (v >> 8) & 0xffu;
            const uint32_t u1 = (v >> 16) & 0xffu, v1 = (v >> 24) & 0xffu;
            if (bytes == 1) {
              uRow[2 * cx + 0] = uint8_t(u0);
              uRow[2 * cx + 1] = uint8_t(u1);
              vRow[2 * cx + 0] = uint8_t(v0);
              vRow[2 * cx + 1] = uint8_t(v1);
            } else {
              auto* u16 = reinterpret_cast<uint16_t*>(uRow);
              auto* v16 = reinterpret_cast<uint16_t*>(vRow);
              u16[2 * cx + 0] = lut8[u0];
              u16[2 * cx + 1] = lut8[u1];
              v16[2 * cx + 0] = lut8[v0];
              v16[2 * cx + 1] = lut8[v1];
            }
          }
        }
      });
    } else {
      // 10-bit: one luma sample per 16-bit lane, one chroma sample per uint (U low, V high).
      const auto* uvs = ysrc + size_t(width) * height / 2;
      if (bytes == 2 && outBits == 10) {
        parallelRows(height, [&](uint32_t y0, uint32_t y1) {
          for (uint32_t y = y0; y < y1; ++y) {
            std::memcpy(out.data[0] + size_t(y) * out.stride[0], ysrc + size_t(y) * (width / 2),
                        size_t(width) * 2);
          }
        });
      } else {
        parallelRows(height, [&](uint32_t y0, uint32_t y1) {
          for (uint32_t y = y0; y < y1; ++y) {
            uint8_t* row = out.data[0] + size_t(y) * out.stride[0];
            const uint32_t* src = ysrc + size_t(y) * (width / 2);
            for (uint32_t x = 0; x < width; ++x) {
              const uint32_t v = (src[x >> 1] >> ((x & 1u) * 16)) & 0xffffu;
              if (bytes == 1) {
                row[x] = uint8_t(expand10To(v, 8));
              } else {
                reinterpret_cast<uint16_t*>(row)[x] = expand10To(v, outBits);
              }
            }
          }
        });
      }
      parallelRows(chromaHeight, [&](uint32_t c0, uint32_t c1) {
        for (uint32_t cy = c0; cy < c1; ++cy) {
          uint8_t* uRow = out.data[1] + size_t(cy) * out.stride[1];
          uint8_t* vRow = out.data[2] + size_t(cy) * out.stride[2];
          const uint32_t* src = uvs + size_t(cy) * chromaWidth;
          for (uint32_t cx = 0; cx < chromaWidth; ++cx) {
            const uint32_t v = src[cx];
            const uint32_t u = v & 0xffffu, w = (v >> 16) & 0xffffu;
            if (bytes == 1) {
              uRow[cx] = uint8_t(expand10To(u, 8));
              vRow[cx] = uint8_t(expand10To(w, 8));
            } else {
              auto* u16 = reinterpret_cast<uint16_t*>(uRow);
              auto* v16 = reinterpret_cast<uint16_t*>(vRow);
              u16[cx] = expand10To(u, outBits);
              v16[cx] = expand10To(w, outBits);
            }
          }
        }
      });
    }
    if (rbTiming) {
      const auto rbT2 = std::chrono::steady_clock::now();
      const auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
      FGLOG_I("vdlssg", "rb8 y=%.3f chroma=%.3f", ms(rbT0, rbT1), ms(rbT1, rbT2));
    }
    gpu.unmapYuvReadback();
    return true;
  }

  const uint8_t* raw = sr ? gpu.mapSrReadback(error) : gpu.mapReadback(error);
  if (!raw) return false;
  const size_t pitch = size_t(sr ? gpu.srOutRowPitch() : gpu.colorRowPitch());
  const bool tenBit = gpu.colorFormat() == DXGI_FORMAT_R10G10B10A2_UNORM;
  const auto unpackRow = [&](int y, float* r, float* g, float* b) {
    if (tenBit) {
      // The runtime wrote R10G10B10A2: unpack the three colour channels, drop alpha.
      const auto* src = reinterpret_cast<const uint32_t*>(raw + size_t(y) * pitch);
      for (uint32_t x = 0; x < width; ++x) {
        const uint32_t v = src[x];
        r[x] = from10(v);
        g[x] = from10(v >> 10);
        b[x] = from10(v >> 20);
      }
      return;
    }
    const auto* src = reinterpret_cast<const uint16_t*>(raw + size_t(y) * pitch);
    uint32_t x = 0;
    for (; x + 4 <= width; x += 4) unpackRgba4(src + size_t(x) * 4, r + x, g + x, b + x);
    for (; x < width; ++x) {
      r[x] = halfToFloatFast(src[size_t(x) * 4 + 0]);
      g[x] = halfToFloatFast(src[size_t(x) * 4 + 1]);
      b[x] = halfToFloatFast(src[size_t(x) * 4 + 2]);
    }
  };

  if (!format.isYuv()) {
    const bool hdr = transferIsHdr(format.transfer);
    const int transfer = format.transfer;
    parallelRows(height, [&](uint32_t y0, uint32_t y1) {
      for (uint32_t y = y0; y < y1; ++y) {
        float* r = reinterpret_cast<float*>(out.data[0] + y * out.stride[0]);
        float* g = reinterpret_cast<float*>(out.data[1] + y * out.stride[1]);
        float* b = reinterpret_cast<float*>(out.data[2] + y * out.stride[2]);
        unpackRow(int(y), r, g, b);
        if (hdr) {
          for (uint32_t x = 0; x < width; ++x) {
            r[x] = fromLinear(transfer, r[x]);
            g[x] = fromLinear(transfer, g[x]);
            b[x] = fromLinear(transfer, b[x]);
          }
        }
      }
    });
    if (sr) {
      gpu.unmapSrReadback();
    } else {
      gpu.unmapReadback();
    }
    return true;
  }

  // XeSS writes packed 10-bit colour, where the fused half path below does not apply. Keep the
  // row-buffer writer for that (rare) case; DLSS-G always lands in RGBA16F.
  if (tenBit) {
    // RGB10 HDR: the engine's buffer is already PQ/HLG code, so do not apply the curve again.
    fg::ColorFormat writerFormat = format;
    if (tenBit && transferIsHdr(format.transfer) &&
        std::getenv("VDLSSG_HDR_RGB10") != nullptr)
      writerFormat.transfer = 2;
    YuvRowWriter writer;
    writer.bind(out, writerFormat, int(width), int(height));
    const int subH = format.subH;
    parallelRows(uint32_t(writer.chromaRows()), [&](uint32_t c0, uint32_t c1) {
      std::vector<float> rgb(size_t(width) * 3 * size_t(subH));
      const float* rows[6] = {};
      for (uint32_t cy = c0; cy < c1; ++cy) {
        int count = 0;
        for (int dy = 0; dy < subH; ++dy) {
          const int y = int(cy) * subH + dy;
          if (y >= int(height)) break;
          float* r = rgb.data() + size_t(count) * 3 * size_t(width);
          unpackRow(y, r, r + width, r + size_t(width) * 2);
          rows[count * 3 + 0] = r;
          rows[count * 3 + 1] = r + width;
          rows[count * 3 + 2] = r + size_t(width) * 2;
          ++count;
        }
        writer.writeBlock(int(cy), rows, count);
      }
    });
    if (sr) {
      gpu.unmapSrReadback();
    } else {
      gpu.unmapReadback();
    }
    return true;
  }

  // Fused half -> YUV. The old path unpacked each band into float RGB and then walked it again to
  // write luma and chroma; here both come out of the same half load, two pixels per vector
  // conversion. Chroma stays a box average of the subW x subH block, matching YuvRowWriter.
  const YuvQuant quant = yuvQuant(format.bits, format.fullRange);
  const YuvCoefficients co = yuvCoefficients(format.matrix);
  const bool hdr = transferIsHdr(format.transfer);
  const int transfer = format.transfer;
  const auto enc = [&](float v) { return hdr ? fromLinear(transfer, v) : v; };
  const int subW = format.subW, subH = format.subH;
  const int chromaWidth = (width + subW - 1) / subW;
  const int chromaHeight = (height + subH - 1) / subH;
  const int bytes = format.bytesPerSample();
  parallelRows(uint32_t(chromaHeight), [&](uint32_t c0, uint32_t c1) {
    for (uint32_t cy = c0; cy < c1; ++cy) {
      const uint32_t y0 = cy * uint32_t(subH);
      const uint32_t rows = (y0 + uint32_t(subH) <= height) ? uint32_t(subH) : height - y0;
      for (uint32_t cx = 0; cx < uint32_t(chromaWidth); ++cx) {
        const uint32_t x0 = cx * uint32_t(subW);
        const uint32_t cols = (x0 + uint32_t(subW) <= width) ? uint32_t(subW) : width - x0;
        float sr = 0.0f, sg = 0.0f, sb = 0.0f;
        for (uint32_t dy = 0; dy < rows; ++dy) {
          const uint32_t y = y0 + dy;
          const auto* src = reinterpret_cast<const uint16_t*>(raw + size_t(y) * pitch);
          if (cols == 2) {
            float p[8];
            loadRgba2(src + size_t(x0) * 4, p);
            for (uint32_t i = 0; i < 2; ++i) {
              const float r = enc(p[i * 4 + 0]), g = enc(p[i * 4 + 1]), b = enc(p[i * 4 + 2]);
              const float Y = co.kr * r + co.kg * g + co.kb * b;
              yuvStoreSample(out.data[0], out.stride[0], int(x0 + i), int(y), bytes,
                             yuvWriteClamp(quant.lumaOutOffset + Y * quant.lumaOutScale,
                                           quant.maxValue));
              sr += r;
              sg += g;
              sb += b;
            }
          } else {
            for (uint32_t dx = 0; dx < cols; ++dx) {
              const auto* s = src + size_t(x0 + dx) * 4;
              const float r = enc(halfToFloatFast(s[0]));
              const float g = enc(halfToFloatFast(s[1]));
              const float b = enc(halfToFloatFast(s[2]));
              const float Y = co.kr * r + co.kg * g + co.kb * b;
              yuvStoreSample(out.data[0], out.stride[0], int(x0 + dx), int(y), bytes,
                             yuvWriteClamp(quant.lumaOutOffset + Y * quant.lumaOutScale,
                                           quant.maxValue));
              sr += r;
              sg += g;
              sb += b;
            }
          }
        }
        const float inv = 1.0f / float(rows * cols);
        const float R = sr * inv, G = sg * inv, B = sb * inv;
        const float Y = co.kr * R + co.kg * G + co.kb * B;
        const float cb = (B - Y) / (2.0f * (1.0f - co.kb));
        const float cr = (R - Y) / (2.0f * (1.0f - co.kr));
        yuvStoreSample(out.data[1], out.stride[1], int(cx), int(cy), bytes,
                       yuvWriteClamp(quant.chromaOutOffset + cb * quant.chromaOutScale,
                                     quant.maxValue));
        yuvStoreSample(out.data[2], out.stride[2], int(cx), int(cy), bytes,
                       yuvWriteClamp(quant.chromaOutOffset + cr * quant.chromaOutScale,
                                     quant.maxValue));
      }
    }
  });
  if (sr) {
    gpu.unmapSrReadback();
  } else {
    gpu.unmapReadback();
  }
  return true;
}

// Motion field in the runtime's convention: R16G16_FLOAT per texel, units of frame pixels
// (mvecScale is 1/w,1/h regardless of how coarse the texture is), pointing from this frame back
// to the previous one. The texture covers gpu.motionWidth() x gpu.motionHeight(), which equals the
// frame size for a per-pixel field and half of it for a per-2x2-block field.
// `always` copies the field on every pass instead of only the first one: a real field changes with
// every frame, and only the constant zero fallback can be filled once.
bool UploadMotionImpl(Gpu& gpu, const PlaneView& mv, std::string& error, const SrTarget* sr,
                      uint32_t srcWidth, uint32_t srcHeight, bool always) {
  uint8_t* base = sr ? gpu.mapSrMotion(error) : gpu.mapMotion(error);
  if (!base) return false;
  const size_t pitch = size_t(sr ? gpu.srMotionRowPitch() : gpu.motionRowPitch());
  const uint32_t height = sr ? gpu.srInHeight() : gpu.motionHeight();
  const uint32_t width = sr ? gpu.srInWidth() : gpu.motionWidth();
  // The field is resampled to the texture's size on the way in: a caller can hand a half-size
  // estimator output for a full-size frame, and with super resolution the texture is the SR input's
  // size while the field is the clip's. Texture row y reads field row y * fieldHeight / height, and
  // texture column x reads field column x * fieldWidth / width.
  const uint32_t fieldWidth = srcWidth ? srcWidth : width;
  const uint32_t fieldHeight = srcHeight ? srcHeight : height;
  parallelRows(height, [&](uint32_t y0, uint32_t y1) {
    for (uint32_t y = y0; y < y1; ++y) {
      auto* dst = reinterpret_cast<uint16_t*>(base + size_t(y) * pitch);
      const uint32_t sy = (std::min)(fieldHeight - 1, uint32_t(uint64_t(y) * fieldHeight / height));
      const float* u = reinterpret_cast<const float*>(mv.data[0] + ptrdiff_t(sy) * mv.stride[0]);
      const float* v = reinterpret_cast<const float*>(mv.data[1] + ptrdiff_t(sy) * mv.stride[1]);
      for (uint32_t x = 0; x < width; ++x) {
        const uint32_t sx = (std::min)(fieldWidth - 1, uint32_t(uint64_t(x) * fieldWidth / width));
        dst[size_t(x) * 2 + 0] = floatToHalfFast(u[sx]);
        dst[size_t(x) * 2 + 1] = floatToHalfFast(v[sx]);
      }
    }
  });
  if (sr) {
    gpu.unmapSrMotion();
  } else {
    gpu.unmapMotion();
  }
  // A field that changes per frame has to reach the texture every pass; the zero fallback was
  // already copied at init and recordPreEvaluate does not repeat it unless copyMotion is set.
  (void)always;
  return true;
}

// Depth is a constant 0.5 and motion is all zeros, filled once (the copy to the texture re-runs
// every pass). Both textures are mandatory: the runtime rejects a null pointer for either one
// with 0xbad0000a ("required input 'depth_curr' / 'mvec_curr2prev' missing or nullptr"). Only the
// contents are free to be constant - a 0.05 / 0.5 / 0.95 depth sweep and LCG noise all render
// bit-identical output, because video has no engine-provided MV for depth to disambiguate.
// A caller-supplied motion clip overwrites the motion half of this through uploadMotion.
bool fillConstantInputs(Gpu& gpu, uint32_t width, uint32_t height, std::string& error,
                        bool motion) {
  uint8_t* depth = gpu.mapDepth(error);
  if (!depth) return false;
  for (uint32_t y = 0; y < height; ++y) {
    auto* row = reinterpret_cast<uint32_t*>(depth + size_t(y) * gpu.depthRowPitch());
    for (uint32_t x = 0; x < width; ++x) row[x] = 0x3f000000u;  // 0.5f
  }
  gpu.unmapDepth();

  // A session whose caller supplies motion fields leaves its motion texture to uploadMotion: the
  // field changes every frame, so the zero fill would only be overwritten.
  if (!motion) return true;
  uint8_t* motionBase = gpu.mapMotion(error);
  if (!motionBase) return false;
  // Only reached when no motion clip was configured. It is not a constant pan: DLSS-G treats all
  // zeros as "no engine-provided MV". A clip overrides this entirely (motion=false above), because
  // a zero field left in place under SR read as the picture being static.
  for (uint32_t y = 0; y < gpu.motionHeight(); ++y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(motionBase + size_t(y) * gpu.motionRowPitch());
    for (uint32_t x = 0; x < gpu.motionWidth(); ++x) {
      row[2 * x + 0] = 0;
      row[2 * x + 1] = 0;
    }
  }
  gpu.unmapMotion();
  return true;
}



bool uploadColor(Gpu& gpu, const PlaneView& frame, uint32_t width, uint32_t height,
                 const ColorFormat& format, std::string& error, const SrTarget* sr,
                 uint32_t srcWidth, uint32_t srcHeight) {
  return UploadColorImpl(gpu, frame, srcWidth ? srcWidth : width, srcHeight ? srcHeight : height,
                         width, height, format, error, sr);
}

bool readbackColor(Gpu& gpu, const PlaneSink& out, uint32_t width, uint32_t height,
                   const ColorFormat& format, std::string& error, const SrTarget* sr) {
  return ReadbackColorImpl(gpu, out, width, height, format, error, sr);
}

bool uploadMotion(Gpu& gpu, const PlaneView& mv, std::string& error, const SrTarget* sr,
                  uint32_t srcWidth, uint32_t srcHeight) {
  return UploadMotionImpl(gpu, mv, error, sr, srcWidth, srcHeight, true);
}

bool fillSrConstantInputs(Gpu& gpu, uint32_t width, uint32_t height, std::string& error) {
  return fillConstantInputs(gpu, width, height, error);
}

}  // namespace vdlssg