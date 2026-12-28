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

#include "engines/anr/anr_session.h"
#include "common/cpu_schedule.h"
#include "common/fg_log.h"

#include "d3d12/d3d12_ctx.h"
#include "d3d12/fg_io.h"
#include "nvof/nvof_motion.h"

#include "flow/cuda_flow.h"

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

struct AnrSession::Impl : fg::HostSession {
  std::unique_ptr<Gpu> gpu;
  AnrProvider provider;
  std::unique_ptr<AnrParameter> params;
  NVSDK_NGX_Handle* feature = nullptr;
  // 光流前端（见 estimateMotion）。宿主不传 mv 时，ANR 没有运动输入，插出来的中点就是两帧的
  // 交叉淡化；驱动端 NVOF 或原生 CUDA dense flow 让 pack 能做运动补偿。NVOF 声明在 gpu 之后，
  // 析构先于它，注册的资源不会活过设备。
  std::unique_ptr<vdlssg::NvOfMotion> nvof;
  bool nvofPrevValid = false;   // nvof->luma(0) holds the previously pushed frame
  bool nvofLumaPending = false; // nvof->luma(1) holds a frame not yet rolled into luma(0)
  bool nvofDisabled = false;    // a driver call failed; stay on the zero field for this session
  // 零场连续出现的组数；超过阈值后强制重试一次测流（首帧、跳组之后的恢复）。
  uint32_t nvofFails = 0;
  bool nvofArmed = false;

  // 光流来源：nvof（默认，驱动 NVOF，grid 4）/ cuda（原生 CUDA 多尺度 CLG，flow/cuda_flow.h，
  // 可选）/ off（零场）。脚本参数 anr_flow 优先，其次 VDLSSG_ANR_FLOW，再次旧的
  // VDLSSG_ANR_NVOF=0（等价 off）。CUDA 初始化或计算失败会记日志并回退到 NVOF（可用时）或零场，
  // 不中断播放；NVOF 失败则零场。
  enum class FlowSource { Nvof, Cuda, Off };
  FlowSource flowSource = FlowSource::Nvof;  // 当前实际使用的来源（失败回退后会改写）
  FlowSource requestedFlow = FlowSource::Nvof;  // 解析出的初始请求，用于会话复用比较
  static FlowSource resolveFlowSource(const Config& config) {
    if (config.anrFlowGiven) {
      if (config.anrFlow == 1) return FlowSource::Cuda;
      if (config.anrFlow == 2) return FlowSource::Off;
      return FlowSource::Nvof;
    }
    if (const char* flowEnv = std::getenv("VDLSSG_ANR_FLOW")) {
      if (std::strcmp(flowEnv, "cuda") == 0) return FlowSource::Cuda;
      if (std::strcmp(flowEnv, "nvof") == 0) return FlowSource::Nvof;
      if (std::strcmp(flowEnv, "off") == 0) return FlowSource::Off;
    }
    if (const char* nvofEnv = std::getenv("VDLSSG_ANR_NVOF")) {
      if (std::string(nvofEnv) == "0") return FlowSource::Off;
    }
    return FlowSource::Nvof;
  }
  std::unique_ptr<vdlssg::CudaFlow> cudaFlow;
  bool cudaFlowDisabled = false;
  // 按需初始化 NVOF 前端（FLOW=nvof，或 CUDA 不可用时的回退）。失败会置 nvofDisabled。
  bool ensureNvof();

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
  // list, each into its own output UAV, then one submit and one segmented readback. The scheduler
  // drives one index per call; the batch stays valid only for the pair it was submitted for.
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

