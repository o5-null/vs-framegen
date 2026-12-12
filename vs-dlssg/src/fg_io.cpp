// Shared pixel IO for the frame generation sessions. See fg_io.h for the contract and layout; the
// bodies are the same code ngx_session.cpp has been running (needed by ANR, which drives the same
// NGX feature surface through a different entry point).

#include "fg_io.h"

#include "yuv.h"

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
#include <emmintrin.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace vdlssg {

namespace {

// The back buffer the feature is created with. XeSS-FG checks this and refuses a float format
// (logged as xefg_feature_refused); 10 bits per channel keeps the float pipeline's precision far
// better than RGBA8 would.
DXGI_FORMAT colorFormatFor(fg::Engine engine) {
  return engine == fg::Engine::Xess ? DXGI_FORMAT_R10G10B10A2_UNORM
                                    : DXGI_FORMAT_R16G16B16A16_FLOAT;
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

// 4x4 row-major inverse by Gauss-Jordan elimination. Fails on a collapsed pivot instead of
// returning garbage, so a bad camera matrix can fall back to the identity.
bool invert4(const float in[16], float out[16]) {
  double a[4][8] = {};
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) a[r][c] = double(in[r * 4 + c]);
    a[r][4 + r] = 1.0;
  }
  for (int col = 0; col < 4; ++col) {
    int pivot = col;
    for (int r = col + 1; r < 4; ++r) {
      if (std::fabs(a[r][col]) > std::fabs(a[pivot][col])) pivot = r;
    }
    if (std::fabs(a[pivot][col]) < 1e-12) return false;
    if (pivot != col) {
      for (int c = 0; c < 8; ++c) std::swap(a[col][c], a[pivot][c]);
    }
    const double inv = 1.0 / a[col][col];
    for (int c = 0; c < 8; ++c) a[col][c] *= inv;
    for (int r = 0; r < 4; ++r) {
      if (r == col) continue;
      const double f = a[r][col];
      if (f == 0.0) continue;
      for (int c = 0; c < 8; ++c) a[r][c] -= f * a[col][c];
    }
  }
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) out[r * 4 + c] = float(a[r][4 + c]);
  }
  return true;
}

void mul4(const float a[16], const float b[16], float out[16]) {
  float t[16];
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) {
      double sum = 0.0;
      for (int k = 0; k < 4; ++k) sum += double(a[r * 4 + k]) * double(b[k * 4 + c]);
      t[r * 4 + c] = float(sum);
    }
  }
  std::memcpy(out, t, sizeof(t));
}

// Row-major, Direct3D convention (right-handed view space, depth mapped to [0,1]).
void perspectiveRH(float fovY, float aspect, float nearZ, float farZ, float out[16]) {
  std::memset(out, 0, 16 * sizeof(float));
  const float y = 1.0f / std::tan(fovY * 0.5f);
  const float x = y / aspect;
  out[0] = x;
  out[5] = y;
  out[10] = farZ / (nearZ - farZ);
  out[11] = -1.0f;
  out[14] = nearZ * farZ / (nearZ - farZ);
}

// Solves the 3x3 system m * x = b with Cramer's rule.
bool solve3(const double m[3][3], const double b[3], double out[3]) {
  const auto det3 = [](const double a[3][3]) {
    return a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) -
           a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
           a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
  };
  const double d = det3(m);
  if (std::fabs(d) < 1e-12) return false;
  for (int col = 0; col < 3; ++col) {
    double t[3][3];
    std::memcpy(t, m, sizeof(t));
    for (int r = 0; r < 3; ++r) t[r][col] = b[r];
    out[col] = det3(t) / d;
  }
  return true;
}

// Row-parallel helper for the float/half shuffling. One thread only sustains about 1 GB/s of this
// work, so the copies used to cost roughly twenty times what the DLSS-G evaluation costs (200 ms
// against 8 ms for a generated 2160p frame). Creating fifteen threads for every upload and every
// readback then added its own few milliseconds, which matters most on short 1080p frames, so the
// workers are started once and kept waiting for a band list.
class RowPool {
 public:
  static RowPool& get() {
    static RowPool pool;
    return pool;
  }

