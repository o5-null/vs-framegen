// Apex Neural Rendering (ANR) frame generation session.
//
// ANR ships as a replacement nvngx_dlssg.dll: an OptiScaler "custom provider" that exports the
// NGX D3D12 provider surface (Init/Init_Ext, CreateFeature, EvaluateFeature, ReleaseFeature,
// Shutdown, ...) but not the parameter allocator (there is no AllocateParameters or
// GetCapabilityParameters). The NGX contract for such a provider is that the host owns the
// NVSDK_NGX_Parameter object and the provider fills it in through
// NVSDK_NGX_D3D12_PopulateParameters_Impl, so this file supplies its own parameter map and
// calls the provider's exports directly through LoadLibrary/GetProcAddress. Nothing here touches
// _nvngx.dll or nvsdk_ngx_d.lib.
//
// Two things differ from NgxSession and are worth knowing before reading the flow below:
//
//   * There is no version.dll proxy to preload and no dlssg_sm86 install log to read the adapter
//     LUID from, so the DXGI adapter comes straight from the config.
//   * The provider needs its whole pack on disk (kernels, programs, path_table.json,
//     size_table.json, nr_fg.ini) because it resolves every one of those relative to its own
//     module path. nr_fg.ini's "path" key is forced to a D3D12 backend: "auto" picks
//     vulkan-coopmat on NVIDIA, and the Vulkan path wants the game's queue and DXGI-mirrored
//     textures, which an offline host does not have.
//
// The pixel IO and the constant depth/motion inputs match NgxSession; those helpers come from
// fg_io.h. The evaluation differs in shape: one evaluate per pair, with the frame after the pair
// pushed in, because the pack answers an evaluate with the transition it has already seen complete.
// That is also why frame_gen hands over a pair one frame ahead (kFeedAhead in frame_gen.cpp) and
// why the engine caps itself at 2x (fg_types.h, engineMaxMulti).

#include "anr_session.h"
#include "fg_log.h"

#include "d3d12_ctx.h"
#include "fg_io.h"
#include "nvof_motion.h"

#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssg.h>
#include <nvsdk_ngx_helpers_dlssg_d3d.h>
#include <nvsdk_ngx_params.h>

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>

namespace anr {

// The D3D12 device/queue helper and its timing struct live in vdlssg; they are shared with the NGX
// engines exactly as they are (same resource formats), so the session only needs them in scope.
using vdlssg::Gpu;
using vdlssg::GpuTimings;

namespace {

using Microsoft::WRL::ComPtr;

// Same application id the DLSS-G session reports; the provider does not key anything on it, but
// keeping one id makes the two plugins look like the same title to any log reader.
constexpr unsigned long long kAnrProjectId = 102100511;

// The D3D12 backends ANR implements are packed, dp4a and linalg. "packed" is the portable choice
// (no cooperative-matrix requirement, works on everything from Turing up).
constexpr const char* kDefaultAnrPath = "d3d12-packed";

bool g_logEnabled = false;

// Session-scoped diagnostics; Config::log is the gate. The line goes through fg_log.h so the
// sink and shape match every other module, and the text keeps its "<subject>: key=value" form.
void logLine(const char* format, ...) {
  if (!g_logEnabled) {
    return;
  }
  char buffer[1024];
  va_list args;
  va_start(args, format);
  std::vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);
  fglog::writeLine(fglog::Level::Info, "vanr", buffer);
}

std::string narrow(const wchar_t* text) {
  if (text == nullptr) {
    return {};
  }
  const int size = ::WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
  if (size <= 1) {
    return {};
  }
  std::string out(static_cast<size_t>(size - 1), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), size, nullptr, nullptr);
  return out;
}

bool equalsIgnoreCase(const std::string& a, const char* b) {
  return _stricmp(a.c_str(), b) == 0;
}

std::string trim(const std::string& value) {
  size_t begin = 0;
  while (begin < value.size() && (value[begin] == ' ' || value[begin] == '\t' || value[begin] == '\r')) {
    ++begin;
  }
  size_t end = value.size();
  while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t' || value[end - 1] == '\r')) {
    --end;
  }
  return value.substr(begin, end - begin);
}

// ---------------------------------------------------------------------------------------------
// NVSDK_NGX_Parameter
//
// The provider reads its inputs back out of this object, so the vtable order has to match
// nvsdk_ngx_params.h exactly (eight Set, eight Get, Reset). Values are stored with their type
// and handed back converted when both sides are numeric: the stock NGX runtime is strict about
// types, but a host that owns the object can afford to be forgiving, and providers in the wild do
// query e.g. "Width" as int after the helper set it as unsigned.
// ---------------------------------------------------------------------------------------------

struct AnrValue {
  enum class Type { None, U64, Integer, Float, Double, Resource11, Resource12, Pointer };

  Type type = Type::None;
  unsigned long long bits = 0;
  double number = 0.0;
  void* pointer = nullptr;
};

class AnrParameter final : public NVSDK_NGX_Parameter {
 public:
  void Set(const char* name, unsigned long long value) override { storeU64(name, value); }
  void Set(const char* name, float value) override { storeFloat(name, value); }
  void Set(const char* name, double value) override { storeDouble(name, value); }
  void Set(const char* name, unsigned int value) override { storeU64(name, value); }
  void Set(const char* name, int value) override { storeU64(name, static_cast<unsigned long long>(value)); }
  void Set(const char* name, ID3D11Resource* value) override {
    storePointer(name, value, AnrValue::Type::Resource11);
  }
  void Set(const char* name, ID3D12Resource* value) override {
    storePointer(name, value, AnrValue::Type::Resource12);
  }
  void Set(const char* name, void* value) override { storePointer(name, value, AnrValue::Type::Pointer); }

  NVSDK_NGX_Result Get(const char* name, unsigned long long* out) const override {
    AnrValue value;
    if (!lookup(name, out != nullptr, value)) {
      return NVSDK_NGX_Result_FAIL_InvalidParameter;
    }
    *out = integral(value);
    return NVSDK_NGX_Result_Success;
  }

  NVSDK_NGX_Result Get(const char* name, float* out) const override {
    AnrValue value;
    if (!lookup(name, out != nullptr, value)) {
      return NVSDK_NGX_Result_FAIL_InvalidParameter;
    }
    *out = static_cast<float>(real(value));
    return NVSDK_NGX_Result_Success;
  }

  NVSDK_NGX_Result Get(const char* name, double* out) const override {
    AnrValue value;
    if (!lookup(name, out != nullptr, value)) {
      return NVSDK_NGX_Result_FAIL_InvalidParameter;
    }
    *out = real(value);
    return NVSDK_NGX_Result_Success;
  }

  NVSDK_NGX_Result Get(const char* name, unsigned int* out) const override {
    AnrValue value;
    if (!lookup(name, out != nullptr, value)) {
      return NVSDK_NGX_Result_FAIL_InvalidParameter;
    }
    *out = static_cast<unsigned int>(integral(value));
    return NVSDK_NGX_Result_Success;
  }

  NVSDK_NGX_Result Get(const char* name, int* out) const override {
    AnrValue value;
    if (!lookup(name, out != nullptr, value)) {
      return NVSDK_NGX_Result_FAIL_InvalidParameter;
    }
    *out = static_cast<int>(static_cast<long long>(integral(value)));
    return NVSDK_NGX_Result_Success;
  }

  NVSDK_NGX_Result Get(const char* name, ID3D11Resource** out) const override {
    AnrValue value;
    if (!lookup(name, out != nullptr, value)) {
      return NVSDK_NGX_Result_FAIL_InvalidParameter;
    }
    *out = static_cast<ID3D11Resource*>(value.pointer);
    return NVSDK_NGX_Result_Success;
  }