  // ---- shared HostScheduler hooks (common/cpu_schedule.h) -------------------------------------
  // The multi-frame batch keeps the pack's official one-submit shape: hostSubmit(mfIndex=1) records
  // and submits the whole count-index batch onto one Gpu ring slot (ringSlot = slot), and the later
  // indexes of the same pair are members of that already-submitted batch (no second evaluate).
  // hostWait waits the batch's fence once and maps the segmented readback into batch.bytes before
  // hostUnpack decodes any index from it. The single-pass paths (2x count==1 and YUV) run one
  // evaluate per hostSubmit via runPassAsync.
  fg::HostScheduler scheduler;
  // Request fields the HostRequest does not carry, valid only for the duration of scheduler.run().
  const PlaneView* hookCurMv = nullptr;
  // Per host slot: what hostSubmit recorded there and which Gpu ring slot backs it.
  struct HostSlot {
    bool used = false;      // hostSubmit filled this host slot for the current scheduler pass
    bool batch = false;     // this submit belongs to the whole-pair batch
    uint32_t mfIndex = 0;
    bool pending = false;   // submitted (single path); hostWait not yet waited it
  };
  HostSlot hostSlots[fg::kHostSlots];
  // The whole-pair batch in flight. Legacy `batch` (above) caches its decoded bytes for the pair.
  bool batchPending = false;   // hostSubmit(1) submitted the batch, hostWait/hostDrain not yet waited
  int batchRingSlot = -1;      // Gpu ring slot the batch was recorded on
  uint32_t batchCount = 0;
  uint32_t batchStride = 0;
  // Per-call timing accumulators filled by the hooks and reported through GenerateResult.
  double slotEvalMs = 0.0, slotGpuMs = 0.0, slotCopyMs = 0.0;
  // The batch's timing accumulators (sum of slotTimings over the batch's one submit).
  double batchEvalMs = 0.0, batchGpuMs = 0.0, batchCopyMs = 0.0;
  // Reset flag and copy-motion flag of the pair currently being submitted by the scheduler; set by
  // hostPreparePair and consumed by hostSubmit.
  bool hookReset = false;
  bool hookCopyMotion = false;
  bool hookUseBatch = false;
  uint32_t hookMfCount = 1;
  // What the disable buffer said for a slot (2x suppression).
  bool slotSuppressed[fg::kHostSlots] = {false, false};

  bool init(const Config& config, std::string& error);
  void shutdown();
  bool nvofReady() const { return nvof != nullptr && !nvofDisabled; }
  // 把当前帧的亮度写进 NVOF 的输入槽，并与上一帧测一次 flow；结果直接落在 motion 上传缓冲里，
  // 下一次 recordPreEvaluate(copyMotion=true) 会把它复制进引擎的 motion 纹理。首帧/失败时写零场。
  // 打开的命令列表由这里自己 begin/end，调用方只需在 fgUploadColor 之后调用。
  // fresh 非空时写“本组真的量出了一份流”；首帧、跳组、失败都会写 false。
  bool estimateMotion(std::string& error, bool manualField = false, bool* fresh = nullptr);
  // Official multi-frame shape: `count` evaluates in one command list, each into its own output UAV,
  // one submit, then copy all segments into `batch`. Recorded on a specific Gpu ring slot and
  // submitted without waiting; hostWait waits the slot and maps the segmented readback.
  bool runPassBatchAsync(bool reset, bool copyColor, bool copyMotion, uint32_t count, int ringSlot,
                         const float* cameraAffine, std::string& error);
  // Single-pass (2x count==1 / YUV), recorded on a specific Gpu ring slot and submitted without
  // waiting. hostWait waits the slot and maps the readback for the caller's hostUnpack.
  bool runPassAsync(bool reset, bool copyColor, bool copyMotion, uint32_t multiFrameCount,
                    uint32_t multiFrameIndex, int ringSlot, const float* cameraAffine,
                    std::string& error);

  // HostSession hooks (the caller holds g_lock).
  bool hostPreparePair(const fg::HostRequest& req, int slot, std::string& error) override;
  bool hostSubmit(uint32_t mfIndex, int slot, std::string& error) override;
  bool hostWait(int slot, std::string& error) override;
  bool hostUnpack(const fg::HostRequest& req, int slot, GenerateResult& result,
                  std::string& error) override;
  void hostDrain() override;