  template <typename Fn>
  void run(uint32_t height, Fn fn) {
    unsigned cores = std::thread::hardware_concurrency();
    if (cores == 0) cores = 4;
    const uint32_t threads = std::min<uint32_t>(cores, 16);
    const uint32_t band = (height + threads - 1) / threads;
    if (threads <= 1 || band < 16) {
      fn(0u, height);
      return;
    }
    // Only one job at a time. Without this a second run() overwrote fn_ while a worker was still
    // draining the previous job's bands, and that worker then called the previous job's captured
    // lambda -- whose stack frame had already returned (an access violation inside the caller).
    std::unique_lock<std::mutex> job(job_);
    const uint32_t bands = (height + band - 1) / band;
    {
      std::lock_guard<std::mutex> lk(m_);
      // The workers copy this std::function, but they only call it while the caller is still
      // inside run(): the caller waits for remaining_ == 0 before returning.
      fn_ = [&fn](uint32_t begin, uint32_t end) { fn(begin, end); };
      band_ = band;
      height_ = height;
      bands_ = bands;
      next_ = 0;
      remaining_ = bands;
      ++gen_;
    }
    cv_.notify_all();

    // The caller is one of the workers; leaving one core idle costs more than it saves here.
    for (;;) {
      uint32_t b = 0;
      {
        std::lock_guard<std::mutex> lk(m_);
        if (next_ >= bands_) break;
        b = next_++;
      }
      const uint32_t begin = b * band;
      // No std::min here: windows.h defines a min macro unless NOMINMAX is set.
      const uint32_t end = (begin + band < height) ? begin + band : height;
      fn(begin, end);
      std::lock_guard<std::mutex> lk(m_);
      if (--remaining_ == 0) done_.notify_all();
    }
    std::unique_lock<std::mutex> lk(m_);
    // Waited under m_: a band finishing on another thread decrements remaining_ and notifies with m_
    // held, so taking the lock before the predicate cannot miss that notification.
    done_.wait(lk, [&] { return remaining_ == 0; });
  }

 private:
  RowPool() {
    unsigned cores = std::thread::hardware_concurrency();
    if (cores == 0) cores = 4;
    // No std::min: windows.h defines a min macro that would eat the call.
    if (cores > 16u) cores = 16u;
    for (unsigned i = 1; i < cores; ++i) workers_.emplace_back([this] { worker(); });
  }

  ~RowPool() {
    {
      std::lock_guard<std::mutex> lk(m_);
      stop_ = true;
    }
    cv_.notify_all();
    for (auto& worker : workers_) worker.join();
  }

  void worker() {
    uint64_t seen = 0;
    for (;;) {
      uint32_t band = 0, bands = 0, height = 0;
      {
        std::unique_lock<std::mutex> lk(m_);
        cv_.wait(lk, [&] { return stop_ || gen_ != seen; });
        if (stop_) return;
        seen = gen_;
        band = band_;
        bands = bands_;
        height = height_;
      }
      for (;;) {
        uint32_t b = 0;
        {
          std::lock_guard<std::mutex> lk(m_);
          // A worker that missed the start of a newer job must not consume its bands with the
          // previous job's function.
          if (gen_ != seen || next_ >= bands) break;
          b = next_++;
        }
        const uint32_t begin = b * band;
        const uint32_t end = (begin + band < height) ? begin + band : height;
        fn_(begin, end);
        std::lock_guard<std::mutex> lk(m_);
        if (--remaining_ == 0) done_.notify_all();
      }
    }
  }

  std::vector<std::thread> workers_;
  // Held for the whole of run(), so two pictures are never laid out in parallel.
  std::mutex job_;
  std::mutex m_;
  std::condition_variable cv_;
  std::condition_variable done_;
  std::function<void(uint32_t, uint32_t)> fn_;
  uint32_t band_ = 0, height_ = 0, bands_ = 0, next_ = 0, remaining_ = 0;
  uint64_t gen_ = 0;
  bool stop_ = false;
};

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

