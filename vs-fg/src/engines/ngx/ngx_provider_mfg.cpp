// MFG-Unlocker style NGX provider: the D3D12 NGX channel.
//
// This is the second NgxProvider. Unlike Sm86 (dlssg_for_sm86's version.dll proxy + dlssg_sm86
// backend, driven through the NGX core the static nvsdk_ngx_d.lib shim resolves), this provider
// drives one NVIDIA-signed nvngx_dlssg.dll directly:
//   - discovery / inspection (PE identity, version 310.x, Authenticode NVIDIA signer) lives in
//     ngx_provider_mfg_scan.cpp;
//   - activate() loads the selected provider, re-checks its mapped identity, requires an RTX 20/30
//     adapter (ampere_gpu::ObserveD3D12Device), declares Ampere in the mapped provider image
//     (ampere_provider_arch::Declare), retargets its sm_89 descriptor table to sm_86 programs
//     (ampere_gpu::PatchProvider + BindProvider), then initialises the provider through its own
//     NVSDK_NGX_D3D12_Init_Ext.
//   - the provider DLL exports the entry points (Init_Ext, PopulateParameters_Impl, CreateFeature,
//     EvaluateFeature, ReleaseFeature, Shutdown1) but NOT the NGX core's parameter allocator, so
//     the host owns the NVSDK_NGX_Parameter object (mfg/host_ngx_parameter.h) and the provider
//     fills it through PopulateParameters_Impl. Nothing in this path calls an NVSDK_NGX_* symbol
//     from nvsdk_ngx_d.lib; the stock runtime (nvngx.dll) is never loaded by this provider.
//   - createFeature() fills the DLSSG create parameters and calls the provider's CreateFeature;
//     evaluate() marshals the session's eval/opt structs into the feature's parameter object the
//     same way NGX_D3D12_EVALUATE_DLSSG does (that helper targets the shim symbol, so it cannot
//     be reused here) and calls the provider's EvaluateFeature.
//
// Limitations (by design for now): D3D12 only (NgxChannel::Vulkan is refused), one feature per
// provider, and the DLSS super-resolution session (sr_order 0) still wants the Sm86 runtime so a
// mfg session refuses SR; the provider DLL stays loaded for the life of the process.

#include "engines/ngx/ngx_provider.h"
#include "engines/ngx/ngx_provider_mfg.h"
#include "engines/ngx/mfg/ampere_device_gate.h"
#include "engines/ngx/mfg/ampere_gpu.h"
#include "engines/ngx/mfg/ampere_provider_arch.h"
#include "engines/ngx/mfg/host_ngx_parameter.h"
#include "common/fg_log.h"

#include <Windows.h>
#include <d3d12.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

namespace vdlssg {
namespace {

// Same project id the stock DLSS-G session reports (ngx_lease.cpp kNgxProjectId).
constexpr unsigned long long kMfgProjectId = 0x24480451ull;  // MFG-Unlocker DirectProvider project id

std::string narrow(const std::wstring& wide) {
  if (wide.empty()) return std::string();
  const int need = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), int(wide.size()), nullptr, 0,
                                       nullptr, nullptr);
  std::string out(size_t(need > 0 ? need : 0), '\0');
  if (need > 0) {
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), int(wide.size()), &out[0], need, nullptr, nullptr);
  }
  return out;
}

std::string describeVersion(const MfgProviderVersion& version) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%u.%u.%u", unsigned(version.major), unsigned(version.minor),
                unsigned(version.build));
  return buf;
}

void logMfg(const char* format, ...) {
  char buf[1024];
  va_list args;
  va_start(args, format);
  std::vsnprintf(buf, sizeof(buf), format, args);
  va_end(args);
  FGLOG_I("vdlssg", "provider mfg: %s", buf);
}

// Bridges ampere_gpu's UTF-8 log callback into the vs-fg log sink.
void ampereLog(const char* message) {
  FGLOG_I("vdlssg", "provider mfg: ampere %s", message ? message : "");
}

// Provider exports we call. Signatures follow nvsdk_ngx.h; PopulateParameters_Impl is declared by
// the provider but not by the shipped SDK headers.
using PfnInit = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D12Device*,
                                              const NVSDK_NGX_FeatureCommonInfo*,
                                              NVSDK_NGX_Version);
// The runtime's Init_Ext takes the SDK's FeatureCommonInfo as its 5th argument (the stock shim
// passes a copy of the app's FeatureCommonInfo there too, despite the header naming it
// InParameters). The provider's own Init_Ext takes an NVSDK_NGX_Parameter there, but that call is
// made by the runtime, not by us.
using PfnInitExt = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D12Device*,
                                                 NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo*);
using PfnPopulate = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
using PfnAllocate = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
using PfnGetCapabilities = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
using PfnDestroy = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
using PfnCreateFeature = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature,
                                                       const NVSDK_NGX_Parameter*,
                                                       NVSDK_NGX_Handle**);
using PfnEvaluateFeature = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*,
                                                         const NVSDK_NGX_Handle*,
                                                         const NVSDK_NGX_Parameter*,
                                                         PFN_NVSDK_NGX_ProgressCallback);
using PfnReleaseFeature = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
using PfnShutdown1 = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12Device*);