  NVSDK_NGX_Result Get(const char* name, ID3D12Resource** out) const override {
    AnrValue value;
    if (!lookup(name, out != nullptr, value)) {
      return NVSDK_NGX_Result_FAIL_InvalidParameter;
    }
    *out = static_cast<ID3D12Resource*>(value.pointer);
    return NVSDK_NGX_Result_Success;
  }

  NVSDK_NGX_Result Get(const char* name, void** out) const override {
    AnrValue value;
    if (!lookup(name, out != nullptr, value)) {
      return NVSDK_NGX_Result_FAIL_InvalidParameter;
    }
    *out = value.pointer;
    return NVSDK_NGX_Result_Success;
  }

  void Reset() override { values_.clear(); }

  // Convenience wrappers for our own reads; they are not part of the NGX interface.
  bool has(const char* name) const { return name != nullptr && values_.count(name) != 0; }

 private:
  void storeU64(const char* name, unsigned long long value) {
    if (name == nullptr) {
      return;
    }
    AnrValue& slot = values_[name];
    slot.type = AnrValue::Type::U64;
    slot.bits = value;
    slot.number = static_cast<double>(value);
    slot.pointer = nullptr;
  }

  void storeFloat(const char* name, float value) {
    if (name == nullptr) {
      return;
    }
    AnrValue& slot = values_[name];
    slot.type = AnrValue::Type::Float;
    slot.number = value;
    slot.pointer = nullptr;
  }

  void storeDouble(const char* name, double value) {
    if (name == nullptr) {
      return;
    }
    AnrValue& slot = values_[name];
    slot.type = AnrValue::Type::Double;
    slot.number = value;
    slot.pointer = nullptr;
  }

  void storePointer(const char* name, void* value, AnrValue::Type type) {
    if (name == nullptr) {
      return;
    }
    AnrValue& slot = values_[name];
    slot.type = type;
    slot.pointer = value;
  }

  // A Get is refused only when the key is absent or the caller's pointer is null; the value then
  // converts to whatever kind was asked for (see integral/real/pointer below).
  bool lookup(const char* name, bool outputValid, AnrValue& out) const {
    if (name == nullptr || !outputValid) {
      return false;
    }
    const auto found = values_.find(name);
    if (found == values_.end() || found->second.type == AnrValue::Type::None) {
      return false;
    }
    out = found->second;
    return true;
  }

  static unsigned long long integral(const AnrValue& value) {
    switch (value.type) {
      case AnrValue::Type::U64:
        return value.bits;
      case AnrValue::Type::Float:
      case AnrValue::Type::Double:
        return static_cast<unsigned long long>(value.number < 0.0 ? 0.0 : value.number + 0.5);
      default:
        return 0;
    }
  }

  static double real(const AnrValue& value) {
    switch (value.type) {
      case AnrValue::Type::U64:
        return static_cast<double>(value.bits);
      case AnrValue::Type::Float:
      case AnrValue::Type::Double:
        return value.number;
      default:
        return 0.0;
    }
  }

  mutable std::map<std::string, AnrValue> values_;
};

// ---------------------------------------------------------------------------------------------
// Provider exports
//
// A provider only has to expose the D3D12 half of the NGX interface; the parameter allocator is
// not part of it, because the host owns that object. The signatures below are the ones in
// nvsdk_ngx.h with the NVSDK_NGX_ prefix, resolved at runtime.
// ---------------------------------------------------------------------------------------------

using PfnInit = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D12Device*,
                                              const NVSDK_NGX_FeatureCommonInfo*,
                                              NVSDK_NGX_Version);
using PfnInitExt = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D12Device*,
                                                 NVSDK_NGX_Version, const NVSDK_NGX_Parameter*);
// Declared by the provider but not by the shipped SDK headers: it is the hook through which a
// provider reports its capabilities (MultiFrameCountMax, FrameGeneration.Available, scratch size)
// into the host's parameter object.
using PfnPopulateParameters = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
using PfnCreateFeature = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature,
                                                       const NVSDK_NGX_Parameter*,
                                                       NVSDK_NGX_Handle**);
// The pack exports EvaluateFeature (the reference-callback variant), not EvaluateFeature_C. Both
// take the handle as const and differ only in how the progress callback reports cancellation.
using PfnEvaluateFeature = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*,
                                                         const NVSDK_NGX_Handle*,
                                                         const NVSDK_NGX_Parameter*,
                                                         PFN_NVSDK_NGX_ProgressCallback);
using PfnReleaseFeature = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
using PfnShutdown1 = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12Device*);

struct AnrProvider {
  HMODULE module = nullptr;
  PfnInit init = nullptr;
  PfnInitExt initExt = nullptr;
  PfnPopulateParameters populateParameters = nullptr;
  PfnCreateFeature createFeature = nullptr;
  PfnEvaluateFeature evaluateFeature = nullptr;
  PfnReleaseFeature releaseFeature = nullptr;
  PfnShutdown1 shutdown1 = nullptr;

  bool resolve(std::string& error) {
    if (module == nullptr) {
      error = "vanr: the ANR provider module is not loaded";
      return false;
    }
    bool ok = true;
    const auto get = [&](const char* name, auto& slot) {
      slot = reinterpret_cast<std::decay_t<decltype(slot)>>(::GetProcAddress(module, name));
      if (slot == nullptr) {
        if (ok) {
          error = std::string("vanr: the ANR provider does not export ") + name;
        }
        ok = false;
      }
    };
    get("NVSDK_NGX_D3D12_Init", init);
    get("NVSDK_NGX_D3D12_Init_Ext", initExt);
    get("NVSDK_NGX_D3D12_PopulateParameters_Impl", populateParameters);
    get("NVSDK_NGX_D3D12_CreateFeature", createFeature);
    get("NVSDK_NGX_D3D12_EvaluateFeature", evaluateFeature);
    get("NVSDK_NGX_D3D12_ReleaseFeature", releaseFeature);
    get("NVSDK_NGX_D3D12_Shutdown1", shutdown1);
    // Init and Init_Ext are alternatives: a provider may export only one of them.
    if (init == nullptr && initExt == nullptr) {
      if (ok) {
        error = "vanr: the ANR provider exports neither D3D12_Init nor D3D12_Init_Ext";
      }
      ok = false;
    }
    return ok;
  }
};

std::string describe(const char* stage, NVSDK_NGX_Result code) {
  char buffer[256];
  std::snprintf(buffer, sizeof(buffer), "%s failed (NGX 0x%08x)", stage,
                static_cast<unsigned int>(code));
  return buffer;
}

// The nvngx_dlssg.dll inside the pack. Two layouts are accepted: the addon folder as shipped
// ("Apex Neural Rendering FG\dlssg\nvngx_dlssg.dll") and a bare provider dropped straight into the
// proxy directory.
std::wstring findProvider(const std::wstring& proxyDir) {
  const std::wstring nested = proxyDir + L"\\Apex Neural Rendering FG\\dlssg\\nvngx_dlssg.dll";
  if (::GetFileAttributesW(nested.c_str()) != INVALID_FILE_ATTRIBUTES) {
    return nested;
  }
  const std::wstring flat = proxyDir + L"\\nvngx_dlssg.dll";
  if (::GetFileAttributesW(flat.c_str()) != INVALID_FILE_ATTRIBUTES) {
    return flat;
  }
  return {};
}

