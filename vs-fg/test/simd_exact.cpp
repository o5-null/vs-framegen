// Bit-exactness test for the AVX2 vs scalar colour paths.
//
// Standalone program (not part of the CMake targets). From the repo root in an x64 MSVC developer
// prompt (vcvars64.bat):
//   cl /nologo /std:c++17 /O2 /arch:AVX2 /EHsc /utf-8 /I vs-fg\src vs-fg\test\simd_exact.cpp /Fe:simd_exact.exe
//   simd_exact.exe
// To keep the repo clean, build into a temp directory instead:
//   cl /nologo /std:c++17 /O2 /arch:AVX2 /EHsc /utf-8 /I vs-fg\src vs-fg\test\simd_exact.cpp ^
//      /Fo:%TEMP%\simd_exact.obj /Fe:%TEMP%\simd_exact.exe && %TEMP%\simd_exact.exe
// Exit code 0 means every check passed.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "common/color_pack.h"
#include "common/row_pool.h"
#include "common/transfer.h"
#include "common/yuv.h"

namespace {

int g_failures = 0;

void fail(const std::string& msg) {
  if (g_failures < 40) std::printf("FAIL: %s\n", msg.c_str());
  ++g_failures;
}

uint32_t fbits(float f) {
  uint32_t b = 0;
  std::memcpy(&b, &f, sizeof(b));
  return b;
}

bool sameBits(float a, float b) { return fbits(a) == fbits(b); }

uint32_t nextU32(uint64_t& s) {
  s ^= s << 13;
  s ^= s >> 7;
  s ^= s << 17;
  return uint32_t(s >> 32);
}

float randRange(uint64_t& s, float lo, float hi) {
  const float u = float(nextU32(s) >> 8) / float(1u << 24);
  return lo + (hi - lo) * u;
}

// ── transfer.h: scalar toLinear vs simd::toLinear8 ──────────────────────────────────────────────
void checkToLinearBatch(const float in[8], int transfer, const char* what) {
  alignas(32) float out[8];
  const __m256 v = _mm256_load_ps(in);
  _mm256_store_ps(out, fg::simd::toLinear8(v, transfer));
  for (int i = 0; i < 8; ++i) {
    const float ref = fg::toLinear(transfer, in[i]);
    if (!sameBits(ref, out[i])) {
      fail(std::string("toLinear mismatch ") + what + " transfer=" + std::to_string(transfer) +
           " in=" + std::to_string(double(in[i])) + " ref=" + std::to_string(fbits(ref)) +
           " vec=" + std::to_string(fbits(out[i])));
    }
  }
}

void testTransfer() {
  const int transfers[] = {fg::kTransferPQ, fg::kTransferHLG, fg::kTransferUnspecified};

  // Every half-float value (covers subnormals, normals, inf and NaN).
  for (int t : transfers) {
    alignas(32) float in[8];
    for (uint32_t base = 0; base < 65536; base += 8) {
      for (int i = 0; i < 8; ++i) in[i] = fg::halfBitsToFloat(uint16_t(base + i));
      checkToLinearBatch(in, t, "half-pattern");
    }
  }

  // Dense grid over [-1/64, 1 + 1/64] plus special values.
  const float specials[] = {
      0.0f,        -0.0f,       std::numeric_limits<float>::denorm_min(),
      -std::numeric_limits<float>::denorm_min(), 1e-30f, -1e-30f,
      0.5f,        std::nextafter(0.5f, 0.0f),  std::nextafter(0.5f, 1.0f),
      1.0f,        std::nextafter(1.0f, 0.0f),  std::nextafter(1.0f, 2.0f),
      2.0f,        -2.0f,       std::numeric_limits<float>::infinity(),
      -std::numeric_limits<float>::infinity(),
      std::numeric_limits<float>::quiet_NaN(),
      -std::numeric_limits<float>::quiet_NaN()};
  for (int t : transfers) {
    alignas(32) float in[8];
    int k = 0;
    for (float v : specials) {
      in[k++] = v;
      if (k == 8) {
        checkToLinearBatch(in, t, "special");
        k = 0;
      }
    }
    if (k != 0) {
      while (k < 8) in[k++] = 0.0f;
      checkToLinearBatch(in, t, "special-tail");
    }
    // Grid: 1/65536 steps from -1024/65536 to 66560/65536.
    for (int base = -1024; base <= 66560; base += 8) {
      for (int i = 0; i < 8; ++i) in[i] = float(base + i) / 65536.0f;
      checkToLinearBatch(in, t, "grid");
    }
    // Random float bit patterns (2M samples per transfer).
    uint64_t s = 0x123456789abcdefULL ^ uint64_t(t);
    for (int n = 0; n < 2000000; n += 8) {
      for (int i = 0; i < 8; ++i) {
        const uint32_t b = nextU32(s);
        std::memcpy(&in[i], &b, sizeof(b));
      }
      checkToLinearBatch(in, t, "random");
    }
  }
}

// ── d3d12_ctx.h: half conversions ───────────────────────────────────────────────────────────────
void checkHalfRoundTrip(float f) {
  const uint16_t fast = vdlssg::floatToHalfFast(f);
  const uint16_t slow = vdlssg::floatToHalf(f);
  if (fast != slow) {
    fail("floatToHalf mismatch fbits=" + std::to_string(fbits(f)) + " fast=" +
         std::to_string(fast) + " slow=" + std::to_string(slow));
  }
}

uint16_t truncHalfRef(float value) {
  uint32_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  const uint32_t sign = (bits >> 16) & 0x8000u;
  const int32_t exponent = int32_t((bits >> 23) & 0xffu) - 127 + 15;
  const uint32_t mantissa = bits & 0x7fffffu;
  if (exponent >= 0x1f) return uint16_t(sign | 0x7c00u);
  if (exponent <= 0) {
    if (exponent < -10) return uint16_t(sign);
    const uint32_t m = mantissa | 0x800000u;
    return uint16_t(sign | (m >> uint32_t(14 - exponent)));
  }
  return uint16_t(sign | (uint32_t(exponent) << 10) | (mantissa >> 13));
}

void testHalfConversion() {
  // Every half pattern -> float.
  for (uint32_t h = 0; h < 65536; ++h) {
    const float a = vdlssg::halfToFloatFast(uint16_t(h));
    const float b = vdlssg::halfToFloat(uint16_t(h));
    if (!sameBits(a, b)) {
      fail("halfToFloat mismatch h=" + std::to_string(h) + " fast=" +
           std::to_string(fbits(a)) + " slow=" + std::to_string(fbits(b)));
    }
  }
  // Every half value, its neighbours, and the exact tie between adjacent half values.
  for (uint32_t h = 0; h < 0x7bff; ++h) {
    const float f0 = vdlssg::halfToFloat(uint16_t(h));
    const float f1 = vdlssg::halfToFloat(uint16_t(h + 1));
    checkHalfRoundTrip(f0);
    checkHalfRoundTrip(-f0);
    const float mid = f0 + (f1 - f0) * 0.5f;
    checkHalfRoundTrip(mid);
    checkHalfRoundTrip(-mid);
    checkHalfRoundTrip(std::nextafter(mid, 0.0f));
    checkHalfRoundTrip(std::nextafter(mid, std::numeric_limits<float>::infinity()));
  }
  // Max finite, overflow boundary, specials and random float bit patterns.
  const float specials[] = {
      65504.0f, 65519.999f, 65520.0f, 65535.0f, 65536.0f, 1e30f, -1e30f,
      std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(),
      std::numeric_limits<float>::quiet_NaN(),
      -std::numeric_limits<float>::quiet_NaN(), 0.0f, -0.0f,
      std::numeric_limits<float>::denorm_min(), -std::numeric_limits<float>::denorm_min()};
  for (float v : specials) checkHalfRoundTrip(v);
  uint64_t s = 0x9E3779B97F4A7C15ULL;
  for (int i = 0; i < 4000000; ++i) {
    const uint32_t b = nextU32(s);
    float f = 0.0f;
    std::memcpy(&f, &b, sizeof(f));
    checkHalfRoundTrip(f);
  }
}

void testPackRgba() {
  uint64_t s = 0xabcdef0123456789ULL;
  alignas(32) float r[8], g[8], b[8];
  for (int iter = 0; iter < 200000; ++iter) {
    for (int i = 0; i < 8; ++i) {
      // Mostly [0,1] plus wider values, negative, ties and random bit patterns.
      const uint32_t mode = nextU32(s) % 16;
      if (mode == 0) {
        const uint32_t bits = nextU32(s);
        std::memcpy(&r[i], &bits, sizeof(bits));
      } else {
        r[i] = randRange(s, -4.0f, 4.0f);
      }
      g[i] = (mode == 1) ? vdlssg::halfToFloat(uint16_t(nextU32(s))) : randRange(s, -4.0f, 4.0f);
      b[i] = randRange(s, -4.0f, 4.0f);
    }
    alignas(32) uint16_t dst[32];
    vdlssg::packRgba16f8<false>(_mm256_load_ps(r), _mm256_load_ps(g), _mm256_load_ps(b), dst);
    for (int i = 0; i < 8; ++i) {
      const uint16_t hr = vdlssg::floatToHalfFast(r[i]);
      const uint16_t hg = vdlssg::floatToHalfFast(g[i]);
      const uint16_t hb = vdlssg::floatToHalfFast(b[i]);
      if (dst[i * 4 + 0] != hr || dst[i * 4 + 1] != hg || dst[i * 4 + 2] != hb ||
          dst[i * 4 + 3] != 0x3c00) {
        fail("packRgba16f8<false> mismatch at iter " + std::to_string(iter) + " lane " +
             std::to_string(i));
        break;
      }
    }
    // Truncation mode on finite in-range values.
    for (int i = 0; i < 8; ++i) {
      r[i] = randRange(s, -64.0f, 64.0f);
      g[i] = randRange(s, -64.0f, 64.0f);
      b[i] = randRange(s, -64.0f, 64.0f);
    }
    vdlssg::packRgba16f8<true>(_mm256_load_ps(r), _mm256_load_ps(g), _mm256_load_ps(b), dst);
    for (int i = 0; i < 8; ++i) {
      const uint16_t hr = truncHalfRef(r[i]);
      const uint16_t hg = truncHalfRef(g[i]);
      const uint16_t hb = truncHalfRef(b[i]);
      if (dst[i * 4 + 0] != hr || dst[i * 4 + 1] != hg || dst[i * 4 + 2] != hb ||
          dst[i * 4 + 3] != 0x3c00) {
        fail("packRgba16f8<true> mismatch at iter " + std::to_string(iter) + " lane " +
             std::to_string(i));
        break;
      }
    }
  }
  // packRgba4 (AVX2) vs scalar floatToHalfFast.
  for (int iter = 0; iter < 20000; ++iter) {
    float pr[4], pg[4], pb[4];
    for (int i = 0; i < 4; ++i) {
      pr[i] = randRange(s, -4.0f, 4.0f);
      pg[i] = randRange(s, -4.0f, 4.0f);
      pb[i] = randRange(s, -4.0f, 4.0f);
    }
    uint16_t dst[16];
    vdlssg::packRgba4(pr, pg, pb, dst);
    for (int i = 0; i < 4; ++i) {
      if (dst[i * 4 + 0] != vdlssg::floatToHalfFast(pr[i]) ||
          dst[i * 4 + 1] != vdlssg::floatToHalfFast(pg[i]) ||
          dst[i * 4 + 2] != vdlssg::floatToHalfFast(pb[i]) || dst[i * 4 + 3] != 0x3c00) {
        fail("packRgba4 mismatch at iter " + std::to_string(iter));
        break;
      }
    }
  }
}

void testExpand8Row() {
  uint64_t s = 0x55aa55aa12345678ULL;
  const int bitsList[] = {0, 7, 8, 9, 10, 11, 12, 13, 14, 16, 17};
  const uint32_t counts[] = {0, 1, 7, 8, 9, 15, 16, 17, 31, 64};
  std::vector<uint8_t> src(64);
  std::vector<uint16_t> dst(64);
  for (int bits : bitsList) {
    for (uint32_t count : counts) {
      for (auto& v : src) v = uint8_t(nextU32(s));
      std::fill(dst.begin(), dst.end(), uint16_t(0xBEEF));
      vdlssg::expand8RowTo16(src.data(), dst.data(), count, bits);
      for (uint32_t i = 0; i < 64; ++i) {
        const uint16_t want = (i < count) ? vdlssg::expand8To(src[i], bits) : uint16_t(0xBEEF);
        if (dst[i] != want) {
          fail("expand8RowTo16 mismatch bits=" + std::to_string(bits) + " count=" +
               std::to_string(count) + " i=" + std::to_string(i) + " got=" +
               std::to_string(dst[i]) + " want=" + std::to_string(want));
          break;
        }
      }
    }
  }
}

// ── yuv.h: YUV -> RGB rows and RGBA16F -> YUV packing ──────────────────────────────────────────
struct YuvFrame {
  fg::ColorFormat fmt;
  int w = 0, h = 0, cw = 0, ch = 0, bytes = 1;
  std::vector<uint8_t> y, u, v;
  std::ptrdiff_t sy = 0, su = 0, sv = 0;

