// flyhigh_session.cpp - FlyHigh Engine session behind the shared frame-generation core.
//
// Frames are handed in and out as RGBA8 through the C ABI declared in third_party/flyhigh/flyhigh.h,
// loaded at run time from <proxyDir>\flyhigh.dll (or <proxyDir>\lib\flyhigh.dll). The engine runs on
// wgpu (Vulkan or DX12), so nothing here links against a GPU SDK.

#include "engines/flyhigh/flyhigh_session.h"

#include "common/cpu_schedule.h"
#include "common/fg_log.h"
#include "common/yuv.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "flyhigh.h"

namespace flyhigh {
namespace {

double nowMs() {
  using clock = std::chrono::steady_clock;
  return std::chrono::duration<double, std::milli>(clock::now().time_since_epoch()).count();
}

std::string wideToUtf8(const std::wstring& wide) {
  if (wide.empty()) return std::string();
  const int need = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), int(wide.size()), nullptr, 0, nullptr, nullptr);
  if (need <= 0) return std::string();
  std::string text(size_t(need), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), int(wide.size()), &text[0], need, nullptr, nullptr);
  return text;
}

bool fileExists(const std::wstring& path) {
  return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// A model folder holds graph.json and the flyhighfg manifest + weights (fh_model_load contract).
bool hasModel(const std::wstring& dir) {
  return fileExists(dir + L"\\graph.json") && fileExists(dir + L"\\flyhighfg.json") &&
         fileExists(dir + L"\\flyhighfg.bin");
}

// Finds the model folder: VFG_FLYHIGH_MODEL (path, or a name looked up in the package) first, then
// the video model of the release package and the layouts a hand-assembled proxy dir may use.
bool findModelDir(const std::wstring& proxyDir, std::wstring& out, std::string& error) {
  std::vector<std::wstring> candidates;
  const char* env = std::getenv("VFG_FLYHIGH_MODEL");
  if (env && *env) {
    int need = MultiByteToWideChar(CP_UTF8, 0, env, -1, nullptr, 0);
    if (need > 0) {
      std::wstring wide(size_t(need), L'\0');
      MultiByteToWideChar(CP_UTF8, 0, env, -1, &wide[0], need);
      while (!wide.empty() && wide.back() == L'\0') wide.pop_back();
      candidates.push_back(wide);
      candidates.push_back(proxyDir + L"\\" + wide);
      candidates.push_back(proxyDir + L"\\models\\" + wide);
    }
  }
  candidates.push_back(proxyDir + L"\\flyhighfg2");
  candidates.push_back(proxyDir + L"\\models\\flyhighfg2");
  candidates.push_back(proxyDir + L"\\models");
  candidates.push_back(proxyDir);
  std::string tried;
  for (const auto& dir : candidates) {
    if (hasModel(dir)) {
      out = dir;
      return true;
    }
    if (!tried.empty()) tried += "; ";
    tried += wideToUtf8(dir);
  }
  error = "no FlyHigh model folder (graph.json, flyhighfg.json, flyhighfg.bin) found, tried: " + tried;
  return false;
}

// The adapter string handed to fh_engine_create: VFG_FLYHIGH_ADAPTER verbatim when set, "#N" for an
// explicitly chosen plugin adapter index (gpu=), empty for the default high-performance GPU.
std::string adapterString(const fg::Config& config) {
  const char* env = std::getenv("VFG_FLYHIGH_ADAPTER");
  if (env && *env) return env;
  if (!config.adapterAuto) return "#" + std::to_string(config.adapterIndex + 1);
  return std::string();
}

uint32_t envU32(const char* name, uint32_t fallback) {
  const char* v = std::getenv(name);
  if (!v || !*v) return fallback;
  char* end = nullptr;
  const unsigned long n = std::strtoul(v, &end, 10);
  if (end == v) return fallback;
  return uint32_t(n);
}

inline uint8_t clampByte(float v) {
  if (!(v == v)) return 0;  // NaN
  const float x = v * 255.0f + 0.5f;
  if (x <= 0.0f) return 0;
  if (x >= 255.0f) return 255;
  return uint8_t(x);
}

// One source frame (RGBS float planes or planar YUV) into RGBA8, alpha opaque. HDR transfers are
// not decoded here: the code values go to the 8-bit engine directly (plain transfer = 2), which
// keeps PQ/HLG highlights from being crushed into an 8-bit linear range.
void packFrame(const fg::PlaneView& src, const fg::ColorFormat& format, uint32_t w, uint32_t h,
               uint8_t* dst) {
  const size_t rowBytes = size_t(w) * 4;
  if (!format.isYuv()) {
    for (uint32_t y = 0; y < h; y++) {
      const float* r = reinterpret_cast<const float*>(src.data[0] + ptrdiff_t(y) * src.stride[0]);
      const float* g = reinterpret_cast<const float*>(src.data[1] + ptrdiff_t(y) * src.stride[1]);
      const float* b = reinterpret_cast<const float*>(src.data[2] + ptrdiff_t(y) * src.stride[2]);
      uint8_t* out = dst + size_t(y) * rowBytes;
      for (uint32_t x = 0; x < w; x++) {
        out[0] = clampByte(r[x]);
        out[1] = clampByte(g[x]);
        out[2] = clampByte(b[x]);
        out[3] = 255;
        out += 4;
      }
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
    uint8_t* out = dst + size_t(y) * rowBytes;
    for (uint32_t x = 0; x < w; x++) {
      out[0] = clampByte(r[x]);
      out[1] = clampByte(g[x]);
      out[2] = clampByte(b[x]);
      out[3] = 255;
      out += 4;
    }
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
      for (uint32_t x = 0; x < w; x++) {
        r[x] = in[0] / 255.0f;
        g[x] = in[1] / 255.0f;
        b[x] = in[2] / 255.0f;
        in += 4;
      }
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
      for (uint32_t x = 0; x < w; x++) {
        r[x] = in[0] / 255.0f;
        g[x] = in[1] / 255.0f;
        b[x] = in[2] / 255.0f;
        in += 4;
      }
      rows[count * 3 + 0] = r;
      rows[count * 3 + 1] = g;
      rows[count * 3 + 2] = b;
      count++;
    }
    writer.writeBlock(cy, rows, count);
  }
}

// The handful of C ABI entry points the session calls, resolved from the DLL at run time.
struct Api {
  HMODULE dll = nullptr;
  decltype(&fh_abi_version) abi_version = nullptr;
  decltype(&fh_last_error) last_error = nullptr;
  decltype(&fh_engine_options_init) engine_options_init = nullptr;
  decltype(&fh_engine_create) engine_create = nullptr;
  decltype(&fh_engine_destroy) engine_destroy = nullptr;
  decltype(&fh_engine_info) engine_info = nullptr;
  decltype(&fh_model_load) model_load = nullptr;
  decltype(&fh_model_destroy) model_destroy = nullptr;
  decltype(&fh_model_info) model_info = nullptr;
  decltype(&fh_session_options_init) session_options_init = nullptr;
  decltype(&fh_session_create) session_create = nullptr;
  decltype(&fh_session_destroy) session_destroy = nullptr;
  decltype(&fh_session_add_input) session_add_input = nullptr;
  decltype(&fh_session_add_output) session_add_output = nullptr;
  decltype(&fh_session_write_rgba) session_write_rgba = nullptr;
  decltype(&fh_session_read_rgba) session_read_rgba = nullptr;
  decltype(&fh_session_pair) session_pair = nullptr;
  decltype(&fh_session_mid) session_mid = nullptr;
  decltype(&fh_session_warm_up) session_warm_up = nullptr;  // optional (ABI 1.x)

  template <typename T>
  bool bind(T& fn, const char* name) {
    fn = reinterpret_cast<T>(GetProcAddress(dll, name));
    return fn != nullptr;
  }

  bool load(const std::wstring& proxyDir, std::string& error) {
    const std::wstring candidates[] = {proxyDir + L"\\flyhigh.dll", proxyDir + L"\\lib\\flyhigh.dll",
                                       proxyDir + L"\\bin\\flyhigh.dll"};
    std::string tried;
    for (const auto& path : candidates) {
      if (!fileExists(path)) {
        if (!tried.empty()) tried += "; ";
        tried += wideToUtf8(path);
        continue;
      }
      // LOAD_WITH_ALTERED_SEARCH_PATH puts the DLL's own folder first so dxcompiler.dll beside it
      // is found without touching the process-wide search path.
      dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
      if (dll) break;
      if (!tried.empty()) tried += "; ";
      tried += wideToUtf8(path) + " (LoadLibrary error " + std::to_string(GetLastError()) + ")";
    }
    if (!dll) {
      error = "flyhigh.dll could not be loaded, tried: " + tried;
      return false;
    }
    const char* missing = nullptr;
    if (!bind(abi_version, "fh_abi_version")) missing = "fh_abi_version";
    else if (!bind(last_error, "fh_last_error")) missing = "fh_last_error";
    else if (!bind(engine_options_init, "fh_engine_options_init")) missing = "fh_engine_options_init";
    else if (!bind(engine_create, "fh_engine_create")) missing = "fh_engine_create";
    else if (!bind(engine_destroy, "fh_engine_destroy")) missing = "fh_engine_destroy";
    else if (!bind(engine_info, "fh_engine_info")) missing = "fh_engine_info";
    else if (!bind(model_load, "fh_model_load")) missing = "fh_model_load";
    else if (!bind(model_destroy, "fh_model_destroy")) missing = "fh_model_destroy";
    else if (!bind(model_info, "fh_model_info")) missing = "fh_model_info";
    else if (!bind(session_options_init, "fh_session_options_init")) missing = "fh_session_options_init";
    else if (!bind(session_create, "fh_session_create")) missing = "fh_session_create";
    else if (!bind(session_destroy, "fh_session_destroy")) missing = "fh_session_destroy";
    else if (!bind(session_add_input, "fh_session_add_input")) missing = "fh_session_add_input";
    else if (!bind(session_add_output, "fh_session_add_output")) missing = "fh_session_add_output";
    else if (!bind(session_write_rgba, "fh_session_write_rgba")) missing = "fh_session_write_rgba";
    else if (!bind(session_read_rgba, "fh_session_read_rgba")) missing = "fh_session_read_rgba";
    else if (!bind(session_pair, "fh_session_pair")) missing = "fh_session_pair";
    else if (!bind(session_mid, "fh_session_mid")) missing = "fh_session_mid";
    bind(session_warm_up, "fh_session_warm_up");
    if (missing) {
      error = std::string("flyhigh.dll is missing the entry point ") + missing;
      unload();
      return false;
    }
    return true;
  }

  void unload() {
    if (dll) {
      FreeLibrary(dll);
      dll = nullptr;
    }
  }

  std::string errText(const std::string& what) const {
    const char* msg = last_error ? last_error() : nullptr;
    std::string text = what;
    if (msg && *msg) {
      text += ": ";
      text += msg;
    }
    return text;
  }
};

}  // namespace