// nr_fg.ini's "path" key picks the execution backend. "auto" resolves to vulkan-coopmat on NVIDIA,
// and the Vulkan backend drives its own Vulkan device against the game's queue and DXGI-mirrored
// textures - none of which exists in an offline host. Rewrite the key to a D3D12 backend in place,
// leaving any other setting alone.
bool forceD3d12Path(const std::wstring& iniPath, std::string& error) {
  if (::GetFileAttributesW(iniPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
    return true;  // no ini: the provider falls back to its built-in default
  }
  std::ifstream in(iniPath);
  if (!in) {
    error = "vanr: cannot read " + narrow(iniPath.c_str());
    return false;
  }
  std::vector<std::string> lines;
  std::string line;
  bool found = false;
  bool alreadyD3d12 = false;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    const std::string trimmed = trim(line);
    if (!trimmed.empty() && trimmed[0] != '#' && trimmed[0] != ';') {
      const size_t equals = trimmed.find('=');
      if (equals != std::string::npos && equalsIgnoreCase(trim(trimmed.substr(0, equals)), "path")) {
        const std::string value = trim(trimmed.substr(equals + 1));
        found = true;
        if (value.rfind("d3d12-", 0) == 0) {
          alreadyD3d12 = true;
          lines.push_back(line);
          continue;
        }
        lines.push_back(std::string("path = ") + kDefaultAnrPath);
        continue;
      }
    }
    lines.push_back(line);
  }
  in.close();
  if (alreadyD3d12) {
    return true;
  }
  if (!found) {
    lines.push_back(std::string("path = ") + kDefaultAnrPath);
  }
  std::ofstream out(iniPath, std::ios::trunc);
  if (!out) {
    error = "vanr: cannot write " + narrow(iniPath.c_str());
    return false;
  }
  for (const std::string& entry : lines) {
    out << entry << "\n";
  }
  return static_cast<bool>(out);
}

// The provider resolves kernels, programs, path_table.json and size_table.json relative to its own
// module path, so the ini lives next to the DLL - and one level up in the addon layout.
void rewriteAnrPath(const std::wstring& dllPath, std::string& error) {
  std::wstring dir = dllPath;
  const size_t slash = dir.find_last_of(L"\\/");
  if (slash == std::wstring::npos) {
    return;
  }
  dir.resize(slash);
  std::string ignored;
  forceD3d12Path(dir + L"\\nr_fg.ini", ignored);
  // Also cover "<pack>\dlssg\nr_fg.ini" when the provider sits in a nested folder.
  const size_t parentSlash = dir.find_last_of(L"\\/");
  if (parentSlash != std::wstring::npos) {
    forceD3d12Path(dir.substr(0, parentSlash) + L"\\nr_fg.ini", ignored);
  }
  if (!ignored.empty()) {
    logLine("%s", ignored.c_str());
    error = ignored;
  }
}

bool pickAdapter(int index, ComPtr<IDXGIAdapter1>& adapter, std::string& error) {
  ComPtr<IDXGIFactory2> factory;
  HRESULT hr = ::CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
  if (FAILED(hr)) {
    error = "vanr: CreateDXGIFactory2 failed";
    return false;
  }
  hr = factory->EnumAdapters1(static_cast<UINT>(index), &adapter);
  if (FAILED(hr) || adapter == nullptr) {
    char buffer[128];
    std::snprintf(buffer, sizeof(buffer), "vanr: no DXGI adapter with index %d", index);
    error = buffer;
    return false;
  }
  return true;
}

// The DLSS-G evaluation helper inline in nvsdk_ngx_helpers_dlssg_d3d.h calls the global
// NVSDK_NGX_Parameter_SetX functions, which only exist in _nvngx.dll. This is the same sequence
// written against our own parameter object.
NVSDK_NGX_Result evaluateDlssg(AnrParameter& params, const AnrProvider& provider,
                               ID3D12GraphicsCommandList* list, NVSDK_NGX_Handle* handle,
                               const NVSDK_NGX_D3D12_DLSSG_Eval_Params& eval,
                               NVSDK_NGX_DLSSG_Opt_Eval_Params& opt) {
  params.Set(NVSDK_NGX_DLSSG_Parameter_Backbuffer, eval.pBackbuffer);
  params.Set(NVSDK_NGX_DLSSG_Parameter_MVecs, eval.pMVecs);
  params.Set(NVSDK_NGX_DLSSG_Parameter_Depth, eval.pDepth);
  params.Set(NVSDK_NGX_DLSSG_Parameter_HUDLess, eval.pHudless);
  params.Set(NVSDK_NGX_DLSSG_Parameter_UI, eval.pUI);
  params.Set(NVSDK_NGX_DLSSG_Parameter_UIAlpha, eval.pUIAlpha);
  params.Set(NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField, eval.pBidirectionalDistortionField);
  params.Set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolated, eval.pOutputInterpFrame);
  params.Set(NVSDK_NGX_DLSSG_Parameter_OutputReal, eval.pOutputRealFrame);
  params.Set(NVSDK_NGX_DLSSG_Parameter_OutputDisableInterpolation, eval.pOutputDisableInterpolation);

  params.Set(NVSDK_NGX_DLSSG_Parameter_MultiFrameCount, opt.multiFrameCount);
  params.Set(NVSDK_NGX_DLSSG_Parameter_MultiFrameIndex, opt.multiFrameIndex);

  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraViewToClip, static_cast<void*>(&opt.cameraViewToClip[0][0]));
  params.Set(NVSDK_NGX_DLSSG_Parameter_ClipToCameraView, static_cast<void*>(&opt.clipToCameraView[0][0]));
  params.Set(NVSDK_NGX_DLSSG_Parameter_ClipToLensClip, static_cast<void*>(&opt.clipToLensClip[0][0]));
  params.Set(NVSDK_NGX_DLSSG_Parameter_ClipToPrevClip, static_cast<void*>(&opt.clipToPrevClip[0][0]));
  params.Set(NVSDK_NGX_DLSSG_Parameter_PrevClipToClip, static_cast<void*>(&opt.prevClipToClip[0][0]));

  params.Set(NVSDK_NGX_DLSSG_Parameter_JitterOffsetX, opt.jitterOffset[0]);
  params.Set(NVSDK_NGX_DLSSG_Parameter_JitterOffsetY, opt.jitterOffset[1]);
  params.Set(NVSDK_NGX_DLSSG_Parameter_MvecScaleX, opt.mvecScale[0]);
  params.Set(NVSDK_NGX_DLSSG_Parameter_MvecScaleY, opt.mvecScale[1]);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraPinholeOffsetX, opt.cameraPinholeOffset[0]);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraPinholeOffsetY, opt.cameraPinholeOffset[1]);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraPosX, opt.cameraPos[0]);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraPosY, opt.cameraPos[1]);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraPosZ, opt.cameraPos[2]);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraUpX, opt.cameraUp[0]);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraUpY, opt.cameraUp[1]);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraUpZ, opt.cameraUp[2]);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraRightX, opt.cameraRight[0]);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraRightY, opt.cameraRight[1]);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraRightZ, opt.cameraRight[2]);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraFwdX, opt.cameraFwd[0]);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraFwdY, opt.cameraFwd[1]);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraFwdZ, opt.cameraFwd[2]);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraNear, opt.cameraNear);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraFar, opt.cameraFar);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraFOV, opt.cameraFOV);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraAspectRatio, opt.cameraAspectRatio);

  const auto ui = [&params](const char* key, bool value) {
    params.Set(key, static_cast<unsigned int>(value ? 1u : 0u));
  };
  ui(NVSDK_NGX_DLSSG_Parameter_ColorBuffersHDR, opt.colorBuffersHDR);
  ui(NVSDK_NGX_DLSSG_Parameter_DepthInverted, opt.depthInverted);
  ui(NVSDK_NGX_DLSSG_Parameter_CameraMotionIncluded, opt.cameraMotionIncluded);
  ui(NVSDK_NGX_DLSSG_Parameter_Reset, opt.reset);
  ui(NVSDK_NGX_DLSSG_Parameter_AutomodeOverrideReset, opt.automodeOverrideReset);
  ui(NVSDK_NGX_DLSSG_Parameter_NotRenderingGameFrames, opt.notRenderingGameFrames);
  ui(NVSDK_NGX_DLSSG_Parameter_OrthoProjection, opt.orthoProjection);
  params.Set(NVSDK_NGX_DLSSG_Parameter_MvecInvalidValue, opt.motionVectorsInvalidValue);
  ui(NVSDK_NGX_DLSSG_Parameter_MvecDilated, opt.motionVectorsDilated);
  ui(NVSDK_NGX_DLSSG_Parameter_MenuDetectionEnabled, opt.menuDetectionEnabled);

  const auto rect = [&params](const char* baseX, const char* baseY, const char* width,
                              const char* height, const NVSDK_NGX_Coordinates& base,
                              const NVSDK_NGX_Dimensions& size) {
    params.Set(baseX, base.X);
    params.Set(baseY, base.Y);
    params.Set(width, size.Width);
    params.Set(height, size.Height);
  };
  rect(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectBaseX, NVSDK_NGX_DLSSG_Parameter_MVecsSubrectBaseY,
       NVSDK_NGX_DLSSG_Parameter_MVecsSubrectWidth, NVSDK_NGX_DLSSG_Parameter_MVecsSubrectHeight,
       opt.mvecsSubrectBase, opt.mvecsSubrectSize);
  rect(NVSDK_NGX_DLSSG_Parameter_DepthSubrectBaseX, NVSDK_NGX_DLSSG_Parameter_DepthSubrectBaseY,
       NVSDK_NGX_DLSSG_Parameter_DepthSubrectWidth, NVSDK_NGX_DLSSG_Parameter_DepthSubrectHeight,
       opt.depthSubrectBase, opt.depthSubrectSize);
  rect(NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectBaseX, NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectBaseY,
       NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectWidth, NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectHeight,
       opt.hudLessSubrectBase, opt.hudLessSubrectSize);
  rect(NVSDK_NGX_DLSSG_Parameter_UISubrectBaseX, NVSDK_NGX_DLSSG_Parameter_UISubrectBaseY,
       NVSDK_NGX_DLSSG_Parameter_UISubrectWidth, NVSDK_NGX_DLSSG_Parameter_UISubrectHeight,
       opt.uiSubrectBase, opt.uiSubrectSize);
  rect(NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectBaseX, NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectBaseY,
       NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectWidth, NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectHeight,
       opt.uiAlphaSubrectBase, opt.uiAlphaSubrectSize);
  rect(NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectBaseX,
       NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectBaseY,
       NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectWidth,
       NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectHeight,
       opt.bidirectionalDistFieldSubrectBase, opt.bidirectionalDistFieldSubrectSize);
  params.Set(NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField_LowPrecision_IsLowPrecision,
             opt.bidirectionalDistFieldPrecisionInfo.IsLowPrecision);
  params.Set(NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField_LowPrecision_Bias,
             opt.bidirectionalDistFieldPrecisionInfo.Bias);
  params.Set(NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField_LowPrecision_Scale,
             opt.bidirectionalDistFieldPrecisionInfo.Scale);
  params.Set(NVSDK_NGX_DLSSG_Parameter_MinRelativeLinearDepthObjectSeparation,
             opt.minRelativeLinearDepthObjectSeparation);

  rect(NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectBaseX,
       NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectBaseY,
       NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectWidth,
       NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectHeight, opt.backbufferSubrectBase,
       opt.backbufferSubrectSize);
  rect(NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectBaseX,
       NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectBaseY,
       NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectWidth,
       NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectHeight, opt.outputInterpSubrectBase,
       opt.outputInterpSubrectSize);
  rect(NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectBaseX,
       NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectBaseY,
       NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectWidth,
       NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectHeight, opt.outputRealSubrectBase,
       opt.outputRealSubrectSize);

  return provider.evaluateFeature(list, handle, &params, nullptr);
}

