// Detour DLL for a release-time fault (0xC0000374 / 0xC0000005) in the SR teardown.
//
// Rewrites the code of the OpenProcessToken / CloseHandle pair is out of scope; the interesting
// calls are the NGX ones, which the vendor runtime resolves itself. So this DLL watches the SHIPPED
// plugin's exports instead -- the plugin calls nvngx through its own exports, and the SR session's
// destruction runs inside vdlssg.dll -- and the paths that matter are the ones that hand NGX back:
//
//   NVSDK_NGX_D3D12_ReleaseFeature  (nvngx_dlss / _nvngx.dll)
//   NVSDK_NGX_Shutdown1             (same dll)
//   CloseHandle                     (kernelbase)
//
// Each is logged before and after. Whichever has a "before" without its "after" is the call whose
// return corrupted the heap.
//
// Build:  cmd /c build_interpose.bat   (static CRT: no VC runtime in the host)
// Inject: python _interpose_run.py <script> [args]
// Log:    INTERPOSE_LOG

#define NOMINMAX
#include <windows.h>

#include <stdio.h>
#include <string.h>

namespace {

FILE* g_log = nullptr;

void Line(const char* fmt, ...) {
  if (!g_log) return;
  va_list args;
  va_start(args, fmt);
  vfprintf(g_log, fmt, args);
  va_end(args);
  fputc('\n', g_log);
  fflush(g_log);
}

// ---------------------------------------------------------------- named import patching
//
// Replace every import of `name` in `module` with `target`; the original stays in the IAT entry of
// the replacement's closure (one module per name is enough here: NGX is imported once, by the dll
// that owns the feature).

void* PatchOne(HMODULE module, const char* name, void* target, int* hits) {
  auto* base = reinterpret_cast<unsigned char*>(module);
  auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
  auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
  for (; desc->Name; ++desc) {
    auto* thunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->FirstThunk);
    for (; thunk->u1.Function; ++thunk) {
      if (thunk->u1.Ordinal & IMAGE_ORDINAL_FLAG) continue;
      auto* byName = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + thunk->u1.AddressOfData);
      if (strcmp(reinterpret_cast<const char*>(byName->Name), name) != 0) continue;
      void** slot = reinterpret_cast<void**>(&thunk->u1.Function);
      void* original = *slot;
      DWORD old = 0;
      if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return nullptr;
      *slot = target;
      VirtualProtect(slot, sizeof(void*), old, &old);
      ++*hits;
      Line("patch %s in %p (slot %p, was %p)", name, module, slot, original);
      return original;
    }
  }
  return nullptr;
}

// ---------------------------------------------------------------- NGX / kernel hooks

using ReleaseFeatureFn = void(void*);
using ShutdownFn = int(void*, void*);
using CloseFn = int(void*);

ReleaseFeatureFn* g_realReleaseFeature = nullptr;
ShutdownFn* g_realShutdown = nullptr;
CloseFn* g_realClose = nullptr;
void* g_ngx = nullptr;

void Hooked_ReleaseFeature(void* feature) {
  Line("> NVSDK_NGX_D3D12_ReleaseFeature feature=%p", feature);
  if (g_realReleaseFeature) (*g_realReleaseFeature)(feature);
  Line("< NVSDK_NGX_D3D12_ReleaseFeature feature=%p", feature);
}

int Hooked_Shutdown(void* device, void* project) {
  Line("> NVSDK_NGX_Shutdown1 device=%p", device);
  int result = g_realShutdown ? (*g_realShutdown)(device, project) : 0;
  Line("< NVSDK_NGX_Shutdown1 device=%p result=%d", device, result);
  return result;
}

int Hooked_Close(void* handle) {
  Line("> CloseHandle %p", handle);
  int result = g_realClose ? (*g_realClose)(handle) : 0;
  Line("< CloseHandle %p result=%d", handle, result);
  return result;
}

void InstallIn(HMODULE module) {
  int hits = 0;
  if (auto orig = PatchOne(module, "NVSDK_NGX_D3D12_ReleaseFeature",
                           reinterpret_cast<void*>(&Hooked_ReleaseFeature), &hits))
    g_realReleaseFeature = reinterpret_cast<ReleaseFeatureFn*>(orig);
  if (auto orig = PatchOne(module, "NVSDK_NGX_Shutdown1",
                           reinterpret_cast<void*>(&Hooked_Shutdown), &hits))
    g_realShutdown = reinterpret_cast<ShutdownFn*>(orig);
  int closeHits = 0;
  if (auto orig = PatchOne(module, "CloseHandle", reinterpret_cast<void*>(&Hooked_Close), &closeHits))
    g_realClose = reinterpret_cast<CloseFn*>(orig);
  Line("installed in %p: ngx hits=%d close hits=%d", module, hits, closeHits);
}

}  // namespace

extern "C" __declspec(dllexport) void InterposeEnable(const char* logPath) {
  fopen_s(&g_log, logPath ? logPath : "interpose.log", "w");
  Line("interpose enabled pid=%lu", GetCurrentProcessId());
}

// Called from the host once the plugin and the proxy are loaded: both import the NGX entry points.
extern "C" __declspec(dllexport) int InterposeWatch() {
  int modules = 0;
  const char* names[] = {"vdlssg.dll", "_nvngx.dll", "nvngx_dlss.dll"};
  for (const char* name : names) {
    if (HMODULE module = GetModuleHandleA(name)) {
      InstallIn(module);
      ++modules;
    } else {
      Line("%s not loaded", name);
    }
  }
  return modules;
}