struct FlyHighSession::Impl : fg::HostSession {
  Api api;
  FhEngine* engine = nullptr;
  FhModel* model = nullptr;
  FhSession* session = nullptr;
  int inPrev = -1;
  int inCur = -1;
  // CPU-path ring slots; must match fg::kHostSlots (common/cpu_schedule.h). Each slot has its own
  // engine output and host readback buffer so a prefetched mid never overwrites the current frame.
  int outSlots[fg::kHostSlots] = {-1, -1};
  bool slotPending[fg::kHostSlots] = {false, false};
  uint32_t width = 0;
  uint32_t height = 0;
  uint64_t streamCounter = 0;
  std::mutex lock;

  // CPU-path scheduler state (guarded by lock): the shared HostScheduler decides when a pair is
  // prepared, which in-between to prefetch and when to wait.
  fg::HostScheduler scheduler;
  uint32_t hostMfCount = 0;

  std::vector<uint8_t> rgbaPrev;
  std::vector<uint8_t> rgbaCur;
  std::vector<uint8_t> rgbaOut[fg::kHostSlots];

  bool hostPreparePair(const fg::HostRequest& req, int slot, std::string& error) override {
    (void)slot;
    const double u0 = nowMs();
    packFrame(*req.prev, *req.format, width, height, rgbaPrev.data());
    packFrame(*req.cur, *req.format, width, height, rgbaCur.data());
    const size_t frameBytes = size_t(width) * size_t(height) * 4;
    if (api.session_write_rgba(session, uint32_t(inPrev), rgbaPrev.data(), frameBytes) != 0 ||
        api.session_write_rgba(session, uint32_t(inCur), rgbaCur.data(), frameBytes) != 0) {
      error = api.errText("uploading a source frame failed");
      return false;
    }
    const double p0 = nowMs();
    if (api.session_pair(session, uint32_t(inPrev), uint32_t(inCur)) != 0) {
      error = api.errText("pair stage failed");
      return false;
    }
    const double p1 = nowMs();
    hostMfCount = req.mfCount;
    FGLOG_D("vflyhigh", "host prepare: upload=%.2f pair=%.2f", p0 - u0, p1 - p0);
    return true;
  }