// Process-wide session, one frame size and engine per process (same rule as NgxSession: the
// provider initialises NGX once and keeps its device).
std::mutex g_lock;
AnrSession* g_session = nullptr;
int g_refCount = 0;

double nowMs() {
  static const double frequency = [] {
    LARGE_INTEGER value{};
    ::QueryPerformanceFrequency(&value);
    return value.QuadPart > 0 ? static_cast<double>(value.QuadPart) / 1000.0 : 1.0;
  }();
  LARGE_INTEGER counter{};
  ::QueryPerformanceCounter(&counter);
  return static_cast<double>(counter.QuadPart) / frequency;
}

}  // namespace

struct AnrSession::Impl {
  std::unique_ptr<Gpu> gpu;
  AnrProvider provider;
  std::unique_ptr<AnrParameter> params;
  NVSDK_NGX_Handle* feature = nullptr;
  // 光流前端（见 estimateMotion）。宿主不传 mv 时，ANR 没有任何运动输入，插出来的中点就是两帧的
  // 交叉淡化；这份驱动端的 dense flow 是唯一能让 pack 做运动补偿、而不用拖进一个 RIFE 级网络的
  // 办法。声明在 gpu 之后，析构先于它，NVOF 注册的资源不会活过设备。
  std::unique_ptr<vdlssg::NvOfMotion> nvof;
  bool nvofPrevValid = false;   // nvof->luma(0) holds the previously pushed frame
  bool nvofLumaPending = false; // nvof->luma(1) holds a frame not yet rolled into luma(0)
  bool nvofDisabled = false;    // a driver call failed; stay on the zero field for this session
  // 零场连续出现的组数；超过阈值后强制重试一次测流（首帧、跳组之后的恢复）。
  uint32_t nvofFails = 0;
  bool nvofArmed = false;
  // [diag] 记录 estimateMotion 成功播种时的 stream 编号（临时）。

  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t motionWidth = 0;
  uint32_t motionHeight = 0;
  // 宿主 mv 裁剪里没给 t+1 那一帧的场时，估算器无法用两帧真值测流，改用全零场：引擎会把整段
  // 运动归为静止，比拿一张错误的场去推要好。
  bool zeroMotion = false;
  fg::ColorFormat format;
  unsigned long long frameId = 0;
  // BackbufferFrameID of the real frame currently in the colour texture. It stays put across the
  // intermediate slots of one pair and advances once per pair, when a new frame is uploaded.
  unsigned long long pushFrameId = 0;

  double passGpuEvalMs = 0.0;
  double passGpuTotalMs = 0.0;
  double passCopyMs = 0.0;

  int64_t lastPairIndex = -1;
  bool lastPairValid = false;
  int64_t seededPairIndex = -1;
  bool pairSeeded = false;
  uint64_t cacheStreamId = 0;
  uint64_t nextStreamId = 0;

  uint32_t multiFrameCountMax = 1;
  int camera = 0;
  float affinePrev[6] = {0, 0, 0, 0, 0, 0};
  float affineCur[6] = {0, 0, 0, 0, 0, 0};

  // Official-shape batch: one pair's `count` generated frames, decoded once and reused by every
  // slot of that pair. A new pair (newFrame) runs `count` EvaluateFeature calls in a single command
  // list, each into its own output UAV, then one submit and one segmented readback. `fg_filter`
  // still calls generate() once per output slot; the later slots hit this cache instead of evaluating
  // again, which is what keeps the pack's multi-frame state machine in the shape its host expects.
  struct BatchCache {
    bool valid = false;
    int64_t pairIndex = -1;
    uint64_t streamId = 0;
    uint32_t count = 0;
    uint32_t stride = 0;
    std::vector<uint8_t> bytes;  // count * stride, copied once out of the mapped readback
    double evalMs = 0.0, gpuMs = 0.0, copyMs = 0.0;  // timings of the one batch submit
  } batch;
  // The pack needs two real frames of history before it can interpolate. An evaluate answers with
  // the interpolation of the two frames pushed before it, so the first two pushes of a stream have
  // nothing to answer and leave the output target untouched; the host holds the real frame there.
  uint32_t pushedFrames = 0;
  bool initialized = false;

