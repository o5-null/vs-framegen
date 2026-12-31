// lsfg_session.cpp - LSFG 3.1 session behind the shared frame-generation core.
//
// The official lsfg-vk.dll is loaded only as a data source: its RT_RCDATA section carries the
// LSFG 3.1 SPIR-V shaders. Everything else (device, descriptors, passes) lives in
// lsfg_vk.cpp / lsfg_pipeline.cpp, so the plugin links the Vulkan loader and nothing else.

#include "engines/lsfg/lsfg_session.h"

#include "common/cpu_schedule.h"
#include "common/fg_log.h"
#include "engines/lsfg/lsfg4_pipeline.h"
#include "engines/lsfg/lsfg4_shaders.h"
#include "engines/lsfg/lsfg4_vk_pipeline.h"
#include "engines/lsfg/lsfg4_vk_shaders.h"
#include "engines/lsfg/lsfg_pipeline.h"
#include "engines/lsfg/lsfg_vk.h"
#include "common/row_pack.h"
#include "common/row_pool.h"
#include "common/yuv.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace lsfg {

namespace gpu {
// lsfg_gpu.cpp: releases the session-owned CUDA import (see BufferImport in lsfg_gpu_stage.h).
void destroyBufferImport(BufferImport* import);
}  // namespace gpu

namespace {

double nowMs() {
  using clock = std::chrono::steady_clock;
  return std::chrono::duration<double, std::milli>(clock::now().time_since_epoch()).count();
}

std::string wideToUtf8(const std::wstring& wide) {
  if (wide.empty()) return std::string();
  const int need =
      WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), int(wide.size()), nullptr, 0, nullptr, nullptr);
  if (need <= 0) return std::string();
  std::string text(size_t(need), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), int(wide.size()), &text[0], need, nullptr, nullptr);
  return text;
}