  bool hostSubmit(uint32_t mfIndex, int slot, std::string& error) override {
    const float t = float(mfIndex) / float(hostMfCount + 1);
    if (api.session_mid(session, t, uint32_t(outSlots[slot])) != 0) {
      error = api.errText("phase render failed");
      return false;
    }
    slotPending[slot] = true;
    return true;
  }

  bool hostWait(int slot, std::string& error) override {
    if (!slotPending[slot]) return true;  // nothing in flight in this slot
    const double r0 = nowMs();
    const size_t frameBytes = size_t(width) * size_t(height) * 4;
    const int got = api.session_read_rgba(session, uint32_t(outSlots[slot]), rgbaOut[slot].data(), frameBytes);
    if (got < 0) {
      error = api.errText("reading the generated frame back failed");
      return false;
    }
    if (size_t(got) != frameBytes) {
      error = "reading the generated frame back returned " + std::to_string(got) + " bytes, expected " +
              std::to_string(frameBytes);
      return false;
    }
    slotPending[slot] = false;
    FGLOG_D("vflyhigh", "host wait: slot=%d read=%.2f", slot, nowMs() - r0);
    return true;
  }

  bool hostUnpack(const fg::HostRequest& req, int slot, fg::GenerateResult& result,
                  std::string& error) override {
    (void)error;
    const double p0 = nowMs();
    unpackFrame(rgbaOut[slot].data(), *req.format, width, height, *req.sink);
    FGLOG_D("vflyhigh", "host unpack: slot=%d unpack=%.2f", slot, nowMs() - p0);
    result.valid = true;
    return true;
  }