  // New-pair uploads + motion decision shared by hostPreparePair: uploads the colour plane, bumps
  // pushFrameId, and picks the motion source (host mv, NVOF estimate, or the zero field). Sets
  // hookCopyMotion. Does not run the evaluate.
  bool preparePairFrame(const fg::HostRequest& req, std::string& error);
};

AnrSession::AnrSession() : impl_(std::make_unique<Impl>()) {}

bool AnrSession::Impl::ensureNvof() {
  if (nvof != nullptr) return true;
  if (nvofDisabled) return false;
  // VDLSSG_ANR_NVOF_GRID 可选 1/2/4，默认 4——本机 1600x900 平移实测 grid 4/2/1 的中点
  // PSNR 为 53.1 / 52.1 / 51.6 dB，4x4 块最干净也最便宜。
  std::string nvError;
  if (!gpu->enableLumaFromColor(nvError)) {
    logLine("NVOF disabled: %s", nvError.c_str());
    nvofDisabled = true;
    return false;
  }
  uint32_t grid = 4;
  if (const char* gridEnv = std::getenv("VDLSSG_ANR_NVOF_GRID")) {
    const int parsed = std::atoi(gridEnv);
    if (parsed == 1 || parsed == 2 || parsed == 4) grid = static_cast<uint32_t>(parsed);
  }
  auto nv = std::make_unique<vdlssg::NvOfMotion>();
  if (!nv->init(gpu->device(), width, height, grid, nullptr, nvError)) {
    logLine("NVOF disabled: %s", nvError.c_str());
    nvofDisabled = true;
    return false;
  }
  nvof = std::move(nv);
  logLine("NVOF enabled (grid %u)", grid);
  return true;
}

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

  // 光流前端：宿主不传 mv 时 ANR 唯一的运动来源。默认 NVOF（驱动端，grid 见 ensureNvof）；
  // 原生 CUDA 光流（flow/cuda_flow.h，多尺度 LK/CLG，纯 CUDA 内核）作为可选项：
  //   anr_flow="nvof"|"cuda"|"off" 脚本参数 > VDLSSG_ANR_FLOW 环境变量 > 旧的
  //   VDLSSG_ANR_NVOF=0（等价 off）> 默认 nvof。CUDA 初始化失败会记日志并回退到 NVOF，再不行
  //   就零场（等价两帧交叉淡化），不中断播放。
  requestedFlow = resolveFlowSource(config);
  flowSource = requestedFlow;
  if (const char* flowEnv = std::getenv("VDLSSG_ANR_FLOW")) {
    const bool known = std::strcmp(flowEnv, "cuda") == 0 || std::strcmp(flowEnv, "nvof") == 0 ||
                       std::strcmp(flowEnv, "off") == 0;
    if (!known && !config.anrFlowGiven) {
      logLine("VDLSSG_ANR_FLOW=%s is not cuda/nvof/off; using nvof", flowEnv);
    }
  }
  if (flowSource == FlowSource::Cuda) {
    std::string cuError;
    auto cu = std::make_unique<vdlssg::CudaFlow>();
    if (cu->init(width, height, cuError)) {
      cudaFlow = std::move(cu);
      logLine("CUDA optical flow enabled (%ux%u)", width, height);
    } else {
      logLine("CUDA optical flow disabled: %s", cuError.c_str());
      cudaFlowDisabled = true;
      flowSource = ensureNvof() ? FlowSource::Nvof : FlowSource::Off;
    }
  } else if (flowSource == FlowSource::Nvof) {
    if (!ensureNvof()) flowSource = FlowSource::Off;
  }
  if (flowSource == FlowSource::Off) logLine("optical flow disabled: zero motion field");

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
  // Drop any prefetched/in-flight pass before the feature and the GPU go away.
  if (gpu != nullptr) scheduler.reset(*this);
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
  cudaFlow.reset();
  nvof.reset();
  gpu.reset();
  initialized = false;
  // The provider module stays loaded on purpose, exactly like the DLSS-G proxy: unloading it while
  // another D3D12 device exists in the process has no upside.
}