// MFG-Unlocker DirectProvider equivalent: the driver's NGX runtime (`_nvngx.dll`) calls the DLSS-G
// provider's Init_Ext. The provider refuses callers that are not the runtime ("Error: Not called
// from NGX runtime", returned as FAIL_PlatformError), so the runtime's own Init_Ext export is the
// entry point used here: it is the runtime's code, and its provider call keeps the runtime as the
// caller module. This is a bounded IAT redirection of kernel32's RtlPcToFileHeader /
// GetModuleHandleExA/W inside `module` whose replacements only rewrite the caller header when a
// thread-local scope marks the current call as the runtime's.
namespace {
using PcToHeaderFn = PVOID(NTAPI*)(PVOID, PVOID*);
using HandleExAFn = BOOL(WINAPI*)(DWORD, LPCSTR, HMODULE*);
using HandleExWFn = BOOL(WINAPI*)(DWORD, LPCWSTR, HMODULE*);
thread_local HMODULE gActiveRuntime = nullptr;
PcToHeaderFn gOriginalPcToHeader = nullptr;
HandleExAFn gOriginalHandleExA = nullptr;
HandleExWFn gOriginalHandleExW = nullptr;

PVOID NTAPI RuntimeCallerHeader(PVOID address, PVOID* base) {
  PVOID actual = nullptr;
  PVOID result = gOriginalPcToHeader(address, &actual);
  // The runtime calls the provider's Init_Ext through the provider's IAT slot, so the caller
  // header resolves to the provider's image; while the scope marks the call as the runtime's,
  // the header is rewritten to the runtime module (its file name starts with "nvngx", which the
  // provider's gate requires).
  if (gActiveRuntime && actual) actual = gActiveRuntime;
  if (base) *base = actual;
  return result ? actual : result;
}
BOOL WINAPI RuntimeHandleExA(DWORD flags, LPCSTR name, HMODULE* module) {
  const BOOL result = gOriginalHandleExA(flags, name, module);
  // While the runtime scope is active, address-based module lookups made by the provider's gate
  // are answered with the runtime module (its file name starts with "nvngx"). Name lookups and
  // partition lookups are untouched.
  if (result && module && gActiveRuntime && (flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS))
    *module = gActiveRuntime;
  return result;
}
BOOL WINAPI RuntimeHandleExW(DWORD flags, LPCWSTR name, HMODULE* module) {
  const BOOL result = gOriginalHandleExW(flags, name, module);
  if (result && module && gActiveRuntime && (flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS))
    *module = gActiveRuntime;
  return result;
}

// Rewrites the IAT slot for `symbol` inside `module` from `expected` to `replacement`. The import
// table is validated strictly and exactly one data slot must hold the kernel32 export.
bool InstallImportSlot(HMODULE module, const char* symbol, void* expected, void* replacement) {
  if (!module) return false;
  auto* base = reinterpret_cast<unsigned char*>(module);
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000) return false;
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
  if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
      nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
    return false;
  const size_t size = nt->OptionalHeader.SizeOfImage;
  const auto fits = [=](size_t at, size_t bytes) { return at < size && bytes <= size - at; };
  const auto* sections = IMAGE_FIRST_SECTION(nt);
  const size_t sectionOffset = reinterpret_cast<const unsigned char*>(sections) - base;
  if (nt->FileHeader.NumberOfSections > 96 ||
      !fits(sectionOffset, nt->FileHeader.NumberOfSections * sizeof(*sections)))
    return false;
  const auto dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (!dir.VirtualAddress || !fits(dir.VirtualAddress, dir.Size) ||
      dir.Size > 4096 * sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
    logMfg("InstallImportSlot %s: bad import dir", symbol);
    return false;
  }
  void** found = nullptr;
  const auto* imports = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
  for (size_t i = 0; i < dir.Size / sizeof(*imports) && imports[i].Name; ++i) {
    const auto& imp = imports[i];
    if (!imp.FirstThunk || !imp.OriginalFirstThunk) continue;
    for (size_t j = 0; j < 16384; ++j) {
      const size_t nameAt = size_t(imp.OriginalFirstThunk) + j * 8;
      const size_t slotAt = size_t(imp.FirstThunk) + j * 8;
      if (!fits(nameAt, 8) || !fits(slotAt, 8)) return false;
      const auto value = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + nameAt)->u1.AddressOfData;
      if (!value) break;
      if (IMAGE_SNAP_BY_ORDINAL64(value) || !fits(size_t(value), 2 + std::strlen(symbol) + 1)) continue;
      if (std::memcmp(base + value + 2, symbol, std::strlen(symbol) + 1) != 0) continue;
      auto** slot = reinterpret_cast<void**>(base + slotAt);
      // The IAT slot only has to be a pointer-sized slot inside the loaded image; the provider
      // (310.9.16) merges the import names and the slots into one read-only .rdata section, so
      // section characteristics cannot tell a slot apart from strings.
      bool data = false;
      for (unsigned s = 0; s < nt->FileHeader.NumberOfSections; ++s) {
        const auto& sec = sections[s];
        if (slotAt >= sec.VirtualAddress && sec.Misc.VirtualSize >= 8 &&
            slotAt - sec.VirtualAddress <= sec.Misc.VirtualSize - 8)
          data = true;
      }
      if (!data || found) {
        logMfg("InstallImportSlot %s: reject data=%d found=%p", symbol, int(data), reinterpret_cast<void*>(found));
        return false;
      }
      found = slot;
    }
  }
  if (!found) {
    logMfg("InstallImportSlot %s: not found", symbol);
    return false;
  }
  if (reinterpret_cast<uintptr_t>(found) & 7) return false;
  if (*found == replacement) return true;
  if (*found != expected) {
    logMfg("InstallImportSlot %s: slot %p holds %p, expected %p", symbol, reinterpret_cast<void*>(found),
           *found, expected);
    return false;
  }
  DWORD old = 0;
  if (!VirtualProtect(found, sizeof(*found), PAGE_READWRITE, &old)) return false;
  *found = replacement;
  DWORD ignored = 0;
  VirtualProtect(found, sizeof(*found), old, &ignored);
  logMfg("InstallImportSlot %s: done slot=%p new=%p", symbol, reinterpret_cast<void*>(found), *found);
  return *found == replacement;
}

}  // namespace

struct ProviderExports {
  PfnInit init = nullptr;
  PfnInitExt initExt = nullptr;
  PfnPopulate populate = nullptr;
  PfnAllocate allocateParameters = nullptr;
  PfnGetCapabilities getCapabilities = nullptr;
  PfnDestroy destroyParameters = nullptr;
  PfnCreateFeature createFeature = nullptr;
  PfnEvaluateFeature evaluateFeature = nullptr;
  PfnReleaseFeature releaseFeature = nullptr;
  PfnShutdown1 shutdown1 = nullptr;

