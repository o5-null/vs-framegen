// Internal seam between the MFG-Unlocker style provider implementation files:
//   - ngx_provider_mfg_runtime.cpp: logging, export resolution, the runtime-caller IAT
//     redirection and the provider Init_Ext guard;
//   - ngx_provider_mfg_params.cpp: DLSS-G evaluation parameter marshalling;
//   - ngx_provider_mfg.cpp: the MfgProvider class itself.
#pragma once
#include "engines/ngx/ngx_provider.h"
#include "engines/ngx/ngx_provider_mfg.h"
#include <Windows.h>
#include <d3d12.h>
#include <string>

namespace vdlssg {

std::string narrow(const std::wstring& wide);
std::string describeVersion(const MfgProviderVersion& version);
void logMfg(const char* format, ...);
// Bridges ampere_gpu's UTF-8 log callback into the vs-fg log sink.
void ampereLog(const char* message);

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

  bool resolve(HMODULE module);
};

// Reads the D3D12 exports the runtime's Init_Ext path forwards to.
bool ReadRuntimeD3d12Exports(HMODULE runtime, ProviderExports& out);

// Runs the provider Init_Ext under SEH so a fault inside the driver runtime is reported instead
// of killing the host; returns the NGX result, or sets exceptionCode on a fault.
NVSDK_NGX_Result GuardedInitExt(PfnInitExt fn, unsigned long long projectId, const wchar_t* temp,
                                ID3D12Device* device, NVSDK_NGX_Version version,
                                const NVSDK_NGX_FeatureCommonInfo* common, unsigned* exceptionCode);

// Address inside the driver runtime where the last GuardedInitExt faulted (null when none).
PVOID MfgLastFaultAddress() noexcept;

std::string describeResult(const char* stage, NVSDK_NGX_Result result);
std::string describeAmpereFailure();

// Bounded IAT redirection inside the provider image for RtlPcToFileHeader / GetModuleHandleExA/W:
// the replacements only rewrite the caller header while a MfgRuntimeScope marks the current
// thread as running the provider on the driver runtime's behalf (the provider's Init_Ext gate
// requires a caller module whose file name starts with "nvngx").
bool mfgInstallRuntimeCallerRedirection(HMODULE provider);
class MfgRuntimeScope {
 public:
  explicit MfgRuntimeScope(HMODULE runtime) noexcept;
  ~MfgRuntimeScope() noexcept;
  MfgRuntimeScope(const MfgRuntimeScope&) = delete;
  MfgRuntimeScope& operator=(const MfgRuntimeScope&) = delete;

 private:
  HMODULE previous_ = nullptr;
};

// One NVSDK_NGX_*_Opt_Eval_Params / Eval_Params -> NVSDK_NGX_Parameter, key for key, following
// the order and conversions of NGX_D3D12_EVALUATE_DLSSG.
void fillEvalOptions(NVSDK_NGX_Parameter* p, const NVSDK_NGX_DLSSG_Opt_Eval_Params& o);
void fillEvalResources(NVSDK_NGX_Parameter* p, const NVSDK_NGX_D3D12_DLSSG_Eval_Params& e);

}  // namespace vdlssg