  void hostDrain() override {
    // The ABI has no explicit idle call: reading a pending output slot waits for the GPU, so drain
    // every submitted slot this way and discard its result.
    const size_t frameBytes = size_t(width) * size_t(height) * 4;
    for (int slot = 0; slot < fg::kHostSlots; ++slot) {
      if (!slotPending[slot]) continue;
      if (api.session_read_rgba && session) {
        api.session_read_rgba(session, uint32_t(outSlots[slot]), rgbaOut[slot].data(), frameBytes);
      }
      slotPending[slot] = false;
    }
  }

  // What a filter must agree on to share this session (besides the frame size).
  std::wstring proxyDir;
  std::string adapter;

  bool init(const fg::Config& config, std::string& error) {
    width = config.width;
    height = config.height;
    proxyDir = config.proxyDir;
    adapter = adapterString(config);
    if (width < 64 || height < 64) {
      error = "frame size " + std::to_string(width) + "x" + std::to_string(height) +
              " is below the 64x64 minimum of FlyHigh Engine";
      return false;
    }
    if (!api.load(config.proxyDir, error)) return false;

    uint32_t abiMajor = 0, abiMinor = 0;
    api.abi_version(&abiMajor, &abiMinor);
    // A host built for (M, m) runs on any library (M, m') with m' >= m.
    if (abiMajor != FH_ABI_MAJOR || abiMinor < FH_ABI_MINOR) {
      error = "flyhigh.dll reports ABI " + std::to_string(abiMajor) + "." + std::to_string(abiMinor) +
              ", this plugin needs " + std::to_string(FH_ABI_MAJOR) + "." +
              std::to_string(FH_ABI_MINOR) + " or newer with the same major";
      return false;
    }

    FhEngineOptions eo{};
    if (api.engine_options_init(&eo, sizeof eo) != 0) {
      error = "fh_engine_options_init rejected the option struct size";
      return false;
    }
    eo.backend = 0;  // automatic (Vulkan, then DX12)
    if (!adapter.empty()) eo.adapter = adapter.c_str();
    // Persist autotune results beside the runtime so the second launch does not pay for them again.
    const std::wstring tuneDir = config.proxyDir + L"\\tune_cache";
    CreateDirectoryW(tuneDir.c_str(), nullptr);
    std::string tuneDirUtf8;
    if (fileExists(tuneDir)) {
      tuneDirUtf8 = wideToUtf8(tuneDir);
      eo.tune_cache = tuneDirUtf8.c_str();
    }

    const double t0 = nowMs();
    engine = api.engine_create(&eo);
    if (!engine) {
      error = api.errText("fh_engine_create failed");
      return false;
    }

    std::wstring modelDir;
    if (!findModelDir(config.proxyDir, modelDir, error)) return false;
    const std::string modelDirUtf8 = wideToUtf8(modelDir);
    model = api.model_load(modelDirUtf8.c_str());
    if (!model) {
      error = api.errText("fh_model_load(" + modelDirUtf8 + ") failed");
      return false;
    }

    FhSessionOptions so{};
    if (api.session_options_init(&so, sizeof so, width, height) != 0) {
      error = "fh_session_options_init rejected the option struct size";
      return false;
    }
    // Video defaults, matching the video mode of the upstream Stream: render from source textures
    // with the t-dependent part once per pair, safe structure repair, static protection (HUD and
    // logos), soft visibility blend, no pin and no learned contrail bend. Every value can be
    // overridden with VFG_FLYHIGH_* for tuning without a rebuild.
    so.fast_render = envU32("VFG_FLYHIGH_FAST", 1);
    so.linear_t = so.fast_render ? envU32("VFG_FLYHIGH_LINEAR", 1) : 0;
    so.repair = envU32("VFG_FLYHIGH_REPAIR", 1);
    so.keep_static = envU32("VFG_FLYHIGH_KEEP_STATIC", 1);
    so.blend = envU32("VFG_FLYHIGH_BLEND", 2);
    so.skip_pin = envU32("VFG_FLYHIGH_SKIP_PIN", 1);
    so.contrail = envU32("VFG_FLYHIGH_CONTRAIL", 2);
    so.skip_refine = envU32("VFG_FLYHIGH_SKIP_REFINE", 0);
    so.precise_motion = envU32("VFG_FLYHIGH_PRECISE", 0);
    so.nearest_source = envU32("VFG_FLYHIGH_NEAREST", 0);
    so.static_anchor = envU32("VFG_FLYHIGH_STATIC_ANCHOR", 0);
    so.render = envU32("VFG_FLYHIGH_RENDER", 0);
    so.frame_format = 0;  // rgba8
    so.encoding = 0;      // sRGB code values
    so.factor = 0;        // default

    session = api.session_create(engine, model, &so);
    if (!session) {
      error = api.errText("fh_session_create(" + std::to_string(width) + "x" + std::to_string(height) + ") failed");
      return false;
    }
    inPrev = api.session_add_input(session);
    inCur = api.session_add_input(session);
    if (inPrev < 0 || inCur < 0) {
      error = api.errText("adding the two input slots failed");
      return false;
    }
    for (int i = 0; i < fg::kHostSlots; ++i) {
      outSlots[i] = api.session_add_output(session);
      if (outSlots[i] < 0) {
        error = api.errText("adding the output slots failed");
        return false;
      }
    }
    const size_t frameBytes = size_t(width) * size_t(height) * 4;
    rgbaPrev.resize(frameBytes);
    rgbaCur.resize(frameBytes);
    for (int i = 0; i < fg::kHostSlots; ++i) rgbaOut[i].resize(frameBytes);
    if (so.fast_render != 0 && envU32("VFG_FLYHIGH_WARMUP", 1) != 0 && api.session_warm_up) {
      if (api.session_warm_up(session) != 0) {
        error = api.errText("fh_session_warm_up failed");
        return false;
      }
    }

    if (config.log) {
      char engineInfo[512] = {};
      char modelInfo[512] = {};
      if (api.engine_info(engine, engineInfo, sizeof engineInfo) < 0) engineInfo[0] = 0;
      if (api.model_info(model, modelInfo, sizeof modelInfo) < 0) modelInfo[0] = 0;
      FGLOG_I("vflyhigh",
              "session: abi=%u.%u model=%s engine=%s init_ms=%.1f fast=%u linear=%u repair=%u blend=%u "
              "keep_static=%u skip_pin=%u contrail=%u precise=%u nearest=%u",
              abiMajor, abiMinor, modelDirUtf8.c_str(), engineInfo, nowMs() - t0, so.fast_render,
              so.linear_t, so.repair, so.blend, so.keep_static, so.skip_pin, so.contrail,
              so.precise_motion, so.nearest_source);
      FGLOG_I("vflyhigh", "model info: %s", modelInfo);
    }
    return true;
  }