// Planar float -> four RGBA half pixels (A = 1).
inline void packRgba4(const float* r, const float* g, const float* b, uint16_t* dst) {
  float t[16];
  for (int i = 0; i < 4; ++i) {
    t[i * 4 + 0] = r[i];
    t[i * 4 + 1] = g[i];
    t[i * 4 + 2] = b[i];
    t[i * 4 + 3] = 1.0f;
  }
#if defined(_M_AVX2) || defined(__AVX2__)
  const __m128i h0 = _mm256_cvtps_ph(_mm256_loadu_ps(t), _MM_FROUND_TO_NEAREST_INT);
  const __m128i h1 = _mm256_cvtps_ph(_mm256_loadu_ps(t + 8), _MM_FROUND_TO_NEAREST_INT);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), h0);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 8), h1);
#else
  for (int i = 0; i < 16; ++i) dst[i] = floatToHalfFast(t[i]);
#endif
}

// 8-bit packed values are stored at full 8-bit precision; the output frame may still be 10-bit or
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
// SSE2 can widen eight samples per step; the scalar tail handles the last <8 pixels.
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
  } else if (bits != 8) {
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

// Unpack one colour readback plane (RGBA16F or R10G10B10A2) into three float planes.
// Factored out of fgReadbackColor so the official multi-frame batch readback decodes with identical
// arithmetic: `raw` is the segment base and `pitch` its row pitch.
void unpackRgbReadback(const uint8_t* raw, size_t pitch, bool tenBit, uint32_t width,
                       uint32_t height, const fg::PlaneSink& out) {
  fgParallelRows(height, [&](uint32_t y0, uint32_t y1) {
    for (uint32_t y = y0; y < y1; ++y) {
      float* r = reinterpret_cast<float*>(out.data[0] + size_t(y) * out.stride[0]);
      float* g = reinterpret_cast<float*>(out.data[1] + size_t(y) * out.stride[1]);
      float* b = reinterpret_cast<float*>(out.data[2] + size_t(y) * out.stride[2]);
      if (tenBit) {
        const auto* src = reinterpret_cast<const uint32_t*>(raw + size_t(y) * pitch);
        for (uint32_t x = 0; x < width; ++x) {
          const uint32_t v = src[x];
          r[x] = from10(v);
          g[x] = from10(v >> 10);
          b[x] = from10(v >> 20);
        }
        continue;
      }
      const auto* src = reinterpret_cast<const uint16_t*>(raw + size_t(y) * pitch);
      uint32_t x = 0;
      for (; x + 4 <= width; x += 4) unpackRgba4(src + size_t(x) * 4, r + x, g + x, b + x);
      for (; x < width; ++x) {
        r[x] = halfToFloatFast(src[size_t(x) * 4 + 0]);
        g[x] = halfToFloatFast(src[size_t(x) * 4 + 1]);
        b[x] = halfToFloatFast(src[size_t(x) * 4 + 2]);
      }
    }
  });
}

}  // namespace

DXGI_FORMAT fgColorFormatFor(fg::Engine engine) { return colorFormatFor(engine); }

void fgParallelRowsImpl(uint32_t height, const std::function<void(uint32_t, uint32_t)>& fn) {
  RowPool::get().run(height, fn);
}