  void init(const fg::ColorFormat& f, int width, int height) {
    fmt = f;
    w = width;
    h = height;
    bytes = f.bytesPerSample();
    cw = (w + f.subW - 1) / f.subW;
    ch = (h + f.subH - 1) / f.subH;
    sy = std::ptrdiff_t(w) * bytes + 32;
    su = std::ptrdiff_t(cw) * bytes + 32;
    sv = su;
    y.assign(size_t(h) * sy, 0xA5);
    u.assign(size_t(ch) * su, 0xA5);
    v.assign(size_t(ch) * sv, 0xA5);
  }
  void randomize(uint64_t& s) {
    const uint32_t maxV = (1u << fmt.bits) - 1u;
    auto fill = [&](std::vector<uint8_t>& plane, int rows, int cols, std::ptrdiff_t stride) {
      for (int r = 0; r < rows; ++r) {
        uint8_t* row = plane.data() + std::ptrdiff_t(r) * stride;
        for (int c = 0; c < cols; ++c) {
          const uint32_t val = nextU32(s) % (maxV + 1u);
          if (bytes == 1) {
            row[c] = uint8_t(val);
          } else {
            const uint16_t v16 = uint16_t(val);
            std::memcpy(row + c * 2, &v16, 2);
          }
        }
      }
    };
    fill(y, h, w, sy);
    fill(u, ch, cw, su);
    fill(v, ch, cw, sv);
  }
  fg::PlaneView view() const {
    fg::PlaneView pv;
    pv.data[0] = y.data();
    pv.data[1] = u.data();
    pv.data[2] = v.data();
    pv.stride[0] = sy;
    pv.stride[1] = su;
    pv.stride[2] = sv;
    return pv;
  }
  fg::PlaneSink sink() {
    fg::PlaneSink ps;
    ps.data[0] = y.data();
    ps.data[1] = u.data();
    ps.data[2] = v.data();
    ps.stride[0] = sy;
    ps.stride[1] = su;
    ps.stride[2] = sv;
    return ps;
  }
};

void testYuvRowToRgb() {
  using namespace fg;
  const int widths[] = {1, 2, 3, 7, 8, 9, 15, 16, 17, 31, 32, 33};
  const int heights[] = {1, 2, 3, 4, 5};
  const int transfers[] = {2, kTransferPQ, kTransferHLG};
  uint64_t s = 0x0f1e2d3c4b5a6978ULL;
  for (int bits : {8, 10}) {
    for (bool fullRange : {false, true}) {
      for (int matrix : {1, 4, 9}) {
        for (int loc = 0; loc <= 3; ++loc) {
          for (int transfer : transfers) {
            ColorFormat fmt;
            fmt.space = ColorSpace::Yuv;
            fmt.bits = bits;
            fmt.subW = 2;
            fmt.subH = 2;
            fmt.fullRange = fullRange;
            fmt.matrix = matrix;
            fmt.chromaLocation = loc;
            fmt.transfer = transfer;
            const float shiftX = (loc == 1 || loc == 3) ? 1.0f : 0.0f;
            const float shiftY = (loc == 2 || loc == 3) ? 1.0f : 0.0f;
            const YuvQuant quant = yuvQuant(bits, fullRange);
            const YuvCoefficients co = yuvCoefficients(matrix);
            for (int w : widths) {
              for (int h : heights) {
                YuvFrame frame;
                frame.init(fmt, w, h);
                frame.randomize(s);
                const PlaneView pv = frame.view();
                std::vector<float> r1(w), g1(w), b1(w), r2(w), g2(w), b2(w);
                for (int y = 0; y < h; ++y) {
                  yuvRowToRgb(pv, fmt, w, h, y, quant, co, r1.data(), g1.data(), b1.data());
                  yuvRowToRgbScalar(pv, fmt, w, h, y, quant, co, shiftX, shiftY, r2.data(),
                                    g2.data(), b2.data());
                  for (int x = 0; x < w; ++x) {
                    if (!sameBits(r1[x], r2[x]) || !sameBits(g1[x], g2[x]) ||
                        !sameBits(b1[x], b2[x])) {
                      fail("yuvRowToRgb mismatch bits=" + std::to_string(bits) +
                           " full=" + std::to_string(fullRange) + " matrix=" +
                           std::to_string(matrix) + " loc=" + std::to_string(loc) +
                           " transfer=" + std::to_string(transfer) + " w=" + std::to_string(w) +
                           " h=" + std::to_string(h) + " y=" + std::to_string(y) + " x=" +
                           std::to_string(x));
                      y = h;
                      break;
                    }
                  }
                }
              }
            }
          }
        }
      }
    }
  }
}

void compareFrames(const YuvFrame& a, const YuvFrame& b, const std::string& what) {
  if (a.y != b.y || a.u != b.u || a.v != b.v) {
    fail(what + ": plane buffers differ");
  }
}

void testUnpackRgba16fToYuv() {
  using namespace fg;
  const int widths[] = {1, 2, 7, 8, 9, 15, 16, 17, 31, 32, 33};
  const int heights[] = {1, 2, 3, 4, 5};
  const int transfers[] = {2, kTransferPQ, kTransferHLG};
  uint64_t s = 0x777788889999aaaaULL;
  for (int transfer : transfers) {
    const float* lut = halfFromLinearLut(transfer);
    for (int bits : {8, 10}) {
      for (bool fullRange : {false, true}) {
        for (int matrix : {1, 4, 9}) {
          ColorFormat fmt;
          fmt.space = ColorSpace::Yuv;
          fmt.bits = bits;
          fmt.subW = 2;
          fmt.subH = 2;
          fmt.fullRange = fullRange;
          fmt.matrix = matrix;
          fmt.transfer = transfer;
          for (int w : widths) {
            for (int h : heights) {
              const size_t pitch = size_t(w) * 8;  // RGBA16F: 8 bytes per pixel
              std::vector<uint8_t> raw(pitch * size_t(h));
              for (size_t i = 0; i < raw.size(); i += 2) {
                // Mix of [0,1] values and arbitrary half patterns (inf/NaN/subnormal included).
                uint16_t hv = 0;
                if ((nextU32(s) & 7u) != 0u) {
                  hv = uint16_t(nextU32(s) % 0x3c01u);  // 0..1
                } else {
                  hv = uint16_t(nextU32(s) & 0xffffu);
                }
                std::memcpy(&raw[i], &hv, 2);
              }
              YuvFrame a, b;
              a.init(fmt, w, h);
              b.init(fmt, w, h);
              const uint32_t chromaRows = uint32_t((h + 1) / 2);
              unpackRgba16fToYuvRows(a.sink(), fmt, w, h, raw.data(), pitch, lut, 0, chromaRows, true);
              unpackRgba16fToYuvRows(b.sink(), fmt, w, h, raw.data(), pitch, lut, 0, chromaRows, false);
              compareFrames(a, b, "unpackRgba16fToYuvRows transfer=" + std::to_string(transfer) +
                                       " bits=" + std::to_string(bits) + " full=" +
                                       std::to_string(fullRange) + " matrix=" +
                                       std::to_string(matrix) + " w=" + std::to_string(w) +
                                       " h=" + std::to_string(h));
            }
          }
        }
      }
    }
  }
  // Out-of-range chroma row range must stop at y0 >= height instead of underflowing.
  ColorFormat fmt;
  fmt.space = ColorSpace::Yuv;
  fmt.bits = 8;
  fmt.subW = 2;
  fmt.subH = 2;
  const int w = 9, h = 3;
  std::vector<uint8_t> raw(size_t(w) * 8 * h, 0);
  YuvFrame a, b;
  a.init(fmt, w, h);
  b.init(fmt, w, h);
  unpackRgba16fToYuvRows(a.sink(), fmt, w, h, raw.data(), size_t(w) * 8, nullptr, 0, 10, true);
  unpackRgba16fToYuvRows(b.sink(), fmt, w, h, raw.data(), size_t(w) * 8, nullptr, 0, 10, false);
  compareFrames(a, b, "unpackRgba16fToYuvRows out-of-range chroma rows");
}

float randColor(uint64_t& s) {
  const uint32_t t = nextU32(s) & 0x3ffu;
  if (t == 0) return std::numeric_limits<float>::quiet_NaN();
  if (t == 1) return std::numeric_limits<float>::infinity();
  if (t == 2) return -std::numeric_limits<float>::infinity();
  return randRange(s, -0.25f, 1.25f);
}

void testYuvRowWriter() {
  using namespace fg;
  const int widths[] = {8, 9, 15, 16, 17, 31, 32, 33};
  const int heights[] = {2, 3, 4, 5, 6};
  uint64_t s = 0x1122334455667788ULL;
  for (bool fullRange : {false, true}) {
    for (int matrix : {1, 4, 9}) {
      ColorFormat fmt;
      fmt.space = ColorSpace::Yuv;
      fmt.bits = 8;
      fmt.subW = 2;
      fmt.subH = 2;
      fmt.fullRange = fullRange;
      fmt.matrix = matrix;
      fmt.transfer = 2;
      for (int w : widths) {
        for (int h : heights) {
          std::vector<std::vector<float>> rr(h, std::vector<float>(w));
          std::vector<std::vector<float>> gg(h, std::vector<float>(w));
          std::vector<std::vector<float>> bb(h, std::vector<float>(w));
          for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
              rr[y][x] = randColor(s);
              gg[y][x] = randColor(s);
              bb[y][x] = randColor(s);
            }
          }
          YuvFrame a, b;
          a.init(fmt, w, h);
          b.init(fmt, w, h);
          YuvRowWriter wa, wb;
          wa.bind(a.sink(), fmt, w, h);
          wb.bind(b.sink(), fmt, w, h);
          for (int cy = 0; cy < wa.chromaRows(); ++cy) {
            const int y0 = cy * 2;
            const int rowCount = (y0 + 1 < h) ? 2 : 1;
            const float* rows[6] = {rr[y0].data(),  gg[y0].data(),  bb[y0].data(),
                                    rowCount == 2 ? rr[y0 + 1].data() : nullptr,
                                    rowCount == 2 ? gg[y0 + 1].data() : nullptr,
                                    rowCount == 2 ? bb[y0 + 1].data() : nullptr};
            wa.writeBlock(cy, rows, rowCount);
            wb.writeBlockScalar(cy, rows, rowCount);
          }
          compareFrames(a, b, "YuvRowWriter writeBlock full=" + std::to_string(fullRange) +
                                   " matrix=" + std::to_string(matrix) + " w=" +
                                   std::to_string(w) + " h=" + std::to_string(h));
        }
      }
    }
  }

  // Packed 8/10-bit input fast path vs unpack-to-float + writeBlockScalar.
  for (bool eightBit : {false, true}) {
    const unsigned mask = eightBit ? 255u : 1023u;
    const unsigned shift = eightBit ? 8u : 10u;
    const float inv = 1.0f / static_cast<float>(mask);
    for (bool fullRange : {false, true}) {
      for (int matrix : {1, 4, 9}) {
        ColorFormat fmt;
        fmt.space = ColorSpace::Yuv;
        fmt.bits = 8;
        fmt.subW = 2;
        fmt.subH = 2;
        fmt.fullRange = fullRange;
        fmt.matrix = matrix;
        fmt.transfer = 2;
        for (int w : widths) {
          for (int h : {2, 3, 4, 5, 6}) {
            std::vector<unsigned> row0(w), row1(w);
            for (int x = 0; x < w; ++x) {
              const unsigned r0 = nextU32(s) & mask;
              const unsigned g0 = nextU32(s) & mask;
              const unsigned b0 = nextU32(s) & mask;
              const unsigned r1 = nextU32(s) & mask;
              const unsigned g1 = nextU32(s) & mask;
              const unsigned b1 = nextU32(s) & mask;
              row0[x] = r0 | (g0 << shift) | (b0 << (2 * shift)) | (3u << 30);
              row1[x] = r1 | (g1 << shift) | (b1 << (2 * shift)) | (3u << 30);
            }
            std::vector<float> r0f(w), g0f(w), b0f(w), r1f(w), g1f(w), b1f(w);
            for (int x = 0; x < w; ++x) {
              r0f[x] = float(row0[x] & mask) * inv;
              g0f[x] = float((row0[x] >> shift) & mask) * inv;
              b0f[x] = float((row0[x] >> (2 * shift)) & mask) * inv;
              r1f[x] = float(row1[x] & mask) * inv;
              g1f[x] = float((row1[x] >> shift) & mask) * inv;
              b1f[x] = float((row1[x] >> (2 * shift)) & mask) * inv;
            }
            YuvFrame packed, ref, vec;
            packed.init(fmt, w, h);
            ref.init(fmt, w, h);
            vec.init(fmt, w, h);
            YuvRowWriter wp, wr, wv;
            wp.bind(packed.sink(), fmt, w, h);
            wr.bind(ref.sink(), fmt, w, h);
            wv.bind(vec.sink(), fmt, w, h);
            const float* rows[6] = {r0f.data(), g0f.data(), b0f.data(),
                                    r1f.data(), g1f.data(), b1f.data()};
            for (int cy = 0; cy < wp.chromaRows(); ++cy) {
              if (cy * 2 + 1 >= h) break;
              wp.writeBlock8Bit420PackedAvx2(cy, row0.data(), row1.data(), eightBit);
              wr.writeBlockScalar(cy, rows, 2);
              wv.writeBlock(cy, rows, 2);
            }
            compareFrames(packed, ref,
                          "packed writeBlock vs scalar eightBit=" + std::to_string(eightBit) +
                              " full=" + std::to_string(fullRange) + " matrix=" +
                              std::to_string(matrix) + " w=" + std::to_string(w) + " h=" +
                              std::to_string(h));
            compareFrames(packed, vec,
                          "packed writeBlock vs float writeBlock eightBit=" +
                              std::to_string(eightBit) + " full=" + std::to_string(fullRange) +
                              " matrix=" + std::to_string(matrix) + " w=" + std::to_string(w) +
                              " h=" + std::to_string(h));
          }
        }
      }
    }
  }
}