  bool resolve(HMODULE module) {
    const auto get = [&](const char* name, auto& slot) {
      slot = reinterpret_cast<std::decay_t<decltype(slot)>>(GetProcAddress(module, name));
      return slot != nullptr;
    };
    return get("NVSDK_NGX_D3D12_Init", init) && get("NVSDK_NGX_D3D12_Init_Ext", initExt) &&
           get("NVSDK_NGX_D3D12_PopulateParameters_Impl", populate) &&
           get("NVSDK_NGX_D3D12_CreateFeature", createFeature) &&
           get("NVSDK_NGX_D3D12_EvaluateFeature", evaluateFeature) &&
           get("NVSDK_NGX_D3D12_ReleaseFeature", releaseFeature) &&
           get("NVSDK_NGX_D3D12_Shutdown1", shutdown1);
  }
};

// Reads the D3D12 exports the runtime's Init_Ext path forwards to.
bool ReadRuntimeD3d12Exports(HMODULE runtime, ProviderExports& out) {
  if (!runtime) {
    logMfg("ReadRuntimeD3d12Exports: null runtime");
    return false;
  }
  const auto get = [&](const char* name, auto& slot) {
    slot = reinterpret_cast<std::decay_t<decltype(slot)>>(GetProcAddress(runtime, name));
    return slot != nullptr;
  };
  // The runtime forwards Init_Ext / Create / Evaluate / Release / Shutdown; PopulateParameters_Impl
  // is a provider-internal entry the runtime does not export, so keep the provider's own for it.
  const bool ok = get("NVSDK_NGX_D3D12_Init", out.init) && get("NVSDK_NGX_D3D12_Init_Ext", out.initExt) &&
                  get("NVSDK_NGX_D3D12_CreateFeature", out.createFeature) &&
                  get("NVSDK_NGX_D3D12_EvaluateFeature", out.evaluateFeature) &&
                  get("NVSDK_NGX_D3D12_ReleaseFeature", out.releaseFeature) &&
                  get("NVSDK_NGX_D3D12_Shutdown1", out.shutdown1);
  (void)get("NVSDK_NGX_D3D12_AllocateParameters", out.allocateParameters);
  (void)get("NVSDK_NGX_D3D12_GetCapabilityParameters", out.getCapabilities);
  (void)get("NVSDK_NGX_D3D12_DestroyParameters", out.destroyParameters);
  if (!ok) logMfg("driver runtime lacks one of the D3D12 NGX exports");
  return ok;
}

// Runs the provider Init_Ext under SEH so a fault inside the driver runtime is reported instead
// of killing the host; returns the NGX result, or sets exceptionCode on a fault.
thread_local void* gFaultAddress = nullptr;
LONG CALLBACK FaultRecorder(EXCEPTION_POINTERS* info) {
  if (info && info->ExceptionRecord) gFaultAddress = info->ExceptionRecord->ExceptionAddress;
  return EXCEPTION_CONTINUE_SEARCH;
}
NVSDK_NGX_Result GuardedInitExt(PfnInitExt fn, unsigned long long projectId, const wchar_t* temp,
                                ID3D12Device* device, NVSDK_NGX_Version version,
                                const NVSDK_NGX_FeatureCommonInfo* common, unsigned* exceptionCode) {
  *exceptionCode = 0;
  gFaultAddress = nullptr;
  PVOID handler = AddVectoredExceptionHandler(1, &FaultRecorder);
  NVSDK_NGX_Result result = NVSDK_NGX_Result_FAIL_OutOfDate;
  __try {
    result = fn(projectId, temp, device, version, common);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    *exceptionCode = static_cast<unsigned>(GetExceptionCode());
  }
  if (handler) RemoveVectoredExceptionHandler(handler);
  return result;
}
std::string describeResult(const char* stage, NVSDK_NGX_Result result) {
  char buf[256];
  std::snprintf(buf, sizeof(buf), "%s failed (NGX 0x%08x)", stage, static_cast<unsigned>(result));
  return buf;
}

std::string describeAmpereFailure() {
  char buf[160];
  std::snprintf(buf, sizeof(buf), "ampere failure=%u stage=%u%s", ampere_gpu::FailureCode(),
                ampere_gpu::PreparationStage(),
                ampere_gpu::AdapterVerified() ? "" : " (adapter not verified)");
  return buf;
}

// Sets the same parameter keys NGX_D3D12_EVALUATE_DLSSG fills in before calling the runtime. The
// shim's inline helper would call NVSDK_NGX_D3D12_EvaluateFeature_C, which on this build lands in
// nvsdk_ngx_d.lib and hence the stock NGX core; the provider's own EvaluateFeature reads these
// keys back out of the host-owned parameter object, so the keys (nvsdk_ngx_defs_dlssg.h) are what
// matters, not which helper wrote them.
void setResource(NVSDK_NGX_Parameter* p, const char* key, ID3D12Resource* value) {
  NVSDK_NGX_Parameter_SetD3d12Resource(p, key, value);
}
void setUI(NVSDK_NGX_Parameter* p, const char* key, unsigned int value) {
  NVSDK_NGX_Parameter_SetUI(p, key, value);
}
void setF(NVSDK_NGX_Parameter* p, const char* key, float value) {
  NVSDK_NGX_Parameter_SetF(p, key, value);
}
void setMatrix(NVSDK_NGX_Parameter* p, const char* key, float (&m)[4][4]) {
  NVSDK_NGX_Parameter_SetVoidPointer(p, key, m);
}
void setSubrect(NVSDK_NGX_Parameter* p, const char* baseX, const char* baseY, const char* width,
                const char* height, int bx, int by, unsigned int w, unsigned int h) {
  setUI(p, baseX, unsigned(bx));
  setUI(p, baseY, unsigned(by));
  setUI(p, width, w);
  setUI(p, height, h);
}