bool fgUploadColor(Gpu& gpu, const fg::PlaneView& frame, uint32_t width, uint32_t height,
                   const fg::ColorFormat& format, std::string& error) {
  uint8_t* base = gpu.mapColor(error);
  if (!base) return false;
  const size_t pitch = size_t(gpu.colorRowPitch());
  const bool tenBit = gpu.colorFormat() == DXGI_FORMAT_R10G10B10A2_UNORM;
  const bool yuv = format.isYuv();
  const YuvQuant quant = yuvQuant(format.bits, format.fullRange);
  const YuvCoefficients co = yuvCoefficients(format.matrix);
  fgParallelRows(height, [&](uint32_t y0, uint32_t y1) {
    // A YUV source is converted a row at a time into these, so the packing loop below reads the
    // same layout either way.
    std::vector<float> rgb(yuv ? size_t(width) * 3 : 0);
    float* rowR = yuv ? rgb.data() : nullptr;
    float* rowG = yuv ? rgb.data() + width : nullptr;
    float* rowB = yuv ? rgb.data() + size_t(width) * 2 : nullptr;
    for (uint32_t y = y0; y < y1; ++y) {
      const float* r;
      const float* g;
      const float* b;
      if (yuv) {
        yuvRowToRgb(frame, format, int(width), int(height), int(y), quant, co, rowR, rowG, rowB);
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
        for (uint32_t x = 0; x < width; ++x) dst[x] = packRgb10(r[x], g[x], b[x]);
        continue;
      }
      auto* dst = reinterpret_cast<uint16_t*>(base + size_t(y) * pitch);
      uint32_t x = 0;
      for (; x + 4 <= width; x += 4) packRgba4(r + x, g + x, b + x, dst + size_t(x) * 4);
      for (; x < width; ++x) {
        dst[size_t(x) * 4 + 0] = floatToHalfFast(r[x]);
        dst[size_t(x) * 4 + 1] = floatToHalfFast(g[x]);
        dst[size_t(x) * 4 + 2] = floatToHalfFast(b[x]);
        dst[size_t(x) * 4 + 3] = 0x3c00u;  // half(1.0)
      }
    }
  });
  gpu.unmapColor();
  return true;
}