  bool init(const Config& config, std::string& error);
  void shutdown();
  bool nvofReady() const { return nvof != nullptr && !nvofDisabled; }
  // 把当前帧的亮度写进 NVOF 的输入槽，并与上一帧测一次 flow；结果直接落在 motion 上传缓冲里，
  // 下一次 recordPreEvaluate(copyMotion=true) 会把它复制进引擎的 motion 纹理。首帧/失败时写零场。
  // 打开的命令列表由这里自己 begin/end，调用方只需在 fgUploadColor 之后调用。
  // fresh 非空时写“本组真的量出了一份流”；首帧、跳组、失败都会写 false。
  bool estimateMotion(std::string& error, bool manualField = false, bool* fresh = nullptr);
  bool runPass(bool reset, bool copyColor, bool copyMotion, uint32_t multiFrameCount,
               uint32_t multiFrameIndex, const float* cameraAffine, std::string& error);
  // Official multi-frame shape: `count` evaluates in one command list, each into its own output UAV,
  // one submit, then copy all segments into `batch`. `color`/`motion` must already be uploaded.
  bool runPassBatch(bool reset, bool copyColor, bool copyMotion, uint32_t count,
                    const float* cameraAffine, std::string& error);
};

AnrSession::AnrSession() : impl_(std::make_unique<Impl>()) {}

bool AnrSession::Impl::init(const Config& config, std::string& error) {
  g_logEnabled = config.log;

  const std::wstring providerPath = findProvider(config.proxyDir);
  if (providerPath.empty()) {
    error = "vanr: no Apex Neural Rendering provider under " + narrow(config.proxyDir.c_str()) +
            " (expected \"Apex Neural Rendering FG\\dlssg\\nvngx_dlssg.dll\")";
    return false;
  }

  std::string pathError;
  rewriteAnrPath(providerPath, pathError);
  logLine("provider %s", narrow(providerPath.c_str()).c_str());

  provider.module = ::LoadLibraryW(providerPath.c_str());
  if (provider.module == nullptr) {
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), " (error %lu)", ::GetLastError());
    error = "vanr: cannot load " + narrow(providerPath.c_str()) + buffer;
    return false;
  }
  if (!provider.resolve(error)) {
    return false;
  }

  ComPtr<IDXGIAdapter1> adapter;
  if (!pickAdapter(config.adapterIndex, adapter, error)) {
    return false;
  }

  width = config.width;
  height = config.height;
  motionWidth = config.motionWidth != 0 ? config.motionWidth : config.width;
  motionHeight = config.motionHeight != 0 ? config.motionHeight : config.height;
  format = config.format;
  camera = config.camera;

  gpu = std::make_unique<Gpu>();
  if (!gpu->init(adapter.Get(), width, height, motionWidth, motionHeight,
                 vdlssg::fgColorFormatFor(fg::Engine::Anr), error)) {
    return false;
  }
  gpu->setProfiling(true);

  // 光流前端默认打开：宿主不传 mv 时这是 ANR 唯一的运动来源（VDLSSG_ANR_NVOF=0 可关掉，
  // VDLSSG_ANR_NVOF_GRID 可选 1/2/4，默认 4——本机 1600x900 平移实测 grid 4/2/1 的中点
  // PSNR 为 53.1 / 52.1 / 51.6 dB，4x4 块最干净也最便宜）。
  const char* nvofEnv = std::getenv("VDLSSG_ANR_NVOF");
  const bool wantNvof = !(nvofEnv != nullptr && std::string(nvofEnv) == "0");
  if (wantNvof) {
    std::string nvError;
    if (!gpu->enableLumaFromColor(nvError)) {
      logLine("NVOF disabled: %s", nvError.c_str());
    } else {
      uint32_t grid = 4;
      if (const char* gridEnv = std::getenv("VDLSSG_ANR_NVOF_GRID")) {
        const int parsed = std::atoi(gridEnv);
        if (parsed == 1 || parsed == 2 || parsed == 4) grid = static_cast<uint32_t>(parsed);
      }
      auto nv = std::make_unique<vdlssg::NvOfMotion>();
      if (!nv->init(gpu->device(), width, height, grid, nullptr, nvError)) {
        logLine("NVOF disabled: %s", nvError.c_str());
      } else {
        nvof = std::move(nv);
        logLine("NVOF enabled (grid %u)", grid);
      }
    }
  }

  if (format.isYuv()) {
    fg::ColorFormat packed = format;
    packed.bits = (config.force8Bit || format.bits <= 8) ? 8 : 10;
    if (!gpu->enableYuv420(packed, error)) {
      return false;
    }
  }

  if (!vdlssg::fgFillConstantInputs(*gpu, width, height, error)) {
    return false;
  }

  params = std::make_unique<AnrParameter>();

  wchar_t tempPath[MAX_PATH] = {};
  ::GetTempPathW(MAX_PATH, tempPath);

  NVSDK_NGX_Result result = NVSDK_NGX_Result_FAIL_NotInitialized;
  if (provider.initExt != nullptr) {
    result = provider.initExt(kAnrProjectId, tempPath, gpu->device(), NVSDK_NGX_Version_API, params.get());
  } else {
    result = provider.init(kAnrProjectId, tempPath, gpu->device(), nullptr, NVSDK_NGX_Version_API);
  }
  if (NVSDK_NGX_FAILED(result)) {
    error = describe("Init", result);
    return false;
  }

  if (provider.populateParameters != nullptr) {
    const NVSDK_NGX_Result populated = provider.populateParameters(params.get());
    if (NVSDK_NGX_FAILED(populated)) {
      logLine("%s", describe("PopulateParameters", populated).c_str());
    }
  }

  int maxInterp = 0;
  if (params->Get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &maxInterp) ==
          NVSDK_NGX_Result_Success &&
      maxInterp > 0) {
    multiFrameCountMax = static_cast<uint32_t>(maxInterp);
  } else {
    multiFrameCountMax = 1;
  }
  logLine("MultiFrameCountMax = %u", multiFrameCountMax);

  const uint32_t colorFormat = static_cast<uint32_t>(vdlssg::fgColorFormatFor(fg::Engine::Anr));
  params->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
  params->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
  params->Set(NVSDK_NGX_Parameter_Width, static_cast<unsigned int>(width));
  params->Set(NVSDK_NGX_Parameter_Height, static_cast<unsigned int>(height));
  params->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFormat, colorFormat);
  params->Set(NVSDK_NGX_DLSSG_Parameter_InternalWidth, static_cast<unsigned int>(width));
  params->Set(NVSDK_NGX_DLSSG_Parameter_InternalHeight, static_cast<unsigned int>(height));
  params->Set(NVSDK_NGX_DLSSG_Parameter_DynamicResolution, 0u);

  if (!gpu->begin(error)) {
    return false;
  }
  result = provider.createFeature(gpu->list(), NVSDK_NGX_Feature_FrameGeneration, params.get(), &feature);
  if (!gpu->endAndWait(error)) {
    return false;
  }
  if (NVSDK_NGX_FAILED(result)) {
    error = describe("CreateFeature", result);
    return false;
  }

  initialized = true;
  return true;
}

void AnrSession::Impl::shutdown() {
  if (gpu != nullptr) {
    if (feature != nullptr && provider.releaseFeature != nullptr) {
      provider.releaseFeature(feature);
      feature = nullptr;
    }
    if (provider.shutdown1 != nullptr) {
      provider.shutdown1(gpu->device());
    }
  }
  params.reset();
  nvof.reset();
  gpu.reset();
  initialized = false;
  // The provider module stays loaded on purpose, exactly like the DLSS-G proxy: unloading it while
  // another D3D12 device exists in the process has no upside.
}