// One NVSDK_NGX_DLSSG_Opt_Eval_Params -> NVSDK_NGX_Parameter, key for key, following the order
// and conversions of NGX_D3D12_EVALUATE_DLSSG (nvsdk_ngx_helpers_dlssg_d3d.h).
void fillEvalOptions(NVSDK_NGX_Parameter* p, const NVSDK_NGX_DLSSG_Opt_Eval_Params& o) {
  setUI(p, NVSDK_NGX_DLSSG_Parameter_MultiFrameCount, o.multiFrameCount);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_MultiFrameIndex, o.multiFrameIndex);
  setMatrix(p, NVSDK_NGX_DLSSG_Parameter_CameraViewToClip, const_cast<float(&)[4][4]>(o.cameraViewToClip));
  setMatrix(p, NVSDK_NGX_DLSSG_Parameter_ClipToCameraView, const_cast<float(&)[4][4]>(o.clipToCameraView));
  setMatrix(p, NVSDK_NGX_DLSSG_Parameter_ClipToLensClip, const_cast<float(&)[4][4]>(o.clipToLensClip));
  setMatrix(p, NVSDK_NGX_DLSSG_Parameter_ClipToPrevClip, const_cast<float(&)[4][4]>(o.clipToPrevClip));
  setMatrix(p, NVSDK_NGX_DLSSG_Parameter_PrevClipToClip, const_cast<float(&)[4][4]>(o.prevClipToClip));
  setF(p, NVSDK_NGX_DLSSG_Parameter_JitterOffsetX, o.jitterOffset[0]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_JitterOffsetY, o.jitterOffset[1]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_MvecScaleX, o.mvecScale[0]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_MvecScaleY, o.mvecScale[1]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraPinholeOffsetX, o.cameraPinholeOffset[0]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraPinholeOffsetY, o.cameraPinholeOffset[1]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraPosX, o.cameraPos[0]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraPosY, o.cameraPos[1]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraPosZ, o.cameraPos[2]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraUpX, o.cameraUp[0]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraUpY, o.cameraUp[1]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraUpZ, o.cameraUp[2]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraRightX, o.cameraRight[0]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraRightY, o.cameraRight[1]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraRightZ, o.cameraRight[2]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraFwdX, o.cameraFwd[0]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraFwdY, o.cameraFwd[1]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraFwdZ, o.cameraFwd[2]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraNear, o.cameraNear);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraFar, o.cameraFar);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraFOV, o.cameraFOV);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraAspectRatio, o.cameraAspectRatio);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_ColorBuffersHDR, o.colorBuffersHDR);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_DepthInverted, o.depthInverted);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_CameraMotionIncluded, o.cameraMotionIncluded);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_Reset, o.reset);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_AutomodeOverrideReset, o.automodeOverrideReset);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_NotRenderingGameFrames, o.notRenderingGameFrames);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_OrthoProjection, o.orthoProjection);
  setF(p, NVSDK_NGX_DLSSG_Parameter_MvecInvalidValue, o.motionVectorsInvalidValue);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_MvecDilated, o.motionVectorsDilated);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_MenuDetectionEnabled, o.menuDetectionEnabled);
  setSubrect(p, NVSDK_NGX_DLSSG_Parameter_MVecsSubrectBaseX, NVSDK_NGX_DLSSG_Parameter_MVecsSubrectBaseY,
             NVSDK_NGX_DLSSG_Parameter_MVecsSubrectWidth, NVSDK_NGX_DLSSG_Parameter_MVecsSubrectHeight,
             o.mvecsSubrectBase.X, o.mvecsSubrectBase.Y, o.mvecsSubrectSize.Width, o.mvecsSubrectSize.Height);
  setSubrect(p, NVSDK_NGX_DLSSG_Parameter_DepthSubrectBaseX, NVSDK_NGX_DLSSG_Parameter_DepthSubrectBaseY,
             NVSDK_NGX_DLSSG_Parameter_DepthSubrectWidth, NVSDK_NGX_DLSSG_Parameter_DepthSubrectHeight,
             o.depthSubrectBase.X, o.depthSubrectBase.Y, o.depthSubrectSize.Width, o.depthSubrectSize.Height);
  setSubrect(p, NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectBaseX, NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectBaseY,
             NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectWidth, NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectHeight,
             o.hudLessSubrectBase.X, o.hudLessSubrectBase.Y, o.hudLessSubrectSize.Width, o.hudLessSubrectSize.Height);
  setSubrect(p, NVSDK_NGX_DLSSG_Parameter_UISubrectBaseX, NVSDK_NGX_DLSSG_Parameter_UISubrectBaseY,
             NVSDK_NGX_DLSSG_Parameter_UISubrectWidth, NVSDK_NGX_DLSSG_Parameter_UISubrectHeight,
             o.uiSubrectBase.X, o.uiSubrectBase.Y, o.uiSubrectSize.Width, o.uiSubrectSize.Height);
  setSubrect(p, NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectBaseX, NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectBaseY,
             NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectWidth, NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectHeight,
             o.uiAlphaSubrectBase.X, o.uiAlphaSubrectBase.Y, o.uiAlphaSubrectSize.Width, o.uiAlphaSubrectSize.Height);
  setSubrect(p, NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectBaseX,
             NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectBaseY,
             NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectWidth,
             NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectHeight,
             o.bidirectionalDistFieldSubrectBase.X, o.bidirectionalDistFieldSubrectBase.Y,
             o.bidirectionalDistFieldSubrectSize.Width, o.bidirectionalDistFieldSubrectSize.Height);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField_LowPrecision_IsLowPrecision,
        o.bidirectionalDistFieldPrecisionInfo.IsLowPrecision);
  setF(p, NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField_LowPrecision_Bias,
       o.bidirectionalDistFieldPrecisionInfo.Bias);
  setF(p, NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField_LowPrecision_Scale,
       o.bidirectionalDistFieldPrecisionInfo.Scale);
  setF(p, NVSDK_NGX_DLSSG_Parameter_MinRelativeLinearDepthObjectSeparation,
       o.minRelativeLinearDepthObjectSeparation);
  setSubrect(p, NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectBaseX,
             NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectBaseY,
             NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectWidth,
             NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectHeight,
             o.backbufferSubrectBase.X, o.backbufferSubrectBase.Y, o.backbufferSubrectSize.Width,
             o.backbufferSubrectSize.Height);
  setSubrect(p, NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectBaseX,
             NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectBaseY,
             NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectWidth,
             NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectHeight,
             o.outputInterpSubrectBase.X, o.outputInterpSubrectBase.Y, o.outputInterpSubrectSize.Width,
             o.outputInterpSubrectSize.Height);
  setSubrect(p, NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectBaseX,
             NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectBaseY,
             NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectWidth,
             NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectHeight,
             o.outputRealSubrectBase.X, o.outputRealSubrectBase.Y, o.outputRealSubrectSize.Width,
             o.outputRealSubrectSize.Height);
}

