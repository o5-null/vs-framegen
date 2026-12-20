// Runtime plumbing of the MFG-Unlocker style NGX provider: logging, export resolution, the
// bounded runtime-caller IAT redirection and the provider Init_Ext guard.
#include "engines/ngx/ngx_provider_mfg_internal.h"
#include "engines/ngx/mfg/ampere_gpu.h"
#include "common/fg_log.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <type_traits>

namespace vdlssg {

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

// Snapshots the untouched import slots and installs the caller-rewriting thunks. The untouched
// slot holds the kernel32 export address; a fresh GetProcAddress(kernel32) can differ (forwarder
// stub) and calling it from the thunk faulted with 0xC0000005, so the slot value itself is the
// original to keep.
bool mfgInstallRuntimeCallerRedirection(HMODULE provider) {
  if (!provider) return false;
  auto* base = reinterpret_cast<unsigned char*>(provider);
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000)
    return false;
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
  if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
      nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
    return false;
  const auto dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (!dir.VirtualAddress || !dir.Size) return false;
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
  if (!slotPc || !slotExA || !slotExW) return false;
  gOriginalPcToHeader = reinterpret_cast<PcToHeaderFn>(const_cast<void*>(slotPc));
  gOriginalHandleExA = reinterpret_cast<HandleExAFn>(const_cast<void*>(slotExA));
  gOriginalHandleExW = reinterpret_cast<HandleExWFn>(const_cast<void*>(slotExW));
  return InstallImportSlot(provider, "RtlPcToFileHeader", reinterpret_cast<void*>(gOriginalPcToHeader),
                           reinterpret_cast<void*>(&RuntimeCallerHeader)) &&
         InstallImportSlot(provider, "GetModuleHandleExA", reinterpret_cast<void*>(gOriginalHandleExA),
                           reinterpret_cast<void*>(&RuntimeHandleExA)) &&
         InstallImportSlot(provider, "GetModuleHandleExW", reinterpret_cast<void*>(gOriginalHandleExW),
                           reinterpret_cast<void*>(&RuntimeHandleExW));
}
MfgRuntimeScope::MfgRuntimeScope(HMODULE runtime) noexcept {
  previous_ = gActiveRuntime;
  if (runtime) gActiveRuntime = runtime;
}
MfgRuntimeScope::~MfgRuntimeScope() noexcept { gActiveRuntime = previous_; }

bool ProviderExports::resolve(HMODULE module) {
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
PVOID MfgLastFaultAddress() noexcept { return gFaultAddress; }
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

}  // namespace vdlssg