bool AnrSession::Impl::estimateMotion(std::string& error, bool manualField, bool* fresh) {
  std::fprintf(stderr, "diag_estimate_enter ready=%d\n", (int)nvofReady());
  std::fflush(stderr);
  if (!nvofReady()) return true;
  // manualField：这一帧的运动来自宿主，估算器只负责亮度历史，不覆盖 motion 缓冲。
  const bool manual = manualField;
  // 0. 把 CPU 侧的当前帧拷进 colour 纹理：estimateMotion 由调用方在 fgUploadColor 之后调用，
  //    但真正把上传缓冲复制到纹理的是 recordUploadColor，而 runPass 里的那一次还没轮到。
  if (!gpu->begin(error)) return false;
  gpu->recordUploadColor();
  // 上一次的 current 槽现在成了这一帧的 reference 槽：合并进同一个 command list，省一次 submit。
  if (nvofLumaPending) gpu->recordCopyCommon(nvof->luma(0), nvof->luma(1));
  // 1. 当前帧 colour -> NVOF 的 current luma 槽。NVOF 的输入纹理由它自己保持 COMMON。
  gpu->recordLumaFromColor(nvof->luma(1));
  if (!gpu->endAndWait(error)) return false;

  // 2. 有上一帧才测流；流的方向是 current -> previous，正好是引擎对“这一帧”的约定。
  std::fprintf(stderr, "[diag] session about to call nvof->execute (prevValid=%d)\n",
               (int)nvofPrevValid);
  std::fflush(stderr);
  bool measured = false;
  std::fprintf(stderr, "diag_if_test prev=%d manual=%d\n", (int)nvofPrevValid, (int)manual);
  std::fflush(stderr);
  if (nvofPrevValid && !manual) {
    std::string nvError;
    std::fprintf(stderr, "diag_reached_branch\n");
    std::fflush(stderr);
    if (nvof->execute(*gpu, nvError)) {
      measured = true;
    } else {
      std::fprintf(stderr, "[diag] nvof->execute failed: %s\n", nvError.c_str());
      std::fflush(stderr);
      // 驱动不可用不该让整条播放线失败：退回零场（等价于改动前的交叉淡化），并记住这个会话别再试。
      logLine("NVOF disabled after a failed estimate: %s", nvError.c_str());
      nvofDisabled = true;
    }
  }
  // manual 时宿主刚传上来的场已经在缓冲里，别用零覆盖；其余情况（首帧、跳组、测流失败）要清空。
  if (!measured && !manual) {
    if (!vdlssg::fgZeroMotion(*gpu, error)) return false;
  }
  if (fresh != nullptr) *fresh = measured;
  if (!measured) {
    // 失败：历史被打断，下一组从零场重新播种，而不是拿一段不连续的亮度继续差。
    nvofPrevValid = false;
    nvofLumaPending = false;
    return true;
  }

  // luma(1) 现在就是这一帧，下一次会通过上面的 roll 交给 reference 槽。
  std::fprintf(stderr, "diag_before_seed prev=%d\n", (int)nvofPrevValid);
  std::fflush(stderr);
  nvofPrevValid = true;  // resetHistory 之外唯一的置真点
  std::fprintf(stderr, "diag_seed_member at %p\n", (void*)&nvofPrevValid);
  std::fprintf(stderr, "diag_seed_value=%d\n", (int)nvofPrevValid);
  std::fflush(stderr);
  std::fprintf(stderr, "diag_wrote_prev\n");
  std::fflush(stderr);
  nvofLumaPending = true;
  std::fprintf(stderr, "diag_seeded_prevValid_1\n");
  std::fflush(stderr);
  return true;
}

bool AnrSession::Impl::runPass(bool reset, bool copyColor, bool copyMotion,
                               uint32_t multiFrameCount, uint32_t multiFrameIndex,
                               const float* cameraAffine, std::string& error) {
  if (!initialized) {
    error = "vanr: the session is not initialised";
    return false;
  }
  if (!gpu->begin(error)) {
    return false;
  }
  gpu->recordDisableReset();
  // Same texture sharing as NgxSession: the colour texture already holds the frame this pass must
  // use whenever the previous generated frame ended on the next real frame.
  if (copyColor) gpu->recordUploadColor();
  gpu->recordPreEvaluate(copyColor, copyMotion);

  NVSDK_NGX_DLSSG_Opt_Eval_Params opt{};
  vdlssg::fgBuildEvalOptions(opt, width, height, reset, camera, cameraAffine);
  opt.multiFrameCount = multiFrameCount;
  opt.multiFrameIndex = multiFrameIndex;
  // The ANR pack ships colour programs for 8-bit sRGB, 16-bit scRGB and 10-bit PQ only, and it picks
  // between them by (format, HDR). Our colour texture is R16G16B16A16_FLOAT, which the pack only
  // offers as scRGB16 - reported as HDR, because scRGB is linear light above 1.0 by design. Without
  // this flag the pack answers "no program for RGBA16F colors (format 10, HDR 0)" and the evaluate
  // fails. The flag does not change our pixel values; the host still writes linear float.
  opt.colorBuffersHDR = (vdlssg::fgColorFormatFor(fg::Engine::Anr) == DXGI_FORMAT_R16G16B16A16_FLOAT);

  NVSDK_NGX_D3D12_DLSSG_Eval_Params eval{};
  eval.pBackbuffer = gpu->colorTexture();
  eval.pHudless = gpu->colorTexture();
  eval.pDepth = gpu->depthTexture();
  eval.pMVecs = gpu->motionTexture();
  eval.pOutputInterpFrame = gpu->outputTexture();
  eval.pOutputRealFrame = gpu->realTexture();
  eval.pOutputDisableInterpolation = gpu->disableTexture();

  params->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, pushFrameId);

  const NVSDK_NGX_Result result =
      evaluateDlssg(*params, provider, gpu->list(), feature, eval, opt);
  if (NVSDK_NGX_FAILED(result)) {
    error = describe("EvaluateFeature", result);
    return false;
  }

  gpu->recordEvaluated();
  gpu->recordPostEvaluate();
  gpu->recordDisableReadback();
  if (!gpu->endAndWait(error)) {
    return false;
  }

  const GpuTimings timings = gpu->timings();
  if (timings.valid) {
    passGpuEvalMs += timings.evaluateMs;
    passGpuTotalMs += timings.totalMs;
    passCopyMs += timings.copyMs;
  }
  return true;
}

bool AnrSession::Impl::runPassBatch(bool reset, bool copyColor, bool copyMotion, uint32_t count,
                                    const float* cameraAffine, std::string& error) {
  if (!initialized) {
    error = "vanr: the session is not initialised";
    return false;
  }
  const uint32_t stride = gpu->ensureMultiOutput(count, error);
  if (stride == 0) {
    return false;
  }
  if (!gpu->begin(error)) {
    return false;
  }
  gpu->recordDisableReset();
  if (copyColor) gpu->recordUploadColor();
  gpu->recordMultiPreEvaluate(count, copyMotion);

  // One EvaluateFeature per MultiFrameIndex, all in this single command list, each writing its own
  // output UAV (the official replay host's shape). BackbufferFrameID is shared by the whole pair.
  params->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, pushFrameId);
  for (uint32_t index = 1; index <= count; ++index) {
    NVSDK_NGX_DLSSG_Opt_Eval_Params opt{};
    // The official host passes the same reset flag to every index of a real frame (frame.reset is
    // defined once per real frame, not per index), so do the same here.
    vdlssg::fgBuildEvalOptions(opt, width, height, reset, camera, cameraAffine);
    opt.multiFrameCount = count;
    opt.multiFrameIndex = index;
    opt.colorBuffersHDR =
        (vdlssg::fgColorFormatFor(fg::Engine::Anr) == DXGI_FORMAT_R16G16B16A16_FLOAT);

    NVSDK_NGX_D3D12_DLSSG_Eval_Params eval{};
    eval.pBackbuffer = gpu->colorTexture();
    eval.pHudless = gpu->colorTexture();
    eval.pDepth = gpu->depthTexture();
    eval.pMVecs = gpu->motionTexture();
    eval.pOutputInterpFrame = gpu->multiOutputTexture(index - 1);
    eval.pOutputRealFrame = gpu->realTexture();
    eval.pOutputDisableInterpolation = gpu->disableTexture();

    const NVSDK_NGX_Result result =
        evaluateDlssg(*params, provider, gpu->list(), feature, eval, opt);
    if (NVSDK_NGX_FAILED(result)) {
      error = describe("EvaluateFeature (batch)", result);
      return false;
    }
    gpu->recordEvaluated();
  }
  gpu->recordMultiPostEvaluate(count);
  gpu->recordDisableReadback();
  if (!gpu->endAndWait(error)) {
    return false;
  }

  const GpuTimings timings = gpu->timings();
  if (timings.valid) {
    passGpuEvalMs += timings.evaluateMs;
    passGpuTotalMs += timings.totalMs;
    passCopyMs += timings.copyMs;
  }

  // Copy the whole segmented readback to host memory in one map. The per-slot decode no longer needs
  // the GPU, so the intermediate slots of this pair are pure memory reads.
  const uint8_t* base = gpu->mapMultiReadback(error);
  if (!base) {
    return false;
  }
  batch.stride = stride;
  batch.count = count;
  batch.bytes.assign(base, base + size_t(stride) * count);
  batch.evalMs = passGpuEvalMs;
  batch.gpuMs = passGpuTotalMs;
  batch.copyMs = passCopyMs;
  gpu->unmapMultiReadback();
  return true;
}