void fillEvalResources(NVSDK_NGX_Parameter* p, const NVSDK_NGX_D3D12_DLSSG_Eval_Params& e) {
  setResource(p, NVSDK_NGX_DLSSG_Parameter_Backbuffer, e.pBackbuffer);
  setResource(p, NVSDK_NGX_DLSSG_Parameter_MVecs, e.pMVecs);
  setResource(p, NVSDK_NGX_DLSSG_Parameter_Depth, e.pDepth);
  setResource(p, NVSDK_NGX_DLSSG_Parameter_HUDLess, e.pHudless);
  setResource(p, NVSDK_NGX_DLSSG_Parameter_UI, e.pUI);
  setResource(p, NVSDK_NGX_DLSSG_Parameter_UIAlpha, e.pUIAlpha);
  setResource(p, NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField, e.pBidirectionalDistortionField);
  setResource(p, NVSDK_NGX_DLSSG_Parameter_OutputInterpolated, e.pOutputInterpFrame);
  setResource(p, NVSDK_NGX_DLSSG_Parameter_OutputReal, e.pOutputRealFrame);
  setResource(p, NVSDK_NGX_DLSSG_Parameter_OutputDisableInterpolation, e.pOutputDisableInterpolation);
}

class MfgProvider final : public NgxProvider {
 public:
  NgxProviderKind kind() const override { return NgxProviderKind::MfgUnlocker; }