bool AnrSession::Impl::estimateMotion(std::string& error, bool manualField, bool* fresh) {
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
  bool measured = false;
  if (nvofPrevValid && !manual) {
    std::string nvError;
    if (nvof->execute(*gpu, nvError)) {
      measured = true;
    } else {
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

  if (nvofDisabled || manual) {
    // 测流失败（本会话不再试）或宿主自带运动场：历史被打断，清空状态等下次重新播种。
    nvofPrevValid = false;
    nvofLumaPending = false;
    return true;
  }
  // luma(1) 现在就是这一帧：测流成功时下一帧开头的 roll 会把它交给 reference 槽；首帧/跳组
  // 没有 reference（measured=false，本次写零场）时，同样靠下一帧的 roll 把这一帧送进
  // reference 槽并执行第一次 execute——不能在这里清掉，否则永远播种不上。
  nvofPrevValid = true;
  nvofLumaPending = true;
  return true;
}

// Records the official multi-frame batch onto a Gpu ring slot and submits it without waiting.
// The map/assign of the segmented readback happens in finishBatchSubmit after the fence is
// waited by hostWait. The Gpu has one multiOutputs_/multiReadback_ pair (not per ring slot), so
// this ring slot stays reserved until the batch is waited and drained.
bool AnrSession::Impl::runPassBatchAsync(bool reset, bool copyColor, bool copyMotion, uint32_t count,
                                         int ringSlot, const float* cameraAffine,
                                         std::string& error) {
  if (!initialized) {
    error = "vanr: the session is not initialised";
    return false;
  }
  if (ringSlot < 0 || ringSlot >= int(Gpu::kRingSlots)) {
    error = "vanr: host ring slot out of range";
    return false;
  }
  const uint32_t stride = gpu->ensureMultiOutput(count, error);
  if (stride == 0) {
    return false;
  }
  if (!gpu->beginSlot(uint32_t(ringSlot), error)) {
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
  if (!gpu->submit(error)) {
    return false;
  }
  batchPending = true;
  batchRingSlot = ringSlot;
  batchCount = count;
  batchStride = stride;
  batch.stride = stride;
  batch.count = count;
  batchEvalMs = batchGpuMs = batchCopyMs = 0.0;
  batch.valid = false;  // hostWait will fill the cache after the fence
  return true;
}

// Single-evaluate pass (2x count==1 and the YUV paths), recorded on a specific Gpu ring slot and
// submitted without waiting. hostWait waits the slot and maps the readback for hostUnpack.
bool AnrSession::Impl::runPassAsync(bool reset, bool copyColor, bool copyMotion,
                                    uint32_t multiFrameCount, uint32_t multiFrameIndex, int ringSlot,
                                    const float* cameraAffine, std::string& error) {
  if (!initialized) {
    error = "vanr: the session is not initialised";
    return false;
  }
  if (ringSlot < 0 || ringSlot >= int(Gpu::kRingSlots)) {
    error = "vanr: host ring slot out of range";
    return false;
  }
  if (!gpu->beginSlot(uint32_t(ringSlot), error)) {
    return false;
  }
  gpu->recordDisableReset();
  if (copyColor) gpu->recordUploadColor();
  gpu->recordPreEvaluate(copyColor, copyMotion);

  NVSDK_NGX_DLSSG_Opt_Eval_Params opt{};
  vdlssg::fgBuildEvalOptions(opt, width, height, reset, camera, cameraAffine);
  opt.multiFrameCount = multiFrameCount;
  opt.multiFrameIndex = multiFrameIndex;
  // The ANR pack ships colour programs for 8-bit sRGB, 16-bit scRGB and 10-bit PQ only, and it
  // picks between them by (format, HDR). Our colour texture is R16G16B16A16_FLOAT, which the pack
  // only offers as scRGB16 - reported as HDR, because scRGB is linear light above 1.0 by design.
  opt.colorBuffersHDR =
      (vdlssg::fgColorFormatFor(fg::Engine::Anr) == DXGI_FORMAT_R16G16B16A16_FLOAT);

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
  if (!gpu->submit(error)) {
    return false;
  }
  return true;
}

// ---- HostSession hooks (common/cpu_schedule.h) ---------------------------------------------
// The hooks keep the legacy generate() semantics split across the scheduler:
//   - hostPreparePair: new-pair colour/motion upload and the motion-source decision (host mv,
//     NVOF estimate, or the zero field), exactly like the old inline newFrame block.
//   - hostSubmit: the multi-frame batch is submitted whole at mfIndex==1 (runPassBatchAsync on
//     the scheduler's ring slot); later indexes of the same pair are members that do not touch
//     the GPU again. The single-pass paths (2x and YUV) run one evaluate per hostSubmit.
//   - hostWait: waits the batch fence once (members skip it) or the slot's single fence, and
//     reads the runtime suppression flag from the disable buffer.
//   - hostUnpack: decodes the batch segment (or the single readback) and fills result.

bool AnrSession::Impl::preparePairFrame(const fg::HostRequest& req, std::string& error) {
  const double begin = nowMs();
  if (!vdlssg::fgUploadColor(*gpu, *req.cur, width, height, *req.format, error)) {
    return false;
  }
  double uploadMs = nowMs() - begin;
  pairSeeded = false;
  // One real frame per pair, and every intermediate slot of that pair evaluates against it. The
  // pack keys "this is the same real frame as the last evaluate" on BackbufferFrameID, so bumping
  // it per slot made each intermediate look like a new frame pushed into the history: with 4x the
  // history raced to the end of the clip and every slot returned the last pair's midpoint.
  pushFrameId = frameId++;
  // firstPush is the reset flag for this pair's evaluates: it is only true before any frame has
  // been pushed in the stream (after stream change / resetHistory, pushedFrames counts from 0).
  const bool firstPush = pushedFrames == 0;
  ++pushedFrames;
  hookReset = firstPush;

  // Motion source priority: the host's mv for this frame; otherwise the native CUDA flow
  // (default); otherwise the NVOF estimate; otherwise the zero field. A self-measured flow is
  // "this frame -> the previously pushed frame", matching the engine's stored history order.
  bool nvofMotion = false;
  bool cudaMotion = false;
  bool fresh = false;
  double flowMs = 0.0;
  zeroMotion = false;
  if (hookCurMv != nullptr) {
    const double m0 = nowMs();
    if (!vdlssg::fgUploadMotion(*gpu, *hookCurMv, error)) {
      return false;
    }
    uploadMs += nowMs() - m0;
    if (nvofPrevValid || nvofLumaPending) {
      // The luminance history no longer follows; re-seed when we estimate again.
      nvofPrevValid = false;
      nvofLumaPending = false;
    }
  } else {
    // 1) 原生 CUDA 光流：两帧都在 CPU 侧（req.prev = 上一帧、req.cur = 当前帧），直接取亮度
    //    计算，不经过 D3D12 读回。每一对独立计算、无历史状态：首帧、seek/跳组同样直接按这
    //    两帧算。结果写进 motion 上传缓冲，recordPreEvaluate(copyMotion=true) 再把它复制进
    //    引擎的 motion 纹理；同一对的多帧只走一次 hostPreparePair，所以只算一次。
    if (flowSource == FlowSource::Cuda && cudaFlow != nullptr && !cudaFlowDisabled) {
      const double t0 = nowMs();
      std::string cuError;
      vdlssg::FlowSink sink;
      bool ok = false;
      sink.data = gpu->mapMotion(cuError);
      if (sink.data != nullptr) {
        sink.width = gpu->motionWidth();
        sink.height = gpu->motionHeight();
        sink.rowPitch = gpu->motionRowPitch();
        ok = cudaFlow->compute(*req.prev, *req.cur, *req.format, sink, cuError);
        gpu->unmapMotion();
      }
      flowMs = nowMs() - t0;
      uploadMs += flowMs;
      if (ok) {
        cudaMotion = true;
        fresh = true;
      } else {
        // 光流失败不该让播放线失败：本会话停用 CUDA 光流，有 NVOF 就切过去（从头播种），
        // 否则走下面的零场分支。
        logLine("CUDA optical flow disabled: %s", cuError.c_str());
        cudaFlowDisabled = true;
        if (ensureNvof()) {
          flowSource = FlowSource::Nvof;
          nvofPrevValid = false;
          nvofLumaPending = false;
          nvofArmed = true;
          nvofFails = 0;
        } else {
          flowSource = FlowSource::Off;
        }
      }
    }
    // 2) NVOF 估流（默认，或 CUDA 光流不可用时的回退）。
    if (!cudaMotion && flowSource == FlowSource::Nvof && nvofReady()) {
      if (nvofPrevValid && lastPairValid && req.pairIndex != lastPairIndex + 1) {
        nvofPrevValid = false;
        nvofLumaPending = false;
        nvofArmed = true;
      }
      const double t0 = nowMs();
      if (!estimateMotion(error, false, &fresh)) {
        return false;
      }
      flowMs = nowMs() - t0;
      uploadMs += flowMs;
      if (fresh) {
        nvofFails = 0;
      } else if (!nvofArmed && zeroMotion && nvofFails < 8) {
        // Recent pairs were zero fields: run zero this pair too, and quietly retry later.
        ++nvofFails;
      } else {
        zeroMotion = false;
        nvofFails = 0;
      }
      nvofMotion = !zeroMotion;
    } else if (!cudaMotion) {
      // 3) 没有可用的光流来源：显式写零场（也清掉失败/停用前留在上传缓冲里的旧场）。
      if (!vdlssg::fgZeroMotion(*gpu, error)) {
        return false;
      }
      zeroMotion = true;
    }
  }

  if (std::getenv("VDLSSG_NVOF_TRACE") != nullptr) {
    const char* source = hookCurMv != nullptr ? "host"
                         : cudaMotion         ? "cuda"
                         : nvofMotion         ? "nvof"
                                              : "zero";
    FGLOG_I("vanr", "FLOW source=%s frame=%llu estimate=%.2f ms fresh=%d zero=%d", source,
            pushFrameId, flowMs, (int)fresh, (int)zeroMotion);
  }

  // Whether this pair's motion buffer was just written (host field, self-measured field, or the
  // explicit zero). Later indexes of the same pair do not copyMotion again.
  hookCopyMotion = hookCurMv != nullptr || cudaMotion || nvofMotion || zeroMotion;
  return true;
}

bool AnrSession::Impl::hostPreparePair(const fg::HostRequest& req, int slot, std::string& error) {
  (void)slot;
  if (!initialized) {
    error = "vanr: the session is not initialised";
    return false;
  }
  hookUseBatch = req.mfCount > 1 && !gpu->yuv420Enabled();
  hookMfCount = req.mfCount;
  return preparePairFrame(req, error);
}

bool AnrSession::Impl::hostSubmit(uint32_t mfIndex, int slot, std::string& error) {
  if (slot < 0 || slot >= fg::kHostSlots) {
    error = "vanr: host slot out of range";
    return false;
  }
  HostSlot& hs = hostSlots[slot];
  hs.used = true;
  hs.mfIndex = mfIndex;
  if (hookUseBatch) {
    hs.batch = true;
    hs.pending = false;
    if (mfIndex == 1) {
      if (!runPassBatchAsync(hookReset, true, hookCopyMotion, hookMfCount, slot, affineCur,
                             error)) {
        return false;
      }
      batchPending = true;
      batchRingSlot = slot;
      batchCount = hookMfCount;
      batchStride = batch.stride;
      batch.valid = false;
      batchEvalMs = batchGpuMs = batchCopyMs = 0.0;
    }
    // A later index of the same pair is a member of the batch already submitted at mfIndex==1.
    return true;
  }
  hs.batch = false;
  // Single-pass shape: one evaluate per index. A pair's later index (YUV multi-frame) only
  // re-evaluates with the same history flags (no colour re-upload, no motion copy, no reset).
  const bool first = mfIndex == 1;
  if (!runPassAsync(first ? hookReset : false, first, first && hookCopyMotion, hookMfCount, mfIndex,
                    slot, affineCur, error)) {
    return false;
  }
  hs.pending = true;
  return true;
}

bool AnrSession::Impl::hostWait(int slot, std::string& error) {
  if (slot < 0 || slot >= fg::kHostSlots) {
    error = "vanr: host slot out of range";
    return false;
  }
  HostSlot& hs = hostSlots[slot];
  if (hs.batch) {
    if (batchPending) {
      if (!gpu->waitSlot(uint32_t(batchRingSlot), error)) {
        return false;
      }
      const GpuTimings& tm = gpu->slotTimings(uint32_t(batchRingSlot));
      if (tm.valid) {
        batchEvalMs += tm.evaluateMs;
        batchGpuMs += tm.totalMs;
        batchCopyMs += tm.copyMs;
      }
      // Map the whole segmented readback once; later member indexes read the same host copy.
      const uint8_t* base = gpu->mapMultiReadback(error);
      if (!base) {
        return false;
      }
      batch.stride = batchStride;
      batch.count = batchCount;
      batch.bytes.assign(base, base + size_t(batchStride) * batchCount);
      batch.evalMs = batchEvalMs;
      batch.gpuMs = batchGpuMs;
      batch.copyMs = batchCopyMs;
      gpu->unmapMultiReadback();
      batch.valid = true;
      batchPending = false;
    }
    slotEvalMs = batchEvalMs;
    slotGpuMs = batchGpuMs;
    slotCopyMs = batchCopyMs;
    slotSuppressed[slot] = gpu->readDisable(error, batchRingSlot);
    return error.empty();
  }
  if (!gpu->waitSlot(uint32_t(slot), error)) {
    return false;
  }
  const GpuTimings& tm = gpu->slotTimings(uint32_t(slot));
  slotEvalMs = slotGpuMs = slotCopyMs = 0.0;
  if (tm.valid) {
    slotEvalMs = tm.evaluateMs;
    slotGpuMs = tm.totalMs;
    slotCopyMs = tm.copyMs;
  }
  slotSuppressed[slot] = gpu->readDisable(error, slot);
  hs.pending = false;
  return error.empty();
}

bool AnrSession::Impl::hostUnpack(const fg::HostRequest& req, int slot, GenerateResult& result,
                                  std::string& error) {
  const HostSlot& hs = hostSlots[slot];
  // The provider reports suppression through a 4-byte UAV that the host resets before every
  // evaluation. With more than one intermediate frame the slot still interpolates, so only the
  // 2x case is allowed to listen to it. An evaluate can only answer with the interpolation of the
  // two frames already in its history, so the first two pushes of a stream have nothing to
  // interpolate: the host keeps the real frame there instead of reading back.
  const bool primed = pushedFrames > 2;
  result.suppressed = !primed || (slotSuppressed[slot] && req.mfCount <= 1);
  result.valid = true;
  result.gpuMs = slotGpuMs;
  result.copyMs = slotCopyMs;

  lastPairIndex = req.pairIndex;
  lastPairValid = true;
  seededPairIndex = req.pairIndex;
  pairSeeded = true;

  if (result.suppressed) {
    return true;
  }
  if (hs.batch) {
    if (req.mfIndex == 0 || req.mfIndex > batch.count) {
      error = "vanr: batch slot out of range";
      return false;
    }
    const uint8_t* raw = batch.bytes.data() + size_t(req.mfIndex - 1) * batch.stride;
    // The raw readback bytes come from the engine's colour texture (fgColorFormatFor(Anr):
    // R10G10B10A2 or R16G16B16A16_FLOAT), so the decode layout is the engine format, not
    // req.format; req.format only describes the output sink. The batch path is only chosen for
    // non-YUV output (hookUseBatch requires !gpu->yuv420Enabled()), where the sink is RGBS float,
    // which is what fgReadbackColorFromRaw writes.
    if (req.format->isYuv()) {
      error = "vanr: batch readback does not support YUV output";
      return false;
    }
    const bool tenBit = vdlssg::fgColorFormatFor(fg::Engine::Anr) == DXGI_FORMAT_R10G10B10A2_UNORM;
    vdlssg::fgReadbackColorFromRaw(raw, size_t(gpu->colorRowPitch()), tenBit, width, height,
                                   *req.sink);
    return true;
  }
  return vdlssg::fgReadbackColor(*gpu, *req.sink, width, height, *req.format, error);
}

void AnrSession::Impl::hostDrain() {
  if (gpu != nullptr) {
    gpu->drain();
  }
  batchPending = false;
  batchRingSlot = -1;
  batch.valid = false;
  batch.bytes.clear();
  for (HostSlot& hs : hostSlots) {
    hs = HostSlot{};
  }
  for (int i = 0; i < fg::kHostSlots; ++i) {
    slotSuppressed[i] = false;
  }
  slotEvalMs = slotGpuMs = slotCopyMs = 0.0;
  batchEvalMs = batchGpuMs = batchCopyMs = 0.0;
  lastPairIndex = -1;
  lastPairValid = false;
  seededPairIndex = -1;
  pairSeeded = false;
}

AnrSession::~AnrSession() = default;

AnrSession* AnrSession::acquire(const Config& config, std::string& error) {
  std::lock_guard<std::mutex> guard(g_lock);
  if (g_session != nullptr) {
    const auto wantedFlow = Impl::resolveFlowSource(config);
    const bool same = g_session->width() == config.width && g_session->height() == config.height &&
                      g_session->impl_->motionWidth ==
                          (config.motionWidth != 0 ? config.motionWidth : config.width) &&
                      g_session->impl_->motionHeight ==
                          (config.motionHeight != 0 ? config.motionHeight : config.height) &&
                      g_session->impl_->format.sameLayout(config.format) &&
                      g_session->impl_->requestedFlow == wantedFlow;
    if (same) {
      g_session->impl_->camera = config.camera;
      ++g_refCount;
      return g_session;
    }
    if (g_refCount > 0) {
      error =
          "vanr: only one frame size, pixel layout, flow engine and engine per process is "
          "supported (restart with a single configuration)";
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
  std::lock_guard<std::mutex> guard(g_lock);
  impl_->scheduler.reset(*impl_);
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
    impl.scheduler.reset(impl);
    impl.pushedFrames = 0;
    impl.nvofPrevValid = false;
    impl.nvofLumaPending = false;
  }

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

  // The shared host scheduler drives the split: hostPreparePair on a new pair (colour/motion
  // uploads + motion source), hostSubmit (the whole multi-frame batch on mfIndex==1 of a batch
  // pair, one evaluate per submit on the single-pass paths), hostWait (fence + disable read), and
  // hostUnpack (decode into `out`). The request carries everything HostRequest defines.
  const fg::HostRequest req{&prev, &cur, streamId, pairIndex, multiFrameCount, multiFrameIndex,
                            &format, &out};
  impl.hookCurMv = curMv;
  const bool ok = impl.scheduler.run(impl, req, result, error);
  impl.hookCurMv = nullptr;
  return ok;
}

}  // namespace anr