  void shutdown() {
    if (session) {
      // Retire any prefetched/in-flight pass before the engine session goes away.
      scheduler.reset(*this);
      api.session_destroy(session);
      session = nullptr;
    }
    if (model) {
      api.model_destroy(model);
      model = nullptr;
    }
    if (engine) {
      api.engine_destroy(engine);
      engine = nullptr;
      // Do not FreeLibrary here: wgpu-hal's GL/WGL backend owns a "wgpu-hal WGL Instance Thread"
      // inside flyhigh.dll that outlives fh_engine_destroy(). That thread waits for the drop signal,
      // then destroys its hidden window (DestroyWindow -> wnd_proc -> DefWindowProcA) from module
      // code. Unloading the module first leaves the callback pointing at unmapped code and faults
      // with an execute access violation (0xc0000005 / 0xc000041d at flyhigh!wnd_proc, RVA
      // 0x380b60). Like the ANR Vulkan pack, keep the module loaded for the process lifetime; the
      // OS reclaims it on exit. Api::load() still unloads on an entry-point failure before any
      // engine (and its WGL thread) exists.
    }
    rgbaPrev.clear();
    rgbaCur.clear();
    for (int i = 0; i < fg::kHostSlots; ++i) rgbaOut[i].clear();
  }
};

namespace {

std::mutex g_sessionLock;
FlyHighSession* g_session = nullptr;
int g_refs = 0;

}  // namespace