  bool activate(const NgxProviderConfig& config, std::string& error) override {
    if (config.channel != NgxChannel::D3D12) {
      error = "vdlssg: provider mfg: the Vulkan NGX channel is not implemented (D3D12 only)";
      return false;
    }
    if (!config.device) {
      error = "vdlssg: NGX needs a device";
      return false;
    }
    if (active_) return true;
    logEnabled_ = config.log;
    device_ = config.device;

    // 1. Pick and load the provider DLL (discovery + inspection + mapped identity re-check).
    if (!loadProvider(config, error)) return false;

    // 2. The adapter must be an RTX 20/30 card; this both verifies the LUID in NVAPI and feeds
    //    ampere_gpu the LUID every later program publication is bound to.
    if (logEnabled_) ampere_gpu::SetLogCallback(&ampereLog);  // FGLOG lines need g_logEnabled
    if (!ampere_gpu::ObserveD3D12Device(device_)) {
      error = "vdlssg: provider mfg: the D3D12 device is not an RTX 20/30 (SM86) adapter (" +
              describeAmpereFailure() + ")";
      return false;
    }

    // 3. Announce RTX 20/30 to the provider image, then retarget its program descriptors from
    //    Ada/sm_89 to Ampere/sm_86. The declaration rewrites NVSDK_NGX_GetGPUArchitecture and the
    //    GetFeatureRequirements record in memory; PatchProvider builds the SM86 PTX programs into
    //    fresh read-only allocations and publishes them over the provider's descriptor table.
    if (!ampere_provider_arch::DetectAndArm()) {
      error = "vdlssg: provider mfg: ampere_provider_arch could not detect an RTX 20/30 GPU "
              "via NVAPI (no RTX adapter armed)";
      return false;
    }
    const auto declared = ampere_provider_arch::Declare(module_);
    if (declared != ampere_provider_arch::Outcome::eDeclared &&
        declared != ampere_provider_arch::Outcome::eAlreadyDeclared) {
      error = std::string("vdlssg: provider mfg: Ampere provider declaration failed (") +
              ampere_provider_arch::OutcomeName(declared) + ")";
      return false;
    }
    // The provider's DLSS-G count gate rejects generated counts above 1 on non-Ada devices.
    // Extending it to the bounded 5-frame path is what makes 3x..6x possible on Ampere; a
    // provider without the known gate still runs, just limited to the native capability.
    countLimitExtended_ = ampere_device_gate::ExtendProviderCountLimit(module_);
    if (logEnabled_) {
      logMfg("device count gate: %s",
             countLimitExtended_ ? "extended to generated count 5" : "not found; keeping native max");
    }
    if (!ampere_gpu::PatchProvider(module_, selected_.path.c_str())) {
      error = "vdlssg: provider mfg: SM86 program preparation failed for " + narrow(selected_.path) +
              " (" + describeAmpereFailure() + ")";
      return false;
    }
    if (!ampere_gpu::BindProvider(module_)) {
      error = "vdlssg: provider mfg: binding the prepared provider failed (" +
              describeAmpereFailure() + ")";
      return false;
    }

    // 4. Init the provider itself (it is the NGX runtime for this channel) on the session's
    //    device. The provider fills our host-owned capability parameter object.
    wchar_t tempPath[MAX_PATH] = {};
    const DWORD tempLen = GetTempPathW(MAX_PATH, tempPath);
    std::wstring temp = tempLen ? std::wstring(tempPath, tempLen) : std::wstring(L".");
    capabilities_.Reset();
    // Project id: the runtime sends 0x24480451 to the provider's Init_Ext (DirectProvider).
    const unsigned long long projectId = kMfgProjectId;
    NVSDK_NGX_FeatureCommonInfo common{};
    // PathListInfo tells the runtime where to look for the feature provider DLL. Without it the
    // runtime only checks the app folder and the model cache, then falls back to the DriverStore's
    // own nvngx_dlssg.dll instead of the patched provider loaded above. InternalData must point at
    // a readable wide string (the stock shim passes L"").
    std::wstring providerDir;
    if (!selected_.path.empty()) {
      const size_t slash = selected_.path.find_last_of(L"\\/");
      if (slash != std::wstring::npos) providerDir = selected_.path.substr(0, slash);
    }
    std::vector<std::wstring> searchDirs;
    if (!providerDir.empty()) searchDirs.push_back(providerDir);
    if (!config.proxyDir.empty() && config.proxyDir != providerDir) searchDirs.push_back(config.proxyDir);
    std::vector<const wchar_t*> pathPtrs;
    for (const auto& d : searchDirs) pathPtrs.push_back(d.c_str());
    static const wchar_t kInternalData[] = L"";
    common.PathListInfo.Path = pathPtrs.empty() ? nullptr : pathPtrs.data();
    common.PathListInfo.Length = unsigned(pathPtrs.size());
    common.InternalData = reinterpret_cast<NVSDK_NGX_FeatureCommonInfo_Internal*>(
        const_cast<wchar_t*>(kInternalData));
    NVSDK_NGX_Result r;
    // Calls made through the driver runtime's exports must be identified as the runtime's own
    // (the provider's Init checks the caller header). Scoped to this thread and restored after.
    const HMODULE previousRuntime = gActiveRuntime;
    if (usingRuntime_) gActiveRuntime = runtime_;
    unsigned exceptionCode = 0;
    // The runtime's Init_Ext identifies its caller through RtlPcToFileHeader / GetModuleHandleEx;
    // those run on this thread inside the runtime, and gActiveRuntime marks them as the runtime.
    r = GuardedInitExt(exports_.initExt, projectId, temp.c_str(), device_, NVSDK_NGX_Version_API,
                       &common, &exceptionCode);
    gActiveRuntime = previousRuntime;
    if (exceptionCode) {
      {
        auto* base = reinterpret_cast<unsigned char*>(module_);
        unsigned long long faultRva = 0;
        unsigned long long runtimeRva = 0;
        if (gFaultAddress) {
          faultRva = reinterpret_cast<uintptr_t>(gFaultAddress) - reinterpret_cast<uintptr_t>(module_);
          runtimeRva = reinterpret_cast<uintptr_t>(gFaultAddress) - reinterpret_cast<uintptr_t>(runtime_);
        }
        logMfg("Init_Ext faulted code=0x%08x moduleBase=%p rva=%llx runtimeBase=%p rva=%llx", exceptionCode, base,
               faultRva, reinterpret_cast<void*>(runtime_), runtimeRva);
      }
      error = "vdlssg: provider mfg: Init_Ext faulted inside the NGX runtime";
      return false;
    }
    if (NVSDK_NGX_FAILED(r)) {
      error = "vdlssg: provider mfg: NVSDK_NGX_D3D12_Init_Ext " + describeResult("Init_Ext", r);
      return false;
    }
    initialized_ = true;

    NVSDK_NGX_Parameter* cap = &capabilities_;
    if (exports_.getCapabilities) {
      // Normal host path: the runtime's GetCapabilityParameters allocates the capability object
      // and populates it itself. Provider PopulateParameters_Impl refuses non-runtime callers, so
      // this is the only supported way to fill it when the runtime is the provider's driver.
      r = exports_.getCapabilities(&cap);
      if (NVSDK_NGX_FAILED(r) || !cap) {
        error = "vdlssg: provider mfg: NVSDK_NGX_D3D12_GetCapabilityParameters " +
                describeResult("GetCapabilityParameters", r);
        return false;
      }
      runtimeCapabilities_ = cap;
    } else {
      if (exports_.allocateParameters) {
        r = exports_.allocateParameters(&cap);
        if (NVSDK_NGX_FAILED(r) || !cap) {
          error = "vdlssg: provider mfg: NVSDK_NGX_D3D12_AllocateParameters " +
                  describeResult("AllocateParameters", r);
          return false;
        }
        runtimeCapabilities_ = cap;
        logMfg("activate: runtime capabilities allocated %p", reinterpret_cast<void*>(cap));
      }
      {
        const HMODULE previousRuntime2 = gActiveRuntime;
        if (usingRuntime_) gActiveRuntime = runtime_;
        r = exports_.populate(cap);
        gActiveRuntime = previousRuntime2;
      }
      if (NVSDK_NGX_FAILED(r)) {
        error = "vdlssg: provider mfg: NVSDK_NGX_D3D12_PopulateParameters_Impl " +
                describeResult("PopulateParameters_Impl", r);
        return false;
      }
    }
    // Capability bootstrap (MFG-Unlocker PublishStartupCapabilities): the runtime reports the
    // Ampere device maximum (1) even though the patched provider accepts up to 5 generated
    // frames. Publish the extended maximum on the same parameter object the host reads back.
    if (countLimitExtended_) {
      constexpr uint32_t kExtendedMaxGenerated = 5;  // 6x: 5 generated frames per real frame
      cap->Set(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, kExtendedMaxGenerated);
      cap->Set(NVSDK_NGX_Parameter_FrameGeneration_Available, 1u);
    }
    int maxInterp = 1;
    if (!NVSDK_NGX_FAILED(cap->Get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &maxInterp)) &&
        maxInterp > 0) {
      multiFrameCountMax_ = uint32_t(maxInterp);
    } else {
      // Optional parameter: without it only the plain 2x midpoint is safe to ask for.
      multiFrameCountMax_ = 1;
    }
    if (countLimitExtended_ && multiFrameCountMax_ < 5) {
      // The parameter object refused the bootstrap write; do not advertise what it does not hold.
      logMfg("capability bootstrap did not stick (max=%u)", unsigned(multiFrameCountMax_));
    }
    active_ = true;
    if (logEnabled_) {
      logMfg("activated %ls (version %s, LUID 0x%016llX, multiFrameCountMax=%u, ngx=0x%08x)",
             selected_.path.c_str(), describeVersion(selected_.version).c_str(),
             static_cast<unsigned long long>(ampere_gpu::AdapterLuid()),
             unsigned(multiFrameCountMax_), unsigned(NVSDK_NGX_Result_Success));
    }
    return true;
  }

  void deactivate() override {
    if (feature_.handle && exports_.releaseFeature) {
      exports_.releaseFeature(feature_.handle);
    }
    feature_ = NgxDlssgFeature{};
    if (createParams_ && exports_.destroyParameters) {
      exports_.destroyParameters(createParams_);
    }
    createParams_ = nullptr;
    if (runtimeCapabilities_ && exports_.destroyParameters) {
      exports_.destroyParameters(runtimeCapabilities_);
    }
    runtimeCapabilities_ = nullptr;
    if (initialized_ && exports_.shutdown1) {
      exports_.shutdown1(device_);
      initialized_ = false;
    }
    active_ = false;
  }

  uint32_t multiFrameCountMax() override { return multiFrameCountMax_; }
  NVSDK_NGX_Parameter* capabilities() override {
    return runtimeCapabilities_ ? runtimeCapabilities_ : &capabilities_;
  }
  bool capabilitiesHostOwned() const override { return true; }

  bool createFeature(ID3D12GraphicsCommandList* list, uint32_t width, uint32_t height,
                      DXGI_FORMAT backbufferFormat, NgxDlssgFeature& out,
                      std::string& error) override {
    out = NgxDlssgFeature{};
    if (!active_) {
      error = "vdlssg: provider mfg: activate() must run before createFeature()";
      return false;
    }
    if (feature_.handle) {
      error = "vdlssg: provider mfg: one feature per provider is supported";
      return false;
    }
    // The host-owned table carries the eval parameters later; the create parameters go through
    // the runtime's own parameter object when the runtime is the call path (its CreateFeature
    // reads keys from that object). Without a runtime the host table itself is used.
    std::unique_ptr<HostNgxParameter> host(new HostNgxParameter());
    struct KeyUI { const char* key; unsigned value; };
    const KeyUI keys[] = {
        {NVSDK_NGX_Parameter_CreationNodeMask, 1u},
        {NVSDK_NGX_Parameter_VisibilityNodeMask, 1u},
        {NVSDK_NGX_Parameter_Width, width},
        {NVSDK_NGX_Parameter_Height, height},
        {NVSDK_NGX_DLSSG_Parameter_BackbufferFormat, unsigned(backbufferFormat)},
        {NVSDK_NGX_DLSSG_Parameter_InternalWidth, width},
        {NVSDK_NGX_DLSSG_Parameter_InternalHeight, height},
        {NVSDK_NGX_DLSSG_Parameter_DynamicResolution, 0u},
    };
    for (const KeyUI& k : keys) host->Set(k.key, k.value);
    NVSDK_NGX_Parameter* useParams = host.get();
    NVSDK_NGX_Parameter* runtimeParams = nullptr;
    if (exports_.allocateParameters && runtimeCapabilities_) {
      if (!NVSDK_NGX_FAILED(exports_.allocateParameters(&runtimeParams)) && runtimeParams) {
        for (const KeyUI& k : keys) runtimeParams->Set(k.key, k.value);
        useParams = runtimeParams;
      }
    }
    NVSDK_NGX_Handle* handle = nullptr;
    const HMODULE previousRuntime = gActiveRuntime;
    if (usingRuntime_) gActiveRuntime = runtime_;
    const NVSDK_NGX_Result r = exports_.createFeature(list, NVSDK_NGX_Feature_FrameGeneration, useParams, &handle);
    gActiveRuntime = previousRuntime;
    if (NVSDK_NGX_FAILED(r) || !handle) {
      if (runtimeParams && exports_.destroyParameters) exports_.destroyParameters(runtimeParams);
      error = "vdlssg: provider mfg: CreateFeature " + describeResult("CreateFeature", r);
      return false;
    }
    // Keep the runtime create parameter object alive until the feature is released (the
    // provider may still reference it), and destroy it on deactivate.
    if (runtimeParams) {
      if (createParams_ && exports_.destroyParameters) exports_.destroyParameters(createParams_);
      createParams_ = runtimeParams;
    }
    feature_.handle = handle;
    feature_.params = host.release();
    out = feature_;
    return true;
  }

  void releaseFeature(NgxDlssgFeature& feature) override {
    if (feature.handle && exports_.releaseFeature) exports_.releaseFeature(feature.handle);
    if (feature.params) delete feature.params;
    feature = NgxDlssgFeature{};
  }

  NVSDK_NGX_Result evaluate(ID3D12GraphicsCommandList* list, NgxDlssgFeature& feature,
                            NVSDK_NGX_D3D12_DLSSG_Eval_Params& eval,
                            NVSDK_NGX_DLSSG_Opt_Eval_Params& opt) override {
    if (!feature.handle || !feature.params || !exports_.evaluateFeature) {
      return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    }
    NVSDK_NGX_Parameter* p = feature.params;
    fillEvalResources(p, eval);
    fillEvalOptions(p, opt);
    return exports_.evaluateFeature(list, feature.handle, p, nullptr);
  }

 private:
  bool loadProvider(const NgxProviderConfig& config, std::string& error) {
    if (module_) {
      error = "vdlssg: provider mfg: a previous provider module is still loaded";
      return false;
    }
    std::vector<std::wstring> candidates;
    if (!mfgCollectProviderCandidates(config.proxyDir, candidates)) {
      error = "vdlssg: provider mfg: no provider candidates under " + narrow(config.proxyDir);
      return false;
    }
    if (config.log) {
      logMfg("%u candidate(s) under %ls", unsigned(candidates.size()), config.proxyDir.c_str());
    }
    MfgCandidatePick pick;
    for (const std::wstring& path : candidates) {
      MfgCandidate candidate;
      if (!mfgInspectProvider(path, candidate)) continue;
      if (!pick.valid || mfgVersionRank(candidate.version) > mfgVersionRank(pick.version)) {
        pick.valid = true;
        pick.path = candidate.path;
        pick.version = candidate.version;
      }
    }
    if (!pick.valid) {
      error = "vdlssg: provider mfg: no candidate under " + narrow(config.proxyDir) +
              " passed identity/version inspection";
      return false;
    }
    if (config.log) {
      logMfg("selected %ls (version %s)", pick.path.c_str(), describeVersion(pick.version).c_str());
    }
    module_ = LoadLibraryW(pick.path.c_str());
    if (!module_) {
      char buf[256];
      std::snprintf(buf, sizeof(buf), "LoadLibraryW(%ls) failed (error %lu)", pick.path.c_str(),
                    static_cast<unsigned long>(GetLastError()));
      error = std::string("vdlssg: provider mfg: ") + buf;
      return false;
    }
    if (!mfgMappedProviderMatches(module_, pick.version)) {
      FreeLibrary(module_);
      module_ = nullptr;
      error = "vdlssg: provider mfg: mapped provider does not match the inspected identity/version";
      return false;
    }
    if (!exports_.resolve(module_)) {
      FreeLibrary(module_);
      module_ = nullptr;
      exports_ = ProviderExports{};
      error = "vdlssg: provider mfg: provider lacks one of the D3D12 NGX exports (Init, Init_Ext, "
              "PopulateParameters_Impl, CreateFeature, EvaluateFeature, ReleaseFeature, Shutdown1)";
      return false;
    }
    selected_ = pick;
    // The provider's Init_Ext only serves calls identified as coming from NGX's runtime
    // (`_nvngx.dll`). Load the driver runtime and make its exports the call path; when no runtime
    // is installed, keep the provider's own exports and report the provider's refusal.
    runtime_ = mfgLoadDriverRuntime(&runtimePath_);
    if (config.log) logMfg("driver runtime lookup: %p path=%ls lastError=%lu", runtime_,
                           runtimePath_.c_str(), static_cast<unsigned long>(GetLastError()));
    if (runtime_) {
      // Snapshot the untouched IAT slots: these are exactly what the provider calls today, so the
      // thunk that calls them keeps the original behaviour. The untouched slot holds the kernel32
      // export address; a fresh GetProcAddress(kernel32) can differ (forwarder stub) and calling it
      // from the thunk faulted with 0xC0000005, so the slot value itself is the original to keep.
      {
        auto* base = reinterpret_cast<unsigned char*>(module_);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        const auto dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        const auto* imports = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
        const auto resolveSlot = [&](const char* sym) -> void* {
          for (size_t i = 0; i < dir.Size / sizeof(*imports) && imports[i].Name; ++i) {
            const auto& imp = imports[i];
            if (!imp.FirstThunk || !imp.OriginalFirstThunk) continue;
            for (size_t j = 0; j < 16384; ++j) {
              const size_t nameAt = size_t(imp.OriginalFirstThunk) + j * 8;
              const size_t slotAt = size_t(imp.FirstThunk) + j * 8;
              const auto value = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + nameAt)->u1.AddressOfData;
              if (!value) break;
              if (IMAGE_SNAP_BY_ORDINAL64(value)) continue;
              if (std::memcmp(base + value + 2, sym, std::strlen(sym) + 1) != 0) continue;
              return *reinterpret_cast<void* const*>(base + slotAt);
            }
          }
          return nullptr;
        };
        const void* slotPc = resolveSlot("RtlPcToFileHeader");
        const void* slotExA = resolveSlot("GetModuleHandleExA");
        const void* slotExW = resolveSlot("GetModuleHandleExW");
        gOriginalPcToHeader = reinterpret_cast<PcToHeaderFn>(const_cast<void*>(slotPc));
        gOriginalHandleExA = reinterpret_cast<HandleExAFn>(const_cast<void*>(slotExA));
        gOriginalHandleExW = reinterpret_cast<HandleExWFn>(const_cast<void*>(slotExW));
      }
      ProviderExports runtimeExports{};
      const bool redirected =
          gOriginalPcToHeader && gOriginalHandleExA && gOriginalHandleExW &&
          InstallImportSlot(module_, "RtlPcToFileHeader", reinterpret_cast<void*>(gOriginalPcToHeader),
                            reinterpret_cast<void*>(&RuntimeCallerHeader)) &&
          InstallImportSlot(module_, "GetModuleHandleExA", reinterpret_cast<void*>(gOriginalHandleExA),
                            reinterpret_cast<void*>(&RuntimeHandleExA)) &&
          InstallImportSlot(module_, "GetModuleHandleExW", reinterpret_cast<void*>(gOriginalHandleExW),
                            reinterpret_cast<void*>(&RuntimeHandleExW)) &&
          ReadRuntimeD3d12Exports(runtime_, runtimeExports);
      if (redirected) {
        runtimeExports.populate = exports_.populate;  // the provider's own PopulateParameters_Impl
        exports_ = runtimeExports;
        usingRuntime_ = true;
        if (config.log) logMfg("driver runtime %ls loaded and redirected", runtimePath_.c_str());
      } else if (config.log) {
        logMfg("driver runtime %ls present but the caller redirection failed; calling the provider directly",
               runtimePath_.c_str());
      }
    }
    return true;
  }

  HMODULE module_ = nullptr;
  HMODULE runtime_ = nullptr;
  std::wstring runtimePath_;
  bool usingRuntime_ = false;
  MfgCandidatePick selected_;
  ProviderExports exports_{};
  HostNgxParameter capabilities_;
  NVSDK_NGX_Parameter* runtimeCapabilities_ = nullptr;
  NVSDK_NGX_Parameter* createParams_ = nullptr;
  ID3D12Device* device_ = nullptr;
  NgxDlssgFeature feature_{};
  uint32_t multiFrameCountMax_ = 1;
  bool countLimitExtended_ = false;
  bool logEnabled_ = false;
  bool initialized_ = false;
  bool active_ = false;
};

}  // namespace

std::unique_ptr<NgxProvider> createMfgProvider() {
  return std::unique_ptr<NgxProvider>(new MfgProvider());
}

}  // namespace vdlssg
