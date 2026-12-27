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
          ";gpu=" + std::to_string(int(config.vsVulkan)) + ";";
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
void packFrame(const fg::PlaneView& src, const fg::ColorFormat& format, uint32_t w, uint32_t h,
               uint8_t* dst) {
  const size_t rowBytes = size_t(w) * 4;
  if (!format.isYuv()) {
    for (uint32_t y = 0; y < h; y++) {
      const float* r = reinterpret_cast<const float*>(src.data[0] + ptrdiff_t(y) * src.stride[0]);
      const float* g = reinterpret_cast<const float*>(src.data[1] + ptrdiff_t(y) * src.stride[1]);
      const float* b = reinterpret_cast<const float*>(src.data[2] + ptrdiff_t(y) * src.stride[2]);
      fg::packRow(r, g, b, reinterpret_cast<unsigned*>(dst + size_t(y) * rowBytes), w, true);
    }
    return;
  }
  fg::ColorFormat plain = format;
  plain.transfer = 2;
  const fg::YuvQuant quant = fg::yuvQuant(plain.bits, plain.fullRange);
  const fg::YuvCoefficients co = fg::yuvCoefficients(plain.matrix);
  std::vector<float> r(w), g(w), b(w);
  for (uint32_t y = 0; y < h; y++) {
    fg::yuvRowToRgb(src, plain, int(w), int(h), int(y), quant, co, r.data(), g.data(), b.data());
    fg::packRow(r.data(), g.data(), b.data(), reinterpret_cast<unsigned*>(dst + size_t(y) * rowBytes),
                w, true);
  }
}

// One RGBA8 frame from the engine into the caller's planes (float RGBS, or planar YUV through the
// shared YUV row writer; chroma is averaged over each subW x subH block as in the other engines).
void unpackFrame(const uint8_t* src, const fg::ColorFormat& format, uint32_t w, uint32_t h,
                 const fg::PlaneSink& out) {
  const size_t rowBytes = size_t(w) * 4;
  if (!format.isYuv()) {
    for (uint32_t y = 0; y < h; y++) {
      const uint8_t* in = src + size_t(y) * rowBytes;
      float* r = reinterpret_cast<float*>(out.data[0] + ptrdiff_t(y) * out.stride[0]);
      float* g = reinterpret_cast<float*>(out.data[1] + ptrdiff_t(y) * out.stride[1]);
      float* b = reinterpret_cast<float*>(out.data[2] + ptrdiff_t(y) * out.stride[2]);
      fg::unpackRow(reinterpret_cast<const unsigned*>(in), r, g, b, w, true);
    }
    return;
  }
  fg::ColorFormat plain = format;
  plain.transfer = 2;
  fg::YuvRowWriter writer;
  writer.bind(out, plain, int(w), int(h));
  const int subH = format.subH;
  std::vector<float> rgb(size_t(w) * 3 * size_t(subH));
  const float* rows[6] = {};
  for (int cy = 0; cy < writer.chromaRows(); cy++) {
    int count = 0;
    for (int dy = 0; dy < subH; dy++) {
      const uint32_t y = uint32_t(cy) * uint32_t(subH) + uint32_t(dy);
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
    writer.writeBlock(cy, rows, count);
  }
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

  bool hostPreparePair(const fg::HostRequest& req, int slot, std::string& error) override {
    (void)slot;
    const double u0 = nowMs();
    // uploadCur() goes to source layer iteration%2, uploadPrev() to layer (iteration+1)%2.
    packFrame(*req.cur, *req.format, width, height, pipeline.uploadCur());
    packFrame(*req.prev, *req.format, width, height, pipeline.uploadPrev());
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
      // parity 1 with `cur` as current and `prev` as the previous copy.
      packFrame(*req.prev, *req.format, width, height, pipeline.uploadCur());
      packFrame(*req.prev, *req.format, width, height, pipeline.uploadPrev());
      std::string primeError;
      if (!pipeline.runPrePass(0, primeError)) {
        error = "LSFG 4.0 pre-pass (priming) failed: " + primeError;
        return false;
      }
      iteration = 1;
    }
    if (iteration == 0 && pipeline.kind == HostPipeline::kVk4) {
      // Seed iteration 0 with the first pair itself: the shaders read layer iteration%2 as the
      // current frame, so putting cur in layer 0 and prev in layer 1 here gives the temporal flow
      // history (betaTemporalImage) a real flow field before the pair's own pre-pass runs at
      // iteration 1 with the parity swapped (cur in layer 1, prev in layer 0).
      packFrame(*req.cur, *req.format, width, height, pipeline.uploadCur());
      packFrame(*req.prev, *req.format, width, height, pipeline.uploadPrev());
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
    unpackFrame(rb, *req.format, width, height, *req.sink);
    FGLOG_D("vlsfg", "host unpack: slot=%d unpack=%.2f", slot, nowMs() - p0);
    result.valid = true;
    return true;
  }

  void hostDrain() override { pipeline.waitIdle(); }

  // What a filter must agree on to share this session (besides the frame size).
  std::string adapterKey;
  bool gpuMode = false;
  uint8_t uuid[16] = {};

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