// ── row_pool.h: exception safety and reuse ──────────────────────────────────────────────────────
void testRowPool() {
  using vdlssg::parallelRows;
  bool called = false;
  parallelRows(0, [&](uint32_t, uint32_t) { called = true; });
  if (called) fail("RowPool height==0 must not call fn");

  // Single-thread small-height path still covers [0, height).
  {
    uint32_t total = 0;
    bool ok = true;
    parallelRows(3, [&](uint32_t b, uint32_t e) {
      if (b != 0 || e != 3) ok = false;
      total += e - b;
    });
    if (!ok || total != 3) fail("RowPool small-height band mismatch");
  }

  auto runCoverage = [&](uint32_t height, const char* tag) {
    std::vector<int> cover(height, 0);
    parallelRows(height, [&](uint32_t b, uint32_t e) {
      for (uint32_t i = b; i < e; ++i) ++cover[i];
    });
    for (uint32_t i = 0; i < height; ++i) {
      if (cover[i] != 1) {
        fail(std::string("RowPool coverage mismatch ") + tag + " row=" + std::to_string(i));
        break;
      }
    }
  };
  runCoverage(256, "first");

  // Caller's own first band throws: must propagate and leave the pool reusable.
  for (int iter = 0; iter < 20; ++iter) {
    bool threw = false;
    try {
      parallelRows(256, [&](uint32_t b, uint32_t) {
        if (b == 0) throw std::runtime_error("caller-band-boom");
        std::this_thread::sleep_for(std::chrono::microseconds(200));
      });
    } catch (const std::runtime_error& ex) {
      threw = std::string(ex.what()) == "caller-band-boom";
    }
    if (!threw) fail("RowPool caller-band exception not propagated iter=" + std::to_string(iter));
    runCoverage(256, "after-caller-throw");
  }

  // Worker band throws: make band 0 slow so workers claim band 1 and throw.
  for (int iter = 0; iter < 30; ++iter) {
    bool threw = false;
    try {
      parallelRows(4096, [&](uint32_t b, uint32_t) {
        if (b == 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        else if (b == 256) throw std::runtime_error("worker-band-boom");
      });
    } catch (const std::runtime_error& ex) {
      threw = std::string(ex.what()) == "worker-band-boom";
    }
    if (!threw) fail("RowPool worker exception not propagated iter=" + std::to_string(iter));
    runCoverage(512, "after-worker-throw");
  }
}

}  // namespace

int main() {
  testTransfer();
  std::printf("transfer: %d failures so far\n", g_failures);
  testHalfConversion();
  std::printf("half conversion: %d failures so far\n", g_failures);
  testPackRgba();
  std::printf("packRgba: %d failures so far\n", g_failures);
  testExpand8Row();
  std::printf("expand8Row: %d failures so far\n", g_failures);
  testYuvRowToRgb();
  std::printf("yuvRowToRgb: %d failures so far\n", g_failures);
  testUnpackRgba16fToYuv();
  std::printf("unpackRgba16fToYuv: %d failures so far\n", g_failures);
  testYuvRowWriter();
  std::printf("yuvRowWriter: %d failures so far\n", g_failures);
  testRowPool();
  std::printf("rowPool: %d failures so far\n", g_failures);
  if (g_failures == 0) std::printf("ALL OK\n");
  return g_failures == 0 ? 0 : 1;
}