AnrSession::~AnrSession() = default;

AnrSession* AnrSession::acquire(const Config& config, std::string& error) {
  std::lock_guard<std::mutex> guard(g_lock);
  if (g_session != nullptr) {
    const bool same = g_session->width() == config.width && g_session->height() == config.height &&
                      g_session->impl_->motionWidth ==
                          (config.motionWidth != 0 ? config.motionWidth : config.width) &&
                      g_session->impl_->motionHeight ==
                          (config.motionHeight != 0 ? config.motionHeight : config.height) &&
                      g_session->impl_->format.sameLayout(config.format);
    if (same) {
      g_session->impl_->camera = config.camera;
      ++g_refCount;
      return g_session;
    }
    if (g_refCount > 0) {
      error =
          "vanr: only one frame size, pixel layout and engine per process is supported (restart "
          "with a single size)";
      return nullptr;
    }
    delete g_session;
    g_session = nullptr;
  }

  auto session = std::unique_ptr<AnrSession>(new AnrSession());
  if (!session->impl_->init(config, error)) {
    session->impl_->shutdown();
    return nullptr;
  }
  g_session = session.release();
  g_refCount = 1;
  return g_session;
}

void AnrSession::release(AnrSession* session, bool keep) {
  if (session == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> guard(g_lock);
  if (session != g_session) {
    return;
  }
  if (g_refCount > 0) {
    --g_refCount;
  }
  if (g_refCount == 0 && (!keep || !fg::keepSessionAcrossFilters())) {
    g_session->impl_->shutdown();
    delete g_session;
    g_session = nullptr;
  }
}

uint64_t AnrSession::newStream() {
  std::lock_guard<std::mutex> guard(g_lock);
  return ++impl_->nextStreamId;
}

void AnrSession::resetHistory() {
  std::fprintf(stderr, "[diag] resetHistory called\n");
  std::fflush(stderr);
  std::lock_guard<std::mutex> guard(g_lock);
  impl_->lastPairIndex = -1;
  impl_->lastPairValid = false;
  impl_->seededPairIndex = -1;
  impl_->pairSeeded = false;
  impl_->pushedFrames = 0;
  impl_->nvofPrevValid = false;
  impl_->nvofLumaPending = false;
}

ID3D12Device* AnrSession::device() const { return impl_->gpu != nullptr ? impl_->gpu->device() : nullptr; }

ID3D12CommandQueue* AnrSession::queue() const {
  return impl_->gpu != nullptr ? impl_->gpu->queue() : nullptr;
}

uint32_t AnrSession::width() const { return impl_->width; }

uint32_t AnrSession::height() const { return impl_->height; }

bool AnrSession::generate(const PlaneView& prev, const PlaneView& cur, const PlaneView* prevMv,
                          const PlaneView* curMv, uint64_t streamId, int64_t pairIndex,
                          uint32_t multiFrameCount, uint32_t multiFrameIndex,
                          const ColorFormat& format, const PlaneSink& out, GenerateResult& result,
                          std::string& error) {
  std::lock_guard<std::mutex> guard(g_lock);
  Impl& impl = *impl_;

  result = GenerateResult{};

  if (multiFrameCount < 1) {
    multiFrameCount = 1;
  }
  if (multiFrameCount > impl.multiFrameCountMax) {
    char buffer[192];
    std::snprintf(buffer, sizeof(buffer),
                  "vanr: multiFrameCount %u exceeds DLSSG.MultiFrameCountMax %u", multiFrameCount,
                  impl.multiFrameCountMax);
    error = buffer;
    return false;
  }
  if (multiFrameIndex < 1) {
    multiFrameIndex = 1;
  }
  if (multiFrameIndex > multiFrameCount) {
    multiFrameIndex = multiFrameCount;
  }

  if (streamId != impl.cacheStreamId) {
    impl.cacheStreamId = streamId;
    std::fprintf(stderr, "[diag] stream change -> %llu\n", (unsigned long long)streamId);
    std::fflush(stderr);
    impl.lastPairIndex = -1;
    impl.lastPairValid = false;
    impl.seededPairIndex = -1;
    impl.pairSeeded = false;
    impl.pushedFrames = 0;
    impl.nvofPrevValid = false;
    impl.nvofLumaPending = false;
  }

  const bool samePair = impl.pairSeeded && pairIndex == impl.seededPairIndex;
  const bool yuv420 = impl.gpu->yuv420Enabled();
  if (yuv420) {
    impl.gpu->setYuvColor(format);
  }

  if (impl.camera >= 2) {
    impl.affinePrev[0] = impl.affinePrev[1] = impl.affinePrev[2] = 0.0f;
    impl.affinePrev[3] = impl.affinePrev[4] = impl.affinePrev[5] = 0.0f;
    impl.affineCur[0] = impl.affineCur[1] = impl.affineCur[2] = 0.0f;
    impl.affineCur[3] = impl.affineCur[4] = impl.affineCur[5] = 0.0f;
    if (prevMv != nullptr) {
      vdlssg::fgFitGlobalAffine(*prevMv, impl.width, impl.height, impl.affinePrev);
    }
    if (curMv != nullptr) {
      vdlssg::fgFitGlobalAffine(*curMv, impl.width, impl.height, impl.affineCur);
    }
  }

  const double wallStart = nowMs();
  double uploadMs = 0.0;

  // One pass now: the accumulators have a single evaluate to hold, cleared once so the caller sees
  // only this pair's cost.
  impl.passGpuEvalMs = 0.0;
  impl.passGpuTotalMs = 0.0;
  impl.passCopyMs = 0.0;

  // One evaluate per pair, pushing cur. The pack interpolates the transition it has seen complete:
  // an evaluate that pushes frame X returns the interpolation of the two frames pushed before X, so
  // the push of X is the "frame after" that lets it finish the previous transition. frame_gen hands
  // us prev = srcA+1 and cur = srcA+2 while kFeedAhead is on, so pushing cur makes the readback the
  // interpolation of (srcA, srcA+1) - this pair.
  // The previous shape pushed prev as well (a pass of its own, with the reset flag). With the frame
  // fed ahead that pass re-pushed the frame the last pair's evaluate had already pushed, so the
  // history held two identical backbuffers in a row and the pack, seeing no motion between them,
  // returned the real frame at every midpoint - measured on a bar moving 80 px per frame, where each
  // midpoint slot came back exactly on prev instead of halfway between the two.
  const bool newFrame = !samePair;
  const bool firstPush = newFrame && impl.pushedFrames == 0;
  // The official replay host evaluates all `count` indices of a real frame in one command list, each
  // into its own output UAV, then submits once. Our legacy shape (one evaluate + submit per slot)
  // breaks the pack's multi-frame state machine for count>1. Use the batch shape for RGB multi-frame;
  // 2x (count==1) keeps the proven single-evaluate path, and YUV keeps the fused readback path.
  const bool useBatch = multiFrameCount > 1 && !yuv420;

  bool nvofMotion = false;
  if (newFrame) {
    const double begin = nowMs();
    if (!vdlssg::fgUploadColor(*impl.gpu, cur, impl.width, impl.height, format, error)) {
      return false;
    }
    uploadMs += nowMs() - begin;
    impl.pairSeeded = false;
    // One real frame per pair, and every intermediate slot of that pair evaluates against it. The
    // pack keys "this is the same real frame as the last evaluate" on BackbufferFrameID, so bumping
    // it per slot made each intermediate look like a new frame pushed into the history: with 4x the
    // history raced to the end of the clip and every slot returned the last pair's midpoint.
    impl.pushFrameId = impl.frameId++;
    ++impl.pushedFrames;
    // 运动来源，按优先级：宿主给了这一帧的 mv；否则 NVOF 自己量；否则宿主没给全（mv 裁剪里缺
    // 这一帧的场）就用零场，而不是沿用上一帧留下的缓冲。
    // 自测量的是“这一帧 -> 上一次 push 的帧”，与引擎存下来的历史顺序一致；跳组（seek、滤镜重启）
    // 会让两帧不再相邻，这时按首帧处理，先落一个零场再重新播种。
    // 选运动来源：
    //  * 宿主 mv 有这一帧的真值 -> 直接上传，估算器不参与；
    //  * 估算器可用 -> 自己测（自己的亮度历史，与引擎存下的帧顺序一致）；
    //  * 什么都没有 -> 零场。
    // 测不出来时零场先跑几组再重试，而不是逐帧重试。宿主 mv 不做“真值”判断：剪辑/SVP 的场本来就
    // 常是同一帧摊出来的恒零场或近似值，替它猜只会更糟。
    const bool nv = impl.nvofReady();
    impl.zeroMotion = false;
    nvofMotion = false;
    if (curMv != nullptr) {
      const double begin = nowMs();
      if (!vdlssg::fgUploadMotion(*impl.gpu, *curMv, error)) {
        return false;
      }
      uploadMs += nowMs() - begin;
      if (impl.nvofPrevValid || impl.nvofLumaPending) {
        // 这个组的亮度历史不再跟随，回到自测时重新播种。
        impl.nvofPrevValid = false;
        impl.nvofLumaPending = false;
      }
    } else if (nv) {
      if (impl.nvofPrevValid && impl.lastPairValid && pairIndex != impl.lastPairIndex + 1) {
        impl.nvofPrevValid = false;
        impl.nvofLumaPending = false;
        impl.nvofArmed = true;
      }
      const double t0 = nowMs();
      bool fresh = false;
      // [diag] 进入估算前的历史状态：prevValid 一直是 0 说明上一组没有被标成“已播种”。
      std::fprintf(stderr, "[diag] preEstimate mem=%p\n", (void*)&impl.nvofPrevValid);
    std::fprintf(stderr, "[diag] preEstimate val=%d\n", (int)impl.nvofPrevValid);
    if (std::getenv("VDLSSG_ANR_RESET_TRACE")) {
      static int last = -1;
      if (last != (int)impl.nvofPrevValid) {
        std::fprintf(stderr, "[diag] prevValid changed %d -> %d\n", last,
                     (int)impl.nvofPrevValid);
        std::fflush(stderr);
      }
      last = (int)impl.nvofPrevValid;
    }
      std::fflush(stderr);
      if (!impl.estimateMotion(error, false, &fresh)) {
        return false;
      }
      uploadMs += nowMs() - t0;
      if (fresh) {
        impl.nvofFails = 0;
      } else if (!impl.nvofArmed && impl.zeroMotion && impl.nvofFails < 8) {
        // 最近几组都是零场：这一组也零着跑，等零场显示出来再悄悄重试一次。
        ++impl.nvofFails;
      } else {
        impl.zeroMotion = false;
        impl.nvofFails = 0;
      }
      nvofMotion = !impl.zeroMotion;
      if (std::getenv("VDLSSG_NVOF_TRACE") != nullptr) {
        std::fprintf(stderr, "[vanr] NVOF frame=%llu estimate=%.2f ms zero=%d\n",
                     impl.pushFrameId, nowMs() - t0, (int)impl.zeroMotion);
      }
    } else {
      impl.zeroMotion = true;
    }
  }

  // 这一组的运动缓冲是否刚被写过：宿主场、自测场，或显式清零。
  const bool copyMotion = !samePair && (curMv != nullptr || nvofMotion || impl.zeroMotion);

  bool batchBuilt = false;
  if (useBatch) {
    if (newFrame || !impl.batch.valid || impl.batch.pairIndex != pairIndex ||
        impl.batch.count != multiFrameCount || impl.batch.streamId != streamId) {
      if (!impl.runPassBatch(firstPush, !samePair, copyMotion, multiFrameCount, impl.affineCur,
                             error)) {
        return false;
      }
      impl.batch.valid = true;
      impl.batch.pairIndex = pairIndex;
      impl.batch.streamId = streamId;
      impl.batch.count = multiFrameCount;
      batchBuilt = true;
    }
    impl.passGpuEvalMs = impl.batch.evalMs;
    impl.passGpuTotalMs = impl.batch.gpuMs;
    impl.passCopyMs = impl.batch.copyMs;
    (void)batchBuilt;
  } else {
    if (!impl.runPass(firstPush, !samePair, copyMotion, multiFrameCount, multiFrameIndex,
                      impl.affineCur, error)) {
      return false;
    }
  }
  impl.lastPairIndex = pairIndex;
  impl.lastPairValid = true;
  impl.seededPairIndex = pairIndex;
  impl.pairSeeded = true;

  // The provider reports suppression through a 4-byte UAV that the host resets before every
  // evaluation. With more than one intermediate frame the slot still interpolates, so only the
  // 2x case is allowed to listen to it.
  // An evaluate can only answer with the interpolation of the two frames already in its history, so
  // the first two pushes of a stream have nothing to interpolate and their target stays untouched:
  // the host must keep the real frame there instead of reading back.
  const bool suppressed = impl.gpu->readDisable(error);
  if (!error.empty()) {
    return false;
  }
  const bool primed = impl.pushedFrames > 2;
  result.suppressed = !primed || (suppressed && multiFrameCount <= 1);

  result.uploadMs = uploadMs;
  result.evaluateMs = impl.passGpuEvalMs;
  result.gpuMs = impl.passGpuTotalMs;
  result.copyMs = impl.passCopyMs;

  if (result.suppressed) {
    result.wallMs = nowMs() - wallStart;
    return true;
  }

  const double readbackStart = nowMs();
  if (useBatch) {
    // `count` generated frames sit in the cache as `count` segments; multiFrameIndex is 1-based.
    if (multiFrameIndex == 0 || multiFrameIndex > impl.batch.count) {
      error = "vanr: batch slot out of range";
      return false;
    }
    const uint8_t* raw = impl.batch.bytes.data() + size_t(multiFrameIndex - 1) * impl.batch.stride;
    const bool tenBit =
        vdlssg::fgColorFormatFor(fg::Engine::Anr) == DXGI_FORMAT_R10G10B10A2_UNORM;
    vdlssg::fgReadbackColorFromRaw(raw, size_t(impl.gpu->colorRowPitch()), tenBit, impl.width,
                                   impl.height, out);
  } else if (!vdlssg::fgReadbackColor(*impl.gpu, out, impl.width, impl.height, format, error)) {
    return false;
  }
  result.readbackMs = nowMs() - readbackStart;
  result.wallMs = nowMs() - wallStart;
  return true;
}

}  // namespace anr