bool fileExists(const std::wstring& path) {
  return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::wstring wideFromEnv(const char* name) {
  const char* v = std::getenv(name);
  if (!v || !*v) return std::wstring();
  const int need = MultiByteToWideChar(CP_UTF8, 0, v, -1, nullptr, 0);
  if (need <= 0) return std::wstring();
  std::wstring wide(size_t(need), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, v, -1, &wide[0], need);
  while (!wide.empty() && wide.back() == L'\0') wide.pop_back();
  return wide;
}

uint32_t envU32(const char* name, uint32_t fallback) {
  const char* v = std::getenv(name);
  if (!v || !*v) return fallback;
  char* end = nullptr;
  const unsigned long n = std::strtoul(v, &end, 10);
  if (end == v) return fallback;
  return uint32_t(n);
}

float envFloat(const char* name, float fallback) {
  const char* v = std::getenv(name);
  if (!v || !*v) return fallback;
  char* end = nullptr;
  const float f = std::strtof(v, &end);
  if (end == v || !(f > 0.0f)) return fallback;
  return f;
}

int envInt(const char* name, int fallback) {
  const char* v = std::getenv(name);
  if (!v || !*v) return fallback;
  char* end = nullptr;
  const long n = std::strtol(v, &end, 10);
  if (end == v) return fallback;
  return int(n);
}

std::string lowerText(const char* text) {
  std::string out(text ? text : "");
  for (char& c : out) c = char(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

int parseColorSpace(const std::string& text) {
  if (text == "srgb") return 0;
  if (text == "hdr10") return 1;
  if (text == "scrgb") return 2;
  if (text == "dcip3") return 3;
  return -1;
}

int parseTransferFunction(const std::string& text) {
  if (text == "srgb") return 0;
  if (text == "linear") return 1;
  if (text == "pq") return 2;
  if (text == "hlg") return 3;
  if (text == "scrgbnl") return 4;
  if (text == "dcip3") return 5;
  return -1;
}

std::wstring dirName(const std::wstring& path) {
  const size_t pos = path.find_last_of(L"\\/");
  if (pos == std::wstring::npos) return std::wstring();
  return path.substr(0, pos);
}

// Directory holding this plugin DLL (vlsfg.dll); used to find libvkd3d-shader-1.dll beside it.
std::wstring moduleDir() {
  HMODULE mod = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(&moduleDir), &mod))
    return std::wstring();
  wchar_t buf[MAX_PATH] = {};
  const DWORD n = GetModuleFileNameW(mod, buf, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return std::wstring();
  return dirName(std::wstring(buf, n));
}

// Everything the pipeline variant depends on, resolved from the script's lsfg_* parameters (explicit
// wins), then the VFG_LSFG_* environment fallbacks, then the lsfg-vk defaults: quality shaders,
// fp32, flow 1.0, sRGB/sRGB, <proxyDir>\lsfg-vk.dll. For lsfg_model=4.0 the shader source is
// Lossless.dll (default: next to lsfg-vk.dll), translated through libvkd3d-shader-1.dll only when
// the persistent SPIR-V cache under cacheRoot has no entry for that Lossless.dll yet.
struct ResolvedOptions {
  uint32_t model = 0;  // 0 = LSFG 3.1 (lsfg-vk.dll), 1 = LSFG 4.0 (Lossless.dll + vkd3d)
  std::wstring dllPath;
  std::wstring losslessPath;
  std::wstring vkd3dPath;
  std::wstring cacheRoot;
  Options pipe;
  std::string cropText;  // raw lsfg_crop / VFG_LSFG_CROP text, parsed and validated in Impl::init
  std::string key;
};

ResolvedOptions resolveOptions(const fg::Config& config) {
  ResolvedOptions r;
  r.dllPath = config.lsfgDllGiven ? config.lsfgDll : wideFromEnv("VFG_LSFG_DLL");
  if (r.dllPath.empty()) r.dllPath = config.proxyDir + L"\\lsfg-vk.dll";
  if (config.lsfgModelGiven) {
    r.model = config.lsfgModel;
  } else {
    const std::string envModel = lowerText(std::getenv("VFG_LSFG_MODEL"));
    r.model = (envModel == "4" || envModel == "4.0" || envModel == "40") ? 1u : 0u;
  }
  r.losslessPath =
      config.lsfgLosslessDllGiven ? config.lsfgLosslessDll : wideFromEnv("VFG_LSFG_LOSSLESS_DLL");
  if (r.losslessPath.empty()) {
    const std::wstring dir = dirName(r.dllPath);
    r.losslessPath = dir.empty() ? L"Lossless.dll" : dir + L"\\Lossless.dll";
  }
  r.vkd3dPath = config.lsfgVkd3dGiven ? config.lsfgVkd3d : wideFromEnv("VFG_LSFG_VKD3D");
  if (r.vkd3dPath.empty()) {
    // Search order on a cache miss: proxy_dir (Lossless folder), then the plugin directory.
    const std::wstring besideProxy = config.proxyDir + L"\\libvkd3d-shader-1.dll";
    const std::wstring besidePlugin = moduleDir() + L"\\libvkd3d-shader-1.dll";
    r.vkd3dPath = fileExists(besideProxy) ? besideProxy : besidePlugin;
  }
  r.cacheRoot = config.lsfgCacheDirGiven ? config.lsfgCacheDir : wideFromEnv("VFG_LSFG_CACHE_DIR");
  if (r.cacheRoot.empty()) r.cacheRoot = defaultLsfg4CacheRoot();
  r.pipe.exportBuffers = config.vsVulkan;
  const float flow = config.lsfgFlowGiven ? config.lsfgFlow : envFloat("VFG_LSFG_FLOW", 1.0f);
  // lsfg-vk validates flow_scale into 0.25..1.0; the script parameter is range-checked already,
  // environment values are clamped the same way here.
  r.pipe.flow = std::min(1.0f, std::max(0.25f, flow));
  r.pipe.performance = config.lsfgPerfGiven ? config.lsfgPerf : envInt("VFG_LSFG_PERF", 0) != 0;
  r.pipe.halfPrecision = config.lsfgFp16Given ? config.lsfgFp16 : envInt("VFG_LSFG_FP16", 0) != 0;
  if (config.lsfgColorSpaceGiven) {
    r.pipe.colorSpace = config.lsfgColorSpace;
  } else {
    const int cs = parseColorSpace(lowerText(std::getenv("VFG_LSFG_COLOR_SPACE")));
    r.pipe.colorSpace = uint32_t(cs >= 0 ? cs : 0);
  }
  if (config.lsfgTransferGiven) {
    r.pipe.transferFunction = config.lsfgTransfer;
  } else {
    const int tf = parseTransferFunction(lowerText(std::getenv("VFG_LSFG_TRANSFER")));
    r.pipe.transferFunction = uint32_t(tf >= 0 ? tf : 0);
  }
  // Black bars (lsfg_crop): explicit parameter wins, then VFG_LSFG_CROP, then none.
  if (config.lsfgCropGiven) {
    r.cropText = config.lsfgCrop;
  } else if (const char* envCrop = std::getenv("VFG_LSFG_CROP")) {
    r.cropText = envCrop;
  }
  // Build the option fingerprint as a std::string so a long install path can never truncate the
  // trailing option fields into a colliding cache key (the old fixed 512-byte buffer did).
  char flowBuf[32];
  _snprintf_s(flowBuf, sizeof(flowBuf), _TRUNCATE, "%.4f", r.pipe.flow);
  r.key = "model=" + std::to_string(r.model) + "|" + wideToUtf8(r.dllPath) + "|" +
          wideToUtf8(r.losslessPath) + "|" + wideToUtf8(r.vkd3dPath) + "|" +
          wideToUtf8(r.cacheRoot) + "|flow=" + flowBuf +
          ";perf=" + std::to_string(int(r.pipe.performance)) +
          ";fp16=" + std::to_string(int(r.pipe.halfPrecision)) +
          ";cs=" + std::to_string(r.pipe.colorSpace) +
          ";tf=" + std::to_string(r.pipe.transferFunction) +
          ";gpu=" + std::to_string(int(config.vsVulkan)) + ";crop=" + r.cropText + ";";
  return r;
}

// What a filter must agree on to share the running session (besides the frame size): the adapter
// choice, or in GPU-resident mode the Vulkan device UUID of the core.
std::string adapterKeyOf(const fg::Config& config) {
  if (config.vsVulkan) {
    char hex[40];
    _snprintf_s(hex, sizeof(hex), _TRUNCATE,
                "vs:%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x",
                config.vsVulkanUuid[0], config.vsVulkanUuid[1], config.vsVulkanUuid[2],
                config.vsVulkanUuid[3], config.vsVulkanUuid[4], config.vsVulkanUuid[5],
                config.vsVulkanUuid[6], config.vsVulkanUuid[7], config.vsVulkanUuid[8],
                config.vsVulkanUuid[9], config.vsVulkanUuid[10], config.vsVulkanUuid[11],
                config.vsVulkanUuid[12], config.vsVulkanUuid[13], config.vsVulkanUuid[14],
                config.vsVulkanUuid[15]);
    return hex;
  }
  return config.adapterAuto ? "auto" : "#" + std::to_string(config.adapterIndex + 1);
}

// One source frame (RGBS float planes or planar YUV) into RGBA8, alpha opaque. Same packing as the
// FlyHigh session: HDR transfers are not decoded here, code values go to the 8-bit engine directly.
// Rows are independent, so the shared row pool splits the frame into bands: packing is memory bound
// (YUV -> float RGB -> RGBA8) and was the largest host-side cost of the CPU path at 1080p/4K.
void packFrame(const fg::PlaneView& src, const fg::ColorFormat& format, uint32_t w, uint32_t h,
               uint8_t* dst) {
  const size_t rowBytes = size_t(w) * 4;
  if (!format.isYuv()) {
    vdlssg::parallelRows(h, [&](uint32_t y0, uint32_t y1) {
      for (uint32_t y = y0; y < y1; y++) {
        const float* r = reinterpret_cast<const float*>(src.data[0] + ptrdiff_t(y) * src.stride[0]);
        const float* g = reinterpret_cast<const float*>(src.data[1] + ptrdiff_t(y) * src.stride[1]);
        const float* b = reinterpret_cast<const float*>(src.data[2] + ptrdiff_t(y) * src.stride[2]);
        fg::packRow(r, g, b, reinterpret_cast<unsigned*>(dst + size_t(y) * rowBytes), w, true);
      }
    });
    return;
  }
  fg::ColorFormat plain = format;
  plain.transfer = 2;
  const fg::YuvQuant quant = fg::yuvQuant(plain.bits, plain.fullRange);
  const fg::YuvCoefficients co = fg::yuvCoefficients(plain.matrix);
  vdlssg::parallelRows(h, [&](uint32_t y0, uint32_t y1) {
    // Per-band scratch: each worker band converts one row at a time through float RGB.
    std::vector<float> r(w), g(w), b(w);
    for (uint32_t y = y0; y < y1; y++) {
      fg::yuvRowToRgb(src, plain, int(w), int(h), int(y), quant, co, r.data(), g.data(), b.data());
      fg::packRow(r.data(), g.data(), b.data(), reinterpret_cast<unsigned*>(dst + size_t(y) * rowBytes),
                  w, true);
    }
  });
}

// One RGBA8 frame from the engine into the caller's planes (float RGBS, or planar YUV through the
// shared YUV row writer; chroma is averaged over each subW x subH block as in the other engines).
void unpackFrame(const uint8_t* src, const fg::ColorFormat& format, uint32_t w, uint32_t h,
                 const fg::PlaneSink& out) {
  const size_t rowBytes = size_t(w) * 4;
  if (!format.isYuv()) {
    vdlssg::parallelRows(h, [&](uint32_t y0, uint32_t y1) {
      for (uint32_t y = y0; y < y1; y++) {
        const uint8_t* in = src + size_t(y) * rowBytes;
        float* r = reinterpret_cast<float*>(out.data[0] + ptrdiff_t(y) * out.stride[0]);
        float* g = reinterpret_cast<float*>(out.data[1] + ptrdiff_t(y) * out.stride[1]);
        float* b = reinterpret_cast<float*>(out.data[2] + ptrdiff_t(y) * out.stride[2]);
        fg::unpackRow(reinterpret_cast<const unsigned*>(in), r, g, b, w, true);
      }
    });
    return;
  }
  fg::ColorFormat plain = format;
  plain.transfer = 2;
  fg::YuvRowWriter writer;
  writer.bind(out, plain, int(w), int(h));
  const uint32_t subH = uint32_t(format.subH);
  // 8-bit 4:2:0 SDR: the packed RGBA8 -> YUV420 AVX2 path reads the RGBA rows directly (no float RGB
  // rows through memory). Odd heights keep their single last luma row on the generic path below.
  const bool packedFast = plain.bits == 8 && plain.subW == 2 && plain.subH == 2 && w >= 8;
  vdlssg::parallelRows(uint32_t(writer.chromaRows()), [&](uint32_t c0, uint32_t c1) {
    std::vector<float> rgb(size_t(w) * 3 * size_t(subH));
    for (uint32_t cy = c0; cy < c1; cy++) {
      const uint32_t y0 = cy * uint32_t(format.subH);
      if (packedFast && y0 + 1 < h) {
        writer.writeBlock8Bit420PackedAvx2(
            int(cy), reinterpret_cast<const unsigned*>(src + size_t(y0) * rowBytes),
            reinterpret_cast<const unsigned*>(src + size_t(y0 + 1) * rowBytes), true);
        continue;
      }
      const float* rows[6] = {};
      int count = 0;
      for (uint32_t dy = 0; dy < subH; dy++) {
        const uint32_t y = y0 + dy;
        if (y >= h) break;
        const uint8_t* in = src + size_t(y) * rowBytes;
        float* r = rgb.data() + size_t(count) * 3 * size_t(w);
        float* g = r + w;
        float* b = r + size_t(w) * 2;
        fg::unpackRow(reinterpret_cast<const unsigned*>(in), r, g, b, w, true);
        rows[count * 3 + 0] = r;
        rows[count * 3 + 1] = g;
        rows[count * 3 + 2] = b;
        count++;
      }
      writer.writeBlock(int(cy), rows, count);
    }
  });
}

// ── GPU YUV fast path (lsfg_yuv_convert.h) ──────────────────────────────────────────────────────
// When the source is 8-bit 4:2:0 with left-sited chroma (shiftX == 0: chromaLocation 0 or 2) the
// conversion runs on the GPU instead of the host: the upload slot holds the source planes packed
// row by row (rows padded to 4 bytes) and the readback buffer holds the generated frame in the same
// packed layout, so both host sides reduce to row copies. Any other format keeps the CPU path.
bool yuvGpuFast(const fg::ColorFormat& format) {
  return format.isYuv() && format.bits == 8 && format.subW == 2 && format.subH == 2 &&
         (format.chromaLocation == 0 || format.chromaLocation == 2);
}

// VFG_LSFG_YUV_GPU overrides the GPU conversion (A/B verification and debugging):
// 0 = host RGBA8 conversion both ways, 1/unset = GPU both ways, 2 = GPU upload, host readback.
bool yuvGpuEnabled() {
  static const bool on = [] {
    const char* v = std::getenv("VFG_LSFG_YUV_GPU");
    return !v || std::atoi(v) != 0;
  }();
  return on;
}

YuvConvertParams yuvConvertParams(const fg::ColorFormat& format) {
  fg::ColorFormat plain = format;
  plain.transfer = 2;  // code values, same as packFrame/unpackFrame
  const fg::YuvQuant q = fg::yuvQuant(plain.bits, plain.fullRange);
  const fg::YuvCoefficients co = fg::yuvCoefficients(plain.matrix);
  YuvConvertParams p;
  p.kr = co.kr;
  p.kg = co.kg;
  p.kb = co.kb;
  p.lumaOffset = q.lumaOffset;
  p.lumaScale = q.lumaScale;
  p.chromaOffset = q.chromaOffset;
  p.chromaScale = q.chromaScale;
  p.lumaOutOffset = q.lumaOutOffset;
  p.lumaOutScale = q.lumaOutScale;
  p.chromaOutOffset = q.chromaOutOffset;
  p.chromaOutScale = q.chromaOutScale;
  p.shiftY = format.chromaLocation == 2 ? 1.0f : 0.0f;
  return p;
}

// Packed layout shared with the conversion shaders (lsfg_yuv_shaders.h / lsfg_yuv_convert.cpp):
// YuvPackedLayout / yuvPackedLayout now live in lsfg_border.h so the border pass uses the same
// geometry.

// Copies rows [r0, r1) of one plane. When both sides share a stride the band is one contiguous
// copy: VapourSynth frames are usually row-aligned to the packed stride already (64-byte rows for
// widths that are a multiple of 64), so one memcpy per band replaces a row-by-row loop.
void copyPlaneRows(uint8_t* dst, ptrdiff_t dstStride, const uint8_t* src, ptrdiff_t srcStride,
                   uint32_t rowBytes, uint32_t r0, uint32_t r1, bool contig) {
  if (r1 <= r0) return;
  if (contig) {
    std::memcpy(dst + ptrdiff_t(r0) * dstStride, src + ptrdiff_t(r0) * srcStride,
                size_t(r1 - r0) * size_t(dstStride));
    return;
  }
  for (uint32_t row = r0; row < r1; row++) {
    std::memcpy(dst + ptrdiff_t(row) * dstStride, src + ptrdiff_t(row) * srcStride, rowBytes);
  }
}

// Source planes -> packed YUV upload slot (row copies only).
void packFrameYuv(const fg::PlaneView& src, uint32_t w, uint32_t h, uint8_t* dst) {
  const YuvPackedLayout l = yuvPackedLayout(w, h);
  uint8_t* y = dst;
  uint8_t* u = dst + l.uOff;
  uint8_t* v = dst + l.vOff;
  const bool yContig = src.stride[0] == ptrdiff_t(l.yStride);
  const bool cContig =
      src.stride[1] == ptrdiff_t(l.cwStride) && src.stride[2] == ptrdiff_t(l.cwStride);
  vdlssg::parallelRows(h, [&](uint32_t r0, uint32_t r1) {
    copyPlaneRows(y, ptrdiff_t(l.yStride), src.data[0], src.stride[0], w, r0, r1, yContig);
    const uint32_t c1 = std::min(r1, l.ch);
    if (r0 < c1) {
      copyPlaneRows(u, ptrdiff_t(l.cwStride), src.data[1], src.stride[1], l.cw, r0, c1, cContig);
      copyPlaneRows(v, ptrdiff_t(l.cwStride), src.data[2], src.stride[2], l.cw, r0, c1, cContig);
    }
  });
}

// Packed YUV readback -> caller's planes (row copies only).
void unpackFrameYuv(const uint8_t* src, uint32_t w, uint32_t h, const fg::PlaneSink& out) {
  const YuvPackedLayout l = yuvPackedLayout(w, h);
  const uint8_t* y = src;
  const uint8_t* u = src + l.uOff;
  const uint8_t* v = src + l.vOff;
  const bool yContig = out.stride[0] == ptrdiff_t(l.yStride);
  const bool cContig =
      out.stride[1] == ptrdiff_t(l.cwStride) && out.stride[2] == ptrdiff_t(l.cwStride);
  vdlssg::parallelRows(h, [&](uint32_t r0, uint32_t r1) {
    copyPlaneRows(out.data[0], out.stride[0], y, ptrdiff_t(l.yStride), w, r0, r1, yContig);
    const uint32_t c1 = std::min(r1, l.ch);
    if (r0 < c1) {
      copyPlaneRows(out.data[1], out.stride[1], u, ptrdiff_t(l.cwStride), l.cw, r0, c1, cContig);
      copyPlaneRows(out.data[2], out.stride[2], v, ptrdiff_t(l.cwStride), l.cw, r0, c1, cContig);
    }
  });
}

// Dispatches to whichever shader generation the session was built for:
//  - 3.1: lsfg-vk.dll's SPIR-V resources (lsfg_pipeline.cpp)
//  - 4.0 official: lsfg-vk.dll's 4.0 SPIR-V resources (lsfg4_vk_pipeline.cpp, lsfg-vk layout)
//  - 4.0 MAKO fallback: Lossless.dll's DXBC translated through vkd3d (lsfg4_pipeline.cpp), used
//    only when the installed lsfg-vk.dll predates the 4.0 shaders.
struct HostPipeline {
  enum Kind { k31, kMako, kVk4 };
  Kind kind = k31;
  Pipeline p31;
  std::unique_ptr<Lsfg4Pipeline> p40;
  Lsfg4VkPipeline p4v;

  bool is4() const { return kind != k31; }

  uint8_t* uploadCur() {
    return kind == kVk4 ? p4v.uploadCur() : (kind == kMako ? p40->uploadCur() : p31.uploadCur());
  }
  uint8_t* uploadPrev() {
    return kind == kVk4 ? p4v.uploadPrev() : (kind == kMako ? p40->uploadPrev() : p31.uploadPrev());
  }
  uint8_t* uploadSlot(int slot) {
    return kind == kVk4 ? p4v.uploadSlot(slot) : (kind == kMako ? p40->uploadSlot(slot) : p31.uploadSlot(slot));
  }
  void setUploadCurSlot(int slot) {
    if (kind == kVk4) {
      p4v.setUploadCurSlot(slot);
    } else if (kind == kMako) {
      p40->setUploadCurSlot(slot);
    } else {
      p31.setUploadCurSlot(slot);
    }
  }
  bool gpuYuvAvailable() const {
    if (kind == kVk4) return p4v.gpuYuvAvailable();
    if (kind == kMako) return false;  // MAKO fallback keeps the host RGBA8 conversion
    return p31.gpuYuvAvailable();
  }
  void setYuvConvert(bool uploadYuv, bool readbackYuv, const YuvConvertParams& params) {
    if (kind == kVk4) {
      p4v.setYuvConvert(uploadYuv, readbackYuv, params);
    } else if (kind == k31) {
      p31.setYuvConvert(uploadYuv, readbackYuv, params);
    }
  }
  void setYuvReusePrev(bool reuse) {
    if (kind == kVk4) {
      p4v.setYuvReusePrev(reuse);
    } else if (kind == kMako) {
      if (p40) p40->setYuvReusePrev(reuse);
    } else {
      p31.setYuvReusePrev(reuse);
    }
  }
  const uint8_t* readback(int slot) const {
    return kind == kVk4 ? p4v.readback(slot) : (kind == kMako ? p40->readback(slot) : p31.readback(slot));
  }
  VkDeviceSize frameBytes() const {
    return kind == kVk4 ? p4v.frameBytes() : (kind == kMako ? p40->frameBytes() : p31.frameBytes());
  }
  int slotCount() const {
    return kind == kVk4 ? p4v.slotCount() : (kind == kMako ? p40->slotCount() : p31.slotCount());
  }
  bool runPrePass(uint32_t iteration, std::string& error) {
    if (kind == kVk4) return p4v.runPrePass(iteration, error);
    return kind == kMako ? p40->runPrePass(iteration, error) : p31.runPrePass(iteration, error);
  }
  bool submitPrePass(uint32_t iteration, std::string& error) {
    if (kind == kVk4) return p4v.submitPrePass(iteration, error);
    return kind == kMako ? p40->submitPrePass(iteration, error) : p31.submitPrePass(iteration, error);
  }
  bool waitPrePass(std::string& error) {
    if (kind == kVk4) return p4v.waitPrePass(error);
    return kind == kMako ? p40->waitPrePass(error) : p31.waitPrePass(error);
  }
  bool runMain(uint32_t iteration, float timestamp, int slot, std::string& error) {
    if (kind == kVk4) return p4v.runMain(iteration, timestamp, slot, error);
    return kind == kMako ? p40->runMain(iteration, timestamp, slot, error)
                         : p31.runMain(iteration, timestamp, slot, error);
  }
  bool waitSlot(int slot, std::string& error) {
    if (kind == kVk4) return p4v.waitSlot(slot, error);
    return kind == kMako ? p40->waitSlot(slot, error) : p31.waitSlot(slot, error);
  }
  void waitIdle() {
    if (kind == kVk4) {
      p4v.waitIdle();
    } else if (kind == kMako) {
      if (p40) p40->waitIdle();
    } else {
      p31.waitIdle();
    }
  }
  bool exportBufferHandles(uint64_t& upload, uint64_t& readback, std::string& error) {
    if (kind == kVk4) return p4v.exportBufferHandles(upload, readback, error);
    if (kind == kMako) {
      error = "GPU-resident export is not available for the MAKO LSFG 4.0 fallback";
      return false;
    }
    return p31.exportBufferHandles(upload, readback, error);
  }
  void shutdown() {
    if (kind == kVk4) {
      p4v.shutdown();
    } else if (kind == kMako) {
      if (p40) p40->shutdown();
    } else {
      p31.shutdown();
    }
  }
};

}  // namespace

struct LsfgSession::Impl : fg::HostSession {
  VkDeviceCtx ctx;
  HostPipeline pipeline;
  bool ready = false;
  uint32_t width = 0;
  uint32_t height = 0;
  ResolvedOptions options;
  BorderCrop crop;  // parsed lsfg_crop: bars are padded before the engine, masked back on output
  Lsfg4ShaderLoadInfo shaderInfo;
  uint64_t streamCounter = 0;
  uint32_t iteration = 0;  // pre-pass counter: source layer index of the next pair
  std::mutex lock;

  // The pair currently held by the pre-pass; other slots of the same pair only run the main pass.
  bool pairValid = false;
  uint64_t pairStream = 0;
  int64_t pairIndex = -1;
  int64_t pairB = -1;
  uint32_t pairCount = 0;
  fg::ColorFormat pairFormat;

  // CPU-path scheduler state (guarded by lock): the shared HostScheduler decides when a pair is
  // prepared, which in-between to prefetch and when to wait; these fields describe the pair the
  // hooks below are serving.
  fg::HostScheduler scheduler;
  uint32_t hostIteration = 0;
  uint32_t hostMfCount = 0;

  // Previous pair's packed current frame (guarded by lock): when the next pair's `prev` is the same
  // frame (consecutive pairs of one stream), it is still in its upload slot and need not be packed
  // again -- packing `prev` is half of the upload cost.
  bool lastCurValid = false;
  int lastCurSlot = 0;
  const uint8_t* lastCurData0 = nullptr;
  uint64_t lastCurStream = 0;
  int64_t lastCurPairIndex = -1;
  fg::ColorFormat lastCurFormat;
  // True when the current pair's readback buffer holds packed YUV (GPU conversion path) rather
  // than RGBA8; set in hostPreparePair before any frame of the pair is submitted/unpacked.
  bool readbackYuv = false;
  // Per ring slot: whether that slot's readback buffer holds packed YUV. With look-ahead the next
  // pair's prepare runs before this pair is unpacked, so hostUnpack reads the slot's own flag.
  bool slotReadbackYuv[fg::kHostSlots] = {false, false};

  // Look-ahead hint from the filter (guarded by lock): the next pair's current frame, valid only
  // inside the generate() call that set it.
  struct NextHint {
    bool valid = false;
    uint64_t streamId = 0;
    int64_t pairIndex = -1;
    fg::PlaneView cur;
  } nextHint;

  bool hostPreparePair(const fg::HostRequest& req, int slot, std::string& error) override {
    (void)slot;
    const double u0 = nowMs();
    // The pair's current frame goes to upload slot curSlot and the previous frame to the other slot;
    // setUploadCurSlot tells the pipeline which slot is the current one (regions[0] -> layer
    // iteration%2, regions[1] -> layer (iteration+1)%2). When `prev` is the frame packed as the
    // previous pair's `cur` (same stream, next pair index, same format, same plane pointers) it is
    // still in the upload buffer, so only the new current frame is packed into the other slot.
    const bool reusePrev = lastCurValid && req.streamId == lastCurStream &&
                           req.pairIndex == lastCurPairIndex + 1 &&
                           lastCurFormat.matches(*req.format) && lastCurData0 != nullptr &&
                           req.prev->data[0] == lastCurData0;
    const int prevSlot = reusePrev ? lastCurSlot : 0;
    const int curSlot = reusePrev ? 1 - lastCurSlot : 1;
    // 8-bit 4:2:0 sources go through the GPU YUV conversion when the pipeline supports it: the
    // upload slots hold packed planes (host copies rows only), the pre-pass converts them into the
    // source image layers and the main pass writes packed YUV into the readback buffer.
    const bool fastYuv =
        yuvGpuEnabled() && pipeline.gpuYuvAvailable() && yuvGpuFast(*req.format);
    // VFG_LSFG_YUV_GPU=2 keeps the GPU upload conversion but the host readback conversion
    // (debugging: isolates the upload side from the readback side).
    static const bool yuvOutDisabled = [] {
      const char* v = std::getenv("VFG_LSFG_YUV_GPU");
      return v && std::atoi(v) == 2;
    }();
    readbackYuv = fastYuv && !yuvOutDisabled;
    if (fastYuv) {
      pipeline.setYuvConvert(true, readbackYuv, yuvConvertParams(*req.format));
      if (!reusePrev) {
        packFrameYuv(*req.prev, width, height, pipeline.uploadSlot(prevSlot));
        padYuv420Border(pipeline.uploadSlot(prevSlot), width, height, crop);
      }
      packFrameYuv(*req.cur, width, height, pipeline.uploadSlot(curSlot));
      padYuv420Border(pipeline.uploadSlot(curSlot), width, height, crop);
    } else {
      pipeline.setYuvConvert(false, false, YuvConvertParams{});
      if (!reusePrev) {
        packFrame(*req.prev, *req.format, width, height, pipeline.uploadSlot(prevSlot));
        padRgbaBorder(pipeline.uploadSlot(prevSlot), width, height, crop);
      }
      packFrame(*req.cur, *req.format, width, height, pipeline.uploadSlot(curSlot));
      padRgbaBorder(pipeline.uploadSlot(curSlot), width, height, crop);
    }
    // With the packed previous frame still in its slot, its source layer conversion from the
    // previous pair is still valid too: the GPU upload shader then converts the current frame only.
    // The reused previous frame is still in the other upload slot, and its layer/image in the
    // pipeline still holds that frame from the previous pair's pre-pass: skip copying it again.
    pipeline.setYuvReusePrev(reusePrev);
    pipeline.setUploadCurSlot(curSlot);
    const double uploadMs = nowMs() - u0;
    std::string pipeError;
    // The alpha result keeps three iteration groups and the main-pass shaders blend the current
    // group with the two previous ones for temporal flow smoothing. On the very first pair those
    // two groups have no history yet, which leaves the first generated frame visibly noisier
    // (especially in performance mode). Prime them with the same pair's flows first: two extra
    // pre-passes, paid once per session.
    if (iteration == 0 && pipeline.kind == HostPipeline::k31) {
      if (!pipeline.runPrePass(2, pipeError) || !pipeline.runPrePass(1, pipeError)) {
        error = "LSFG pre-pass (priming) failed: " + pipeError;
        return false;
      }
    }
    if (iteration == 0 && pipeline.kind == HostPipeline::kMako) {
      // LSFG 4.0 synthesises between frameCopies[1 - parity] (the previous real frame) and
      // frameCopies[parity] (the current one), so the previous frame must already be in history.
      // Run one extra pre-pass at parity 0 with `prev` as its current frame (what MAKO's host does
      // with scheduleFrameHistory() on the first real frame); the pair's own pre-pass then runs at
      // parity 1 with `cur` as current and `prev` as the previous copy. The prime uses both slots
      // for `prev`, so the pair's own cur/prev are packed again afterwards.
      packFrame(*req.prev, *req.format, width, height, pipeline.uploadSlot(0));
      padRgbaBorder(pipeline.uploadSlot(0), width, height, crop);
      packFrame(*req.prev, *req.format, width, height, pipeline.uploadSlot(1));
      padRgbaBorder(pipeline.uploadSlot(1), width, height, crop);
      pipeline.setUploadCurSlot(0);
      std::string primeError;
      if (!pipeline.runPrePass(0, primeError)) {
        error = "LSFG 4.0 pre-pass (priming) failed: " + primeError;
        return false;
      }
      iteration = 1;
      packFrame(*req.cur, *req.format, width, height, pipeline.uploadSlot(curSlot));
      padRgbaBorder(pipeline.uploadSlot(curSlot), width, height, crop);
      packFrame(*req.prev, *req.format, width, height, pipeline.uploadSlot(prevSlot));
      padRgbaBorder(pipeline.uploadSlot(prevSlot), width, height, crop);
      pipeline.setUploadCurSlot(curSlot);
    }
    if (iteration == 0 && pipeline.kind == HostPipeline::kVk4) {
      // Seed iteration 0 with the first pair itself: the shaders read layer iteration%2 as the
      // current frame, so putting cur in layer 0 and prev in layer 1 here gives the temporal flow
      // history (betaTemporalImage) a real flow field before the pair's own pre-pass runs at
      // iteration 1 with the parity swapped (cur in layer 1, prev in layer 0).
      std::string primeError;
      if (!pipeline.runPrePass(0, primeError)) {
        error = "LSFG 4.0 pre-pass (priming) failed: " + primeError;
        return false;
      }
      iteration = 1;
    }
    // The pair's own pre-pass is submitted without waiting: the main pass submitted after it on
    // the same queue is ordered after it, so the host never blocks here.
    if (!pipeline.submitPrePass(iteration, pipeError)) {
      error = "LSFG pre-pass failed: " + pipeError;
      return false;
    }
    hostIteration = iteration;
    hostMfCount = req.mfCount;
    ++iteration;
    lastCurValid = true;
    lastCurSlot = curSlot;
    lastCurData0 = req.cur->data[0];
    lastCurStream = req.streamId;
    lastCurPairIndex = req.pairIndex;
    lastCurFormat = *req.format;
    pairValid = true;
    pairStream = req.streamId;
    pairIndex = req.pairIndex;
    pairB = -1;  // the CPU path overwrote the upload buffer, so the next device pair is new
    pairCount = req.mfCount;
    pairFormat = *req.format;
    FGLOG_D("vlsfg", "host prepare: upload=%.2f pre_submit=%.2f", uploadMs,
            nowMs() - u0 - uploadMs);
    return true;
  }

  bool hostSubmit(uint32_t mfIndex, int slot, std::string& error) override {
    if (slot >= 0 && slot < fg::kHostSlots) slotReadbackYuv[slot] = readbackYuv;
    const float t = float(mfIndex) / float(hostMfCount + 1);
    std::string pipeError;
    if (!pipeline.runMain(hostIteration, t, slot, pipeError)) {
      error = "LSFG main pass failed: " + pipeError;
      return false;
    }
    return true;
  }

  bool hostWait(int slot, std::string& error) override {
    std::string pipeError;
    if (!pipeline.waitSlot(slot, pipeError)) {
      error = "LSFG wait failed: " + pipeError;
      return false;
    }
    return true;
  }

  bool hostUnpack(const fg::HostRequest& req, int slot, fg::GenerateResult& result,
                  std::string& error) override {
    const uint8_t* rb = pipeline.readback(slot);
    if (!rb) {
      error = "LSFG readback buffer is not host-mapped";
      return false;
    }
    const double p0 = nowMs();
    const bool yuvSlot = slot >= 0 && slot < fg::kHostSlots && slotReadbackYuv[slot];
    // The engine produced the whole frame (the bars were padded with picture edge before the
    // pre-pass), so the bars are written back to black before the frame leaves the plugin.
    uint8_t* rbw = const_cast<uint8_t*>(rb);
    if (yuvSlot) {
      const YuvConvertParams p = yuvConvertParams(*req.format);
      maskYuv420Border(rbw, width, height, crop, uint8_t(p.lumaOutOffset + 0.5f),
                       uint8_t(p.chromaOutOffset + 0.5f));
      unpackFrameYuv(rb, width, height, *req.sink);
    } else {
      maskRgbaBorder(rbw, width, height, crop);
      unpackFrame(rb, *req.format, width, height, *req.sink);
    }
    FGLOG_D("vlsfg", "host unpack: slot=%d unpack=%.2f", slot, nowMs() - p0);
    result.valid = true;
    return true;
  }

  void hostDrain() override { pipeline.waitIdle(); }

  // Look-ahead: the filter handed over the next pair's current frame (srcA+2) for the last
  // in-between of this pair. When the hint matches, the next pair is prepared and its first
  // in-between submitted on the other ring slot before this frame is waited and unpacked, so the
  // host pack/unpack overlaps the GPU evaluation instead of alternating with it. VFG_LSFG_LOOKAHEAD=0
  // turns it off (A/B runs).
  static bool lookaheadEnabled() {
    static const bool enabled = [] {
      const char* v = std::getenv("VFG_LSFG_LOOKAHEAD");
      return !(v && std::atoi(v) == 0);
    }();
    return enabled;
  }
  bool hostCanPrefetchNextPair(const fg::HostRequest& req) const override {
    if (!lookaheadEnabled() || gpuMode || !nextHint.valid || !nextHint.cur.data[0]) return false;
    return nextHint.streamId == req.streamId && nextHint.pairIndex == req.pairIndex + 1;
  }
  bool hostPrefetchNextPair(const fg::HostRequest& req, int slot, std::string& error) override {
    // The previous pair's pre-pass may still be copying its frames out of the upload buffer: wait
    // for it before packing the next pair into the slot it reads (its main pass is still in flight
    // and keeps the GPU busy meanwhile).
    std::string pipeError;
    if (!pipeline.waitPrePass(pipeError)) {
      error = "LSFG pre-pass wait failed: " + pipeError;
      return false;
    }
    fg::HostRequest next = req;
    next.prev = req.cur;  // the next pair's previous frame is this pair's current frame
    next.cur = &nextHint.cur;
    next.pairIndex = req.pairIndex + 1;
    next.mfIndex = 1;
    next.sink = nullptr;  // the pass is unpacked by the generate() call that consumes it
    if (!hostPreparePair(next, slot, error)) return false;
    return hostSubmit(1, slot, error);
  }

  // What a filter must agree on to share this session (besides the frame size).
  std::string adapterKey;
  bool gpuMode = false;
  uint8_t uuid[16] = {};
  // GPU-resident mode: CUDA import of the exported buffers, shared by every stage the session
  // serves (see BufferImport). Created by lsfg_gpu.cpp on first use; released in shutdown().
  gpu::BufferImport* bufferImport = nullptr;

  bool init(const fg::Config& config, std::string& error) {
    width = config.width;
    height = config.height;
    adapterKey = adapterKeyOf(config);
    gpuMode = config.vsVulkan;
    if (gpuMode) std::memcpy(uuid, config.vsVulkanUuid, sizeof uuid);
    if (width < 64 || height < 64) {
      error = "frame size " + std::to_string(width) + "x" + std::to_string(height) +
              " is below the 64x64 minimum of the LSFG engine";
      return false;
    }
    // The DLL is both the package marker and the shader container; lsfg_dll=, then VFG_LSFG_DLL,
    // then <proxyDir>\lsfg-vk.dll.
    options = resolveOptions(config);
    if (!parseBorderCrop(options.cropText, crop)) {
      error = "lsfg_crop must be \"left,top,right,bottom\" in pixels, got \"" + options.cropText +
              "\"";
      return false;
    }
    if (crop.active() && !crop.validFor(width, height)) {
      error = "lsfg_crop " + options.cropText + " leaves no picture in " + std::to_string(width) +
              "x" + std::to_string(height);
      return false;
    }
    const bool model4 = options.model == 1;
    // LSFG 4.0 has two providers:
    //  - official: lsfg-vk.dll's 4.0 SPIR-V resources (resources 101..163). Preferred.
    //  - MAKO fallback: Lossless.dll's DXBC shaders translated through libvkd3d-shader. Only used
    //    when the installed lsfg-vk.dll predates the 4.0 shaders; it stays CPU-only, SDR sRGB and
    //    without lsfg_perf / lsfg_fp16 variants.
    HostPipeline::Kind provider = HostPipeline::k31;
    Lsfg4VkShaderSet vkShaders;
    std::string vkShaderError;
    if (model4) {
      if (fileExists(options.dllPath) &&
          loadLsfg4VkShaders(options.dllPath, options.pipe.halfPrecision, vkShaders,
                             vkShaderError)) {
        provider = HostPipeline::kVk4;
      } else {
        if (!fileExists(options.dllPath)) {
          vkShaderError = "lsfg-vk.dll not found at " + wideToUtf8(options.dllPath);
        }
        if (gpuMode) {
          // The MAKO Lossless.dll fallback has no exported buffers: the GPU-resident path needs the
          // official 4.0 shader set from lsfg-vk.dll.
          error = "lsfg_model=4.0 GPU-resident path (Resident=1/2) needs the official 4.0 shaders in "
                  "lsfg-vk.dll: " + vkShaderError;
          return false;
        }
        // Fall back to the MAKO provider; validate its narrower option support first.
        if (options.pipe.performance || options.pipe.halfPrecision) {
          error = "lsfg_model=4.0 does not provide lsfg_perf / lsfg_fp16 shader variants; leave them off";
          return false;
        }
        if (options.pipe.colorSpace != 0 || options.pipe.transferFunction != 0) {
          error = "lsfg_model=4.0 currently supports only srgb/srgb colour (lsfg_color_space=srgb, "
                  "lsfg_transfer=srgb)";
          return false;
        }
        provider = HostPipeline::kMako;
        if (config.log) {
          FGLOG_W("vlsfg",
                  "lsfg_model=4.0: official 4.0 shaders unavailable (%s); falling back to the MAKO "
                  "Lossless.dll provider",
                  vkShaderError.c_str());
        }
      }
    } else if (!fileExists(options.dllPath)) {
      error = "lsfg-vk.dll not found at " + wideToUtf8(options.dllPath) +
              " (point proxy_dir or lsfg_dll at the Lossless Scaling folder, or set VFG_LSFG_DLL)";
      return false;
    }

    const double t0 = nowMs();
    const bool halfPrecision =
        provider == HostPipeline::kMako ? false : options.pipe.halfPrecision;
    const bool formatless = provider == HostPipeline::kMako;
    const bool requireGather = provider == HostPipeline::kVk4;
    if (!ctx.init(config.adapterIndex, config.adapterAuto, halfPrecision, gpuMode ? uuid : nullptr,
                  gpuMode, formatless, requireGather, error))
      return false;
    if (provider == HostPipeline::kVk4) {
      pipeline.kind = HostPipeline::kVk4;
      if (!pipeline.p4v.init(&ctx, vkShaders, width, height, options.pipe, error)) {
        ctx.destroy();
        return false;
      }
    } else if (provider == HostPipeline::kMako) {
      Lsfg4ShaderSet shaders;
      if (!loadLsfg4Shaders(options.losslessPath, options.vkd3dPath, options.cacheRoot, shaders,
                            shaderInfo, error)) {
        ctx.destroy();
        return false;
      }
      pipeline.kind = HostPipeline::kMako;
      pipeline.p40.reset(new Lsfg4Pipeline());
      Lsfg4Options o4;
      o4.flow = options.pipe.flow;
      o4.hdr = false;  // the CPU RGBA8 path always runs the SDR model
      if (!pipeline.p40->init(&ctx, shaders, width, height, o4, error)) {
        ctx.destroy();
        return false;
      }
    } else if (!pipeline.p31.init(&ctx, options.dllPath, width, height, options.pipe, error)) {
      ctx.destroy();
      return false;
    }
    ready = true;
    if (config.log) {
      if (provider == HostPipeline::kVk4) {
        FGLOG_I("vlsfg",
                "session: model=4.0 provider=lsfg-vk size=%ux%u flow=%.2f fp16=%d color=%u "
                "transfer=%u shaders=%u passes=%u iters=%u resident=%d init_ms=%.1f",
                width, height, options.pipe.flow, int(options.pipe.halfPrecision),
                options.pipe.colorSpace, options.pipe.transferFunction, pipeline.p4v.shaderCount(),
                pipeline.p4v.passCount(), pipeline.p4v.iterationLimit(), int(gpuMode),
                nowMs() - t0);
      } else if (provider == HostPipeline::kMako) {
        FGLOG_I("vlsfg",
                "session: model=4.0 provider=mako size=%ux%u flow=%.2f color=%u transfer=%u passes=%u "
                "shaders=32 cache_hit=%d translated=%d cached=%d cache=%s init_ms=%.1f",
                width, height, options.pipe.flow, options.pipe.colorSpace,
                options.pipe.transferFunction, pipeline.p40->passCount(), int(shaderInfo.fromCache),
                int(shaderInfo.translated), int(shaderInfo.cached),
                wideToUtf8(options.cacheRoot).c_str(), nowMs() - t0);
      } else {
        FGLOG_I("vlsfg",
                "session: model=3.1 gpu=%s size=%ux%u flow=%.2f perf=%d fp16=%d color=%u transfer=%u "
                "shaders=26 resident=%d init_ms=%.1f",
                ctx.props.deviceName, width, height, options.pipe.flow, int(options.pipe.performance),
                int(options.pipe.halfPrecision), options.pipe.colorSpace,
                options.pipe.transferFunction, int(gpuMode), nowMs() - t0);
      }
    }
    return true;
  }

  void shutdown() {
    // The CUDA import must go before the Vulkan buffers it maps are freed (pipeline.shutdown /
    // ctx.destroy below), and its primary context reference belongs to the import.
    if (bufferImport) {
      gpu::destroyBufferImport(bufferImport);
      bufferImport = nullptr;
    }
    if (ready) {
      scheduler.reset(*this);
      pipeline.shutdown();
      ready = false;
    }
    ctx.destroy();
  }
};

namespace {

std::mutex g_sessionLock;
LsfgSession* g_session = nullptr;
int g_refs = 0;

}  // namespace

LsfgSession::LsfgSession(Impl* impl) : impl_(impl) {}
LsfgSession::~LsfgSession() {
  if (impl_) {
    impl_->shutdown();
    delete impl_;
    impl_ = nullptr;
  }
}

uint32_t LsfgSession::width() const { return impl_->width; }
uint32_t LsfgSession::height() const { return impl_->height; }
bool LsfgSession::gpuResident() const { return impl_->gpuMode; }
const uint8_t* LsfgSession::deviceUuid() const { return impl_->uuid; }
BorderCrop LsfgSession::borderCrop() const { return impl_->crop; }
gpu::BufferImport* LsfgSession::bufferImport() const { return impl_->bufferImport; }
void LsfgSession::setBufferImport(gpu::BufferImport* import) { impl_->bufferImport = import; }

bool LsfgSession::exportGpuBuffers(GpuBufferHandles& out, std::string& error) {
  out = GpuBufferHandles{};
  Impl& s = *impl_;
  std::lock_guard<std::mutex> guard(s.lock);
  if (!s.ready) {
    error = "lsfg session is not initialised";
    return false;
  }
  if (!s.options.pipe.exportBuffers) {
    error = "the lsfg session was not created in GPU-resident mode";
    return false;
  }
  uint64_t up = 0, rb = 0;
  if (!s.pipeline.exportBufferHandles(up, rb, error)) return false;
  out.upload = up;
  out.readback = rb;
  out.frameBytes = s.pipeline.frameBytes();
  out.uploadBytes = out.frameBytes * 2;
  out.readbackBytes = out.frameBytes;
  return true;
}

uint64_t LsfgSession::newStream() {
  std::lock_guard<std::mutex> guard(impl_->lock);
  // Retire any prefetched pass of the previous stream before handing out a new id.
  impl_->scheduler.reset(*impl_);
  return ++impl_->streamCounter;
}

LsfgSession* LsfgSession::acquire(const fg::Config& config, std::string& error) {
  // Every lsfg_* knob shapes the pipeline (shader set, layer counts, flow, UBO colour fields), so
  // a filter that asks for a different variant must not share the running session.
  const ResolvedOptions wanted = resolveOptions(config);
  std::lock_guard<std::mutex> guard(g_sessionLock);
  if (g_session) {
    Impl* old = g_session->impl_;
    const bool same = old->width == config.width && old->height == config.height &&
                      old->adapterKey == adapterKeyOf(config) && old->options.key == wanted.key &&
                      old->ready;
    if (same) {
      ++g_refs;
      return g_session;
    }
    if (g_refs > 0) {
      error = "only one frame size per process is supported (restart with a single size)";
      return nullptr;
    }
    // An idle session from an earlier filter (kept across seeks) and this filter asks for another
    // shape: rebuild it.
    delete g_session;
    g_session = nullptr;
  }
  std::unique_ptr<LsfgSession> session(new LsfgSession(new Impl()));
  if (!session->impl_->init(config, error)) return nullptr;
  g_session = session.release();
  g_refs = 1;
  return g_session;
}

void LsfgSession::release(LsfgSession* session) {
  if (!session) return;
  std::lock_guard<std::mutex> guard(g_sessionLock);
  if (session != g_session) return;
  if (--g_refs > 0) return;
  // Kept for the next filter across a seek, exactly like the FSR4/FlyHigh sessions; a new stream id
  // makes the pair cache miss on the first frame of the new filter.
  if (!fg::keepSessionAcrossFilters()) {
    g_session = nullptr;
    delete session;
  }
}

void LsfgSession::setNextPairHint(uint64_t streamId, int64_t pairIndex, const fg::PlaneView* cur,
                                  const fg::PlaneView* mv) {
  (void)mv;
  std::lock_guard<std::mutex> guard(impl_->lock);
  Impl& s = *impl_;
  if (!cur || !cur->data[0]) {
    s.nextHint.valid = false;
    return;
  }
  s.nextHint.valid = true;
  s.nextHint.streamId = streamId;
  s.nextHint.pairIndex = pairIndex;
  s.nextHint.cur = *cur;
}

bool LsfgSession::generate(const fg::PlaneView& prev, const fg::PlaneView& cur,
                           const fg::PlaneView* prevMv, const fg::PlaneView* curMv,
                           uint64_t streamId, int64_t pairIndex, uint32_t multiFrameCount,
                           uint32_t multiFrameIndex, const fg::ColorFormat& format,
                           const fg::PlaneSink& out, fg::GenerateResult& result,
                           std::string& error) {
  (void)prevMv;
  (void)curMv;
  Impl& s = *impl_;
  std::lock_guard<std::mutex> guard(s.lock);
  if (!s.ready) {
    error = "lsfg session is not initialised";
    return false;
  }
  if (s.options.pipe.exportBuffers) {
    error = "the lsfg session is GPU-resident; use generateDevice";
    return false;
  }
  // multiFrameCount = 1 is the midpoint, 2 gives thirds, 3 quarters, ...: a cadence group asks for
  // run_k * multi - 1 in-betweens (up to 17).
  if (multiFrameCount < 1 || multiFrameIndex < 1 || multiFrameIndex > multiFrameCount ||
      multiFrameCount > 17) {
    error = "frame index " + std::to_string(multiFrameIndex) + "/" + std::to_string(multiFrameCount) +
            " is out of range";
    return false;
  }
  fg::HostRequest req;
  req.prev = &prev;
  req.cur = &cur;
  req.streamId = streamId;
  req.pairIndex = pairIndex;
  req.mfCount = multiFrameCount;
  req.mfIndex = multiFrameIndex;
  req.format = &format;
  req.sink = &out;
  if (!s.scheduler.run(s, req, result, error)) return false;
  return true;
}

bool LsfgSession::generateDevice(uint64_t streamId, int64_t pairIndex, int64_t pairB,
                                 uint32_t multiFrameCount, uint32_t multiFrameIndex,
                                 const fg::ColorFormat& format, fg::GenerateResult& result,
                                 std::string& error) {
  Impl& s = *impl_;
  std::lock_guard<std::mutex> guard(s.lock);
  if (!s.ready) {
    error = "lsfg session is not initialised";
    return false;
  }
  if (!s.options.pipe.exportBuffers) {
    error = "the lsfg session was not created in GPU-resident mode";
    return false;
  }
  if (multiFrameCount < 1 || multiFrameIndex < 1 || multiFrameIndex > multiFrameCount ||
      multiFrameCount > 17) {
    error = "frame index " + std::to_string(multiFrameIndex) + "/" + std::to_string(multiFrameCount) +
            " is out of range";
    return false;
  }
  // The CUDA stage always writes cur into upload slot 0 and prev into slot 1, and the CPU-path
  // prev-reuse tracking no longer describes the upload buffer.
  s.pipeline.setUploadCurSlot(0);
  s.lastCurValid = false;
  const float t = float(multiFrameIndex) / float(multiFrameCount + 1);
  const double tStart = nowMs();

  double pairMs = 0.0, mainMs = 0.0;
  const bool needPair = !s.pairValid || s.pairStream != streamId || s.pairIndex != pairIndex ||
                        s.pairB != pairB || s.pairCount != multiFrameCount ||
                        !s.pairFormat.matches(format);
  if (needPair) {
    const double p0 = nowMs();
    std::string pipeError;
    if (s.iteration == 0 && s.pipeline.kind == HostPipeline::k31) {
      if (!s.pipeline.runPrePass(2, pipeError) || !s.pipeline.runPrePass(1, pipeError)) {
        s.pairValid = false;
        error = "LSFG pre-pass (priming) failed: " + pipeError;
        return false;
      }
    }
    if (s.iteration == 0 && s.pipeline.kind == HostPipeline::kVk4) {
      // Seed iteration 0 with the first pair itself (the upload buffer already holds cur/prev from
      // the CUDA stage): gives the temporal flow history a real field before the pair's own
      // pre-pass runs at iteration 1 with the parity swapped, same as hostPreparePair.
      if (!s.pipeline.runPrePass(0, pipeError)) {
        s.pairValid = false;
        error = "LSFG 4.0 pre-pass (priming) failed: " + pipeError;
        return false;
      }
      s.iteration = 1;
    }
    if (!s.pipeline.runPrePass(s.iteration, pipeError)) {
      s.pairValid = false;
      error = "LSFG pre-pass failed: " + pipeError;
      return false;
    }
    pairMs = nowMs() - p0;
    ++s.iteration;
    s.pairValid = true;
    s.pairStream = streamId;
    s.pairIndex = pairIndex;
    s.pairB = pairB;
    s.pairCount = multiFrameCount;
    s.pairFormat = format;
  }

  const double m0 = nowMs();
  std::string pipeError;
  const uint32_t pairIteration = s.iteration - 1;  // iteration of the pair's pre-pass
  // The GPU-resident pipeline exports a single readback slot (lsfg_pipeline.cpp slotCount_ = 1), so
  // the main pass is submitted and waited on here; overlapping it with the next frame's upload or
  // the previous frame's publish would need per-slot exported readback buffers and a deferred
  // fromDstSlot/publishOutput chain in lsfg_gpu_filter. Keep the synchronous wait until that exists.
  if (!s.pipeline.runMain(pairIteration, t, 0, pipeError) || !s.pipeline.waitSlot(0, pipeError)) {
    error = "LSFG main pass failed: " + pipeError;
    return false;
  }
  mainMs = nowMs() - m0;

  FGLOG_D("vlsfg", "gpu timing: pre=%.2f main=%.2f", pairMs, mainMs);
  result.valid = true;
  result.uploadMs = 0.0;
  result.readbackMs = mainMs;
  result.evaluateMs = pairMs + mainMs;
  result.gpuMs = pairMs + mainMs;  // submitAndWait() inside the pipeline waits for the GPU
  result.wallMs = nowMs() - tStart;
  return true;
}

}  // namespace lsfg