FlyHighSession::FlyHighSession(Impl* impl) : impl_(impl) {}
FlyHighSession::~FlyHighSession() {
  if (impl_) {
    impl_->shutdown();
    delete impl_;
    impl_ = nullptr;
  }
}

uint32_t FlyHighSession::width() const { return impl_->width; }
uint32_t FlyHighSession::height() const { return impl_->height; }

uint64_t FlyHighSession::newStream() {
  std::lock_guard<std::mutex> guard(impl_->lock);
  // Retire any prefetched pass of the previous stream before handing out a new id.
  impl_->scheduler.reset(*impl_);
  return ++impl_->streamCounter;
}

FlyHighSession* FlyHighSession::acquire(const fg::Config& config, std::string& error) {
  std::lock_guard<std::mutex> guard(g_sessionLock);
  if (g_session) {
    Impl* old = g_session->impl_;
    // One session per process: the frame size, package directory and adapter are fixed when the
    // engine, model and session are built. Camera/transfer settings travel per frame instead.
    const bool same = old->width == config.width && old->height == config.height &&
                      old->proxyDir == config.proxyDir && old->adapter == adapterString(config) &&
                      old->engine != nullptr;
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
  std::unique_ptr<FlyHighSession> session(new FlyHighSession(new Impl()));
  if (!session->impl_->init(config, error)) return nullptr;
  g_session = session.release();
  g_refs = 1;
  return g_session;
}

void FlyHighSession::release(FlyHighSession* session) {
  if (!session) return;
  std::lock_guard<std::mutex> guard(g_sessionLock);
  if (session != g_session) return;
  if (--g_refs > 0) return;
  // Kept for the next filter across a seek, exactly like the FSR4 session; a new stream id makes
  // the pair cache miss on the first frame of the new filter.
  if (!fg::keepSessionAcrossFilters()) {
    g_session = nullptr;
    delete session;
  }
}

bool FlyHighSession::generate(const fg::PlaneView& prev, const fg::PlaneView& cur,
                              const fg::PlaneView* prevMv, const fg::PlaneView* curMv,
                              uint64_t streamId, int64_t pairIndex, uint32_t multiFrameCount,
                              uint32_t multiFrameIndex, const fg::ColorFormat& format,
                              const fg::PlaneSink& out, fg::GenerateResult& result,
                              std::string& error) {
  (void)prevMv;
  (void)curMv;
  Impl& s = *impl_;
  std::lock_guard<std::mutex> guard(s.lock);
  if (!s.session) {
    error = "flyhigh session is not initialised";
    return false;
  }
  // multiFrameCount = 1 is the midpoint, 2 gives thirds, 3 quarters, and so on.
  if (multiFrameCount < 1 || multiFrameIndex < 1 || multiFrameIndex > multiFrameCount ||
      multiFrameCount > 7) {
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
  return s.scheduler.run(s, req, result, error);
}

}  // namespace flyhigh