bool fgReadbackColor(Gpu& gpu, const fg::PlaneSink& out, uint32_t width, uint32_t height,
                     const fg::ColorFormat& format, std::string& error) {
  // DLSS-G only: the engine's RGBA16F or RGB10 HDR buffer was already converted to packed planar
  // 4:2:0 on the GPU, so the PCIe transfer is 3.1 MB (8-bit) or 6.2 MB (10-bit) instead of 16.6 MB.
  // The host only unpacks the words and, when the output is wider than the packed depth, expands
  // the samples; RGB10 HDR samples are already PQ/HLG code, so no curve is applied here.
  if (gpu.yuv420Enabled() && format.isYuv()) {
    const uint8_t* packed = gpu.mapYuvReadback(error);
    if (!packed) return false;
    const auto* ysrc = reinterpret_cast<const uint32_t*>(packed);
    const uint32_t chromaWidth = width / 2;
    const uint32_t chromaHeight = height / 2;
    const int bytes = format.bytesPerSample();
    const int outBits = format.bits;

    if (gpu.yuvBits() == 8) {
      // Four luma samples per uint, and two chroma pairs (U0|V0<<8|U1<<16|V1<<24) per uint.
      const uint32_t yWords = width / 4;
      const auto* uvs = ysrc + size_t(width) * height / 4;
      if (bytes == 1) {
        for (uint32_t y = 0; y < height; ++y) {
          std::memcpy(out.data[0] + size_t(y) * out.stride[0], ysrc + size_t(y) * yWords, width);
        }
      } else {
        for (uint32_t y = 0; y < height; ++y) {
          auto* row = reinterpret_cast<uint16_t*>(out.data[0] + size_t(y) * out.stride[0]);
          expand8RowTo16(reinterpret_cast<const uint8_t*>(ysrc + size_t(y) * yWords), row,
                         width, outBits);
        }
      }
      // A 256-entry table keeps the chroma deinterleave cheap when the output is wider than 8 bit.
      uint16_t lut8[256];
      if (bytes != 1) {
        for (int i = 0; i < 256; ++i) lut8[i] = expand8To(uint32_t(i), outBits);
      }
      const uint32_t uvWords = chromaWidth / 2;
      for (uint32_t cy = 0; cy < chromaHeight; ++cy) {
        uint8_t* uRow = out.data[1] + size_t(cy) * out.stride[1];
        uint8_t* vRow = out.data[2] + size_t(cy) * out.stride[2];
        const uint32_t* src = uvs + size_t(cy) * uvWords;
        for (uint32_t cx = 0; cx < uvWords; ++cx) {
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
    } else {
      // 10-bit: one luma sample per 16-bit lane, one chroma sample per uint (U low, V high).
      const auto* uvs = ysrc + size_t(width) * height / 2;
      if (bytes == 2 && outBits == 10) {
        for (uint32_t y = 0; y < height; ++y) {
          std::memcpy(out.data[0] + size_t(y) * out.stride[0], ysrc + size_t(y) * (width / 2),
                      size_t(width) * 2);
        }
      } else {
        for (uint32_t y = 0; y < height; ++y) {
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
      }
      for (uint32_t cy = 0; cy < chromaHeight; ++cy) {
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
    }
    gpu.unmapYuvReadback();
    return true;
  }

  const uint8_t* raw = gpu.mapReadback(error);
  if (!raw) return false;
  const size_t pitch = size_t(gpu.colorRowPitch());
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
    fgParallelRows(height, [&](uint32_t y0, uint32_t y1) {
      for (uint32_t y = y0; y < y1; ++y) {
        unpackRow(int(y), reinterpret_cast<float*>(out.data[0] + y * out.stride[0]),
                  reinterpret_cast<float*>(out.data[1] + y * out.stride[1]),
                  reinterpret_cast<float*>(out.data[2] + y * out.stride[2]));
      }
    });
    gpu.unmapReadback();
    return true;
  }

  // XeSS writes packed 10-bit colour, where the fused half path below does not apply. Keep the
  // row-buffer writer for that (rare) case; DLSS-G always lands in RGBA16F.
  if (tenBit) {
    YuvRowWriter writer;
    writer.bind(out, format, int(width), int(height));
    const int subH = format.subH;
    fgParallelRows(uint32_t(writer.chromaRows()), [&](uint32_t c0, uint32_t c1) {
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
    gpu.unmapReadback();
    return true;
  }

  // Fused half -> YUV. The old path unpacked each band into float RGB and then walked it again to
  // write luma and chroma; here both come out of the same half load, two pixels per vector
  // conversion. Chroma stays a box average of the subW x subH block, matching YuvRowWriter.
  const YuvQuant quant = yuvQuant(format.bits, format.fullRange);
  const YuvCoefficients co = yuvCoefficients(format.matrix);
  const int subW = format.subW, subH = format.subH;
  const int chromaWidth = (width + subW - 1) / subW;
  const int chromaHeight = (height + subH - 1) / subH;
  const int bytes = format.bytesPerSample();
  fgParallelRows(uint32_t(chromaHeight), [&](uint32_t c0, uint32_t c1) {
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
              const float r = p[i * 4 + 0], g = p[i * 4 + 1], b = p[i * 4 + 2];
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
              const float r = halfToFloatFast(s[0]);
              const float g = halfToFloatFast(s[1]);
              const float b = halfToFloatFast(s[2]);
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
  gpu.unmapReadback();
  return true;
}

bool fgReadbackColorSlot(Gpu& gpu, uint32_t slot, const fg::PlaneSink& out, uint32_t width,
                         uint32_t height, std::string& error) {
  // RGB only: the batch path is used by the geometry/quality tests, whose sinks are planar RGBS.
  const uint8_t* base = gpu.mapMultiReadback(error);
  if (!base) return false;
  const uint8_t* raw = base + size_t(slot) * gpu.multiReadbackStride();
  const bool tenBit = gpu.colorFormat() == DXGI_FORMAT_R10G10B10A2_UNORM;
  unpackRgbReadback(raw, size_t(gpu.colorRowPitch()), tenBit, width, height, out);
  gpu.unmapMultiReadback();
  return true;
}

void fgReadbackColorFromRaw(const uint8_t* raw, size_t pitch, bool tenBit, uint32_t width,
                            uint32_t height, const fg::PlaneSink& out) {
  unpackRgbReadback(raw, pitch, tenBit, width, height, out);
}

// Motion field handed to the runtime: R16G16_FLOAT per texel, in frame pixel units, pointing from
// this frame back to the previous one. ANR keeps MvecScale at (1,1) and normalises inside the
// provider (see fgBuildEvalOptions), unlike DLSS-G's 1/w,1/h. The texture covers
// gpu.motionWidth() x gpu.motionHeight(), which equals the frame size for a per-pixel field and
// half of it for a per-2x2-block field.
bool fgUploadMotion(Gpu& gpu, const fg::PlaneView& mv, std::string& error) {
  uint8_t* base = gpu.mapMotion(error);
  if (!base) return false;
  const size_t pitch = size_t(gpu.motionRowPitch());
  const uint32_t width = gpu.motionWidth();
  fgParallelRows(gpu.motionHeight(), [&](uint32_t y0, uint32_t y1) {
    for (uint32_t y = y0; y < y1; ++y) {
      auto* dst = reinterpret_cast<uint16_t*>(base + size_t(y) * pitch);
      const float* u = reinterpret_cast<const float*>(mv.data[0] + y * mv.stride[0]);
      const float* v = reinterpret_cast<const float*>(mv.data[1] + y * mv.stride[1]);
      for (uint32_t x = 0; x < width; ++x) {
        dst[size_t(x) * 2 + 0] = floatToHalfFast(u[x]);
        dst[size_t(x) * 2 + 1] = floatToHalfFast(v[x]);
      }
    }
  });
  gpu.unmapMotion();
  return true;
}

// Depth is a constant 0.5 and motion is all zeros, filled once (the copy to the texture re-runs
// every pass). Both textures are mandatory: the runtime rejects a null pointer for either one
// with 0xbad0000a ("required input 'depth_curr' / 'mvec_curr2prev' missing or nullptr"). Only the
// contents are free to be constant - a 0.05 / 0.5 / 0.95 depth sweep and LCG noise all render
// bit-identical output, because video has no engine-provided MV for depth to disambiguate.
// A caller-supplied motion clip overwrites the motion half of this through fgUploadMotion.
bool fgZeroMotion(Gpu& gpu, std::string& error) {
  uint8_t* base = gpu.mapMotion(error);
  if (!base) return false;
  // memset instead of a zero PlaneView: the upload buffer is the only thing the pass copies from, so
  // there is no need to build a full-size float plane just to zero it.
  std::memset(base, 0, size_t(gpu.motionRowPitch()) * gpu.motionHeight());
  gpu.unmapMotion();
  return true;
}

bool fgFillConstantInputs(Gpu& gpu, uint32_t width, uint32_t height, std::string& error) {
  uint8_t* depth = gpu.mapDepth(error);
  if (!depth) return false;
  for (uint32_t y = 0; y < height; ++y) {
    auto* row = reinterpret_cast<uint32_t*>(depth + size_t(y) * gpu.depthRowPitch());
    for (uint32_t x = 0; x < width; ++x) row[x] = 0x3f000000u;  // 0.5f
  }
  gpu.unmapDepth();

  uint8_t* motion = gpu.mapMotion(error);
  if (!motion) return false;
  // No motion clip at the shared-texture boundary yet: use the documented zero field.  It is not
  // a constant pan; DLSS-G treats it as "no engine-provided MV" and its fusion barely changes.
  // Real vectors must be uploaded here once the caller can supply them.
  for (uint32_t y = 0; y < gpu.motionHeight(); ++y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(motion + size_t(y) * gpu.motionRowPitch());
    for (uint32_t x = 0; x < gpu.motionWidth(); ++x) {
      row[2 * x + 0] = 0;
      row[2 * x + 1] = 0;
    }
  }
  gpu.unmapMotion();
  return true;
}

// Fits p_prev = A * p_cur (affine, in pixels) from one frame's motion field: the field already
// describes exactly that displacement. A single global fit keeps camera rotation/zoom and discards
// most object motion, so the solution is refined once on the samples that agree with it.
// out = {a0, a1, a2, b0, b1, b2}, identity = all zeros.
bool fgFitGlobalAffine(const fg::PlaneView& mv, uint32_t width, uint32_t height, float out[6]) {
  if (!mv.data[0] || !mv.data[1] || width == 0 || height == 0) return false;
  const float* pu = reinterpret_cast<const float*>(mv.data[0]);
  const float* pv = reinterpret_cast<const float*>(mv.data[1]);
  const std::ptrdiff_t su = mv.stride[0] / std::ptrdiff_t(sizeof(float));
  const std::ptrdiff_t sv = mv.stride[1] / std::ptrdiff_t(sizeof(float));
  constexpr uint32_t kStep = 16;

  // Coordinates are centred on the sample mean so the normal equations stay well conditioned.
  double mx = 0.0, my = 0.0, mtx = 0.0, mty = 0.0;
  long long count = 0;
  for (uint32_t y = 0; y < height; y += kStep) {
    for (uint32_t x = 0; x < width; x += kStep) {
      const double u = double(pu[std::ptrdiff_t(y) * su + x]);
      const double v = double(pv[std::ptrdiff_t(y) * sv + x]);
      if (!std::isfinite(u) || !std::isfinite(v)) continue;
      if (std::fabs(u) > 1000.0 || std::fabs(v) > 1000.0) continue;
      mx += double(x);
      my += double(y);
      mtx += double(x) + u;
      mty += double(y) + v;
      ++count;
    }
  }
  if (count < 64) return false;
  mx /= double(count);
  my /= double(count);
  mtx /= double(count);
  mty /= double(count);

  double sol[6] = {0, 0, 0, 0, 0, 0};
  for (int pass = 0; pass < 2; ++pass) {
    double nn[3][3] = {};
    double bx[3] = {}, by[3] = {};
    int kept = 0;
    for (uint32_t y = 0; y < height; y += kStep) {
      for (uint32_t x = 0; x < width; x += kStep) {
        const double u = double(pu[std::ptrdiff_t(y) * su + x]);
        const double v = double(pv[std::ptrdiff_t(y) * sv + x]);
        if (!std::isfinite(u) || !std::isfinite(v)) continue;
        if (std::fabs(u) > 1000.0 || std::fabs(v) > 1000.0) continue;
        const double px = double(x) - mx;
        const double py = double(y) - my;
        const double tx = double(x) + u - mtx;
        const double ty = double(y) + v - mty;
        if (pass > 0) {
          // Second pass: drop samples the first solution does not explain (object motion).
          const double ex = sol[1] * px + sol[2] * py + sol[0];
          const double ey = sol[4] * px + sol[5] * py + sol[3];
          if (std::hypot(tx - ex, ty - ey) > 3.0) continue;
        }
        const double r[3] = {1.0, px, py};
        for (int i = 0; i < 3; ++i) {
          for (int j = 0; j < 3; ++j) nn[i][j] += r[i] * r[j];
          bx[i] += r[i] * tx;
          by[i] += r[i] * ty;
        }
        ++kept;
      }
    }
    if (kept < 64) return false;
    double sx[3], sy[3];
    if (!solve3(nn, bx, sx) || !solve3(nn, by, sy)) return false;
    sol[0] = sx[0];
    sol[1] = sx[1];
    sol[2] = sx[2];
    sol[3] = sy[0];
    sol[4] = sy[1];
    sol[5] = sy[2];
  }

  // Undo the centring: shift back into pixel space.
  out[0] = float(sol[0] + mtx - sol[1] * mx - sol[2] * my);
  out[1] = float(sol[1]);
  out[2] = float(sol[2]);
  out[3] = float(sol[3] + mty - sol[4] * mx - sol[5] * my);
  out[4] = float(sol[4]);
  out[5] = float(sol[5]);
  return true;
}

// Per-pass evaluation state, identical to the spike recipe.
void fgBuildEvalOptions(NVSDK_NGX_DLSSG_Opt_Eval_Params& o, uint32_t width, uint32_t height,
                        bool reset, int camera, const float affine[6]) {
  for (int i = 0; i < 4; ++i) {
    o.cameraViewToClip[i][i] = 1.0f;
    o.clipToCameraView[i][i] = 1.0f;
    o.clipToLensClip[i][i] = 1.0f;
    o.clipToPrevClip[i][i] = 1.0f;
    o.prevClipToClip[i][i] = 1.0f;
  }
  // ANR consumes pixel-unit motion and normalises it inside the provider, so its MvecScale must
  // stay at (1,1). Scaling by 1/w,1/h here (the DLSS-G convention kept in ngx_session.cpp) shrinks
  // every vector a second time and leaves the pack with almost no motion to work from.
  o.mvecScale[0] = 1.0f;
  o.mvecScale[1] = 1.0f;
  o.cameraUp[1] = 1.0f;
  o.cameraRight[0] = 1.0f;
  o.cameraFwd[2] = 1.0f;
  o.cameraNear = 0.1f;
  o.cameraFar = 100.0f;
  o.cameraFOV = 1.04719755f;
  o.cameraAspectRatio = float(width) / float(height);
  o.cameraMotionIncluded = true;
  o.orthoProjection = true;
  o.depthInverted = false;
  o.motionVectorsInvalidValue = 65504.0f;
  o.mvecsSubrectSize = {width, height};
  o.depthSubrectSize = {width, height};
  o.hudLessSubrectSize = {width, height};
  o.backbufferSubrectSize = {width, height};
  o.outputInterpSubrectSize = {width, height};

  // Camera modes. The default (0) is what a caller with no camera to describe does: identity
  // matrices and an orthographic flag, which makes the runtime ignore near/far separation. Modes
  // 1-3 hand it a real perspective camera so the depth path has something to work with, and 2-3
  // also say how the camera itself moved between the two frames.
  constexpr float kFovY = 1.04719755f;  // same as cameraFOV above (60 degrees)
  if (camera >= 1) {
    float p[16];
    float pinv[16];
    perspectiveRH(kFovY, float(width) / float(height), o.cameraNear, o.cameraFar, p);
    if (invert4(p, pinv)) {
      for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
          o.cameraViewToClip[r][c] = p[r * 4 + c];
          o.clipToCameraView[r][c] = pinv[r * 4 + c];
        }
      }
      o.orthoProjection = false;
    }
  }
  if (camera >= 2) {
    // Pixel -> clip (row-vector convention): x = 2px/w - 1, y = 1 - 2py/h.
    const float s[16] = {2.0f / float(width), 0.0f, -1.0f, 0.0f,
                         0.0f, -2.0f / float(height), 1.0f, 0.0f,
                         0.0f, 0.0f, 1.0f, 0.0f,
                         0.0f, 0.0f, 0.0f, 1.0f};
    float sinv[16];
    // The affine maps the current frame's pixels onto the previous frame's pixels.
    const float a4[16] = {affine[1], affine[4], 0.0f, 0.0f,
                          affine[2], affine[5], 0.0f, 0.0f,
                          0.0f, 0.0f, 1.0f, 0.0f,
                          affine[0], affine[3], 0.0f, 1.0f};
    float tmp[16];
    float m[16];
    mul4(a4, s, tmp);
    if (invert4(s, sinv)) {
      mul4(sinv, tmp, m);
      float minv[16];
      for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) o.clipToPrevClip[r][c] = m[r * 4 + c];
      }
      if (invert4(m, minv)) {
        for (int r = 0; r < 4; ++r) {
          for (int c = 0; c < 4; ++c) o.prevClipToClip[r][c] = minv[r * 4 + c];
        }
      }
    }
    if (camera >= 3) o.cameraMotionIncluded = false;
  }
  o.reset = reset;
}

}  // namespace vdlssg
