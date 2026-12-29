// The model DLL's sm_89 -> sm_86 unlock, split out of vfg_session.cpp.
//
// The hooks are written into the model DLL's import table only, never into the process at large, so
// this file has no state of its own beyond the saved real entry points and the pinned image below.

#include "engines/vfg/vfg_internal.h"

#include <windows.h>

#include <atomic>
#include <cstring>
#include <mutex>

namespace vfg {
namespace {

// ---------------------------------------------------------------- sm_89 -> sm_86 unlock
// The model ships SASS for sm_89 only; on Ampere it has to believe the device is 8.9 and its kernel images
// have to claim sm_86. Both hooks live in the model DLL's import table only, never in the process at large.

using CUmodule = void*;

using PfnGetAttr = int (*)(int*, int, int);
using PfnModuleLoad = int (*)(CUmodule*, const void*);

PfnGetAttr g_realGetAttr = nullptr;
PfnModuleLoad g_realLoad = nullptr;
std::atomic<int> g_patched{0};

// Keep this image mapped for the rest of the process.
// The hooks below are written into the model DLL's import table and point at code in here. VapourSynth unloads a
// plugin DLL together with its environment; if that happened, the model (whose LoadLibrary handle is never
// released) would keep import slots that no longer point at mapped code, and the saved real entry points would be
// gone with the image. Pinning costs one mapping and removes both hazards. Called from patchIat before the first
// slot is rewritten, so it also covers model DLLs mapped by an earlier environment.
void pinPluginImage() {
  static std::once_flag once;
  std::call_once(once, [] {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&pinPluginImage), &self);
  });
}

// How much of the image is safely readable: the loader is handed a pointer into the model's own buffer, whose
// length it never states. Walk committed regions instead of guessing.
size_t committedSpan(const void* image, size_t want) {
  size_t got = 0;
  const unsigned char* p = static_cast<const unsigned char*>(image);
  while (got < want) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(p + got, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT)
      break;
    const size_t room =
        static_cast<size_t>(static_cast<const unsigned char*>(mbi.BaseAddress) + mbi.RegionSize - (p + got));
    if (room == 0)
      break;
    got += room;
  }
  return got < want ? got : want;
}

// Retag every sm_89 marker in the fatbin: the ELF header's e_flags low byte, and the per-entry sm field.
int patchImage(const void* image) {
  if (!image)
    return 0;
  size_t cap = committedSpan(image, 64u << 20);
  if (cap < 64)
    return 0;
  unsigned char* p = const_cast<unsigned char*>(static_cast<const unsigned char*>(image));
  DWORD oldProt = 0;
  if (!VirtualProtect(p, cap, PAGE_READWRITE, &oldProt))
    return 0;
  int patched = 0;
  for (size_t i = 0; i + 64 < cap; i++) {
    if (p[i] == 0x7F && p[i + 1] == 'E' && p[i + 2] == 'L' && p[i + 3] == 'F') {
      uint32_t* flags = reinterpret_cast<uint32_t*>(p + i + 48);
      if ((*flags & 0xFF) == 89) {
        *flags = 0x00560556;  // sm_86, toolchain 5.6
        patched++;
      }
    }
    if (p[i] == 0x02 && p[i + 1] == 0x00 && p[i + 4] == 0x40 && p[i + 5] == 0x00) {
      uint32_t* sm = reinterpret_cast<uint32_t*>(p + i + 28);
      if (*sm == 89) {
        *sm = 86;
        patched++;
      }
    }
  }
  VirtualProtect(p, cap, oldProt, &oldProt);
  return patched;
}

int hookGetAttr(int* value, int attrib, int device) {
  const int rc = g_realGetAttr(value, attrib, device);
  // 75 = compute capability major, 76 = minor. Report 8.9 instead of 8.6; everything else untouched.
  if (rc == 0 && value && attrib == 76 && *value == 6)
    *value = 9;
  return rc;
}

int hookLoadData(CUmodule* module, const void* image) {
  patchImage(image);
  return g_realLoad(module, image);
}
}  // namespace

// Rewrite the nvcuda slots of one module's import table: the sm_89 -> sm_86 unlock hooks plus the
// prefix-reuse hooks from vfg_reuse.cpp (vfg_reuse.cpp disables itself if its symbols do not resolve).
int patchIat(HMODULE module) {
  if (!module)
    return 0;
  HMODULE nvcuda = GetModuleHandleW(L"nvcuda.dll");
  if (!nvcuda)
    return 0;
  void* fnAttr = reinterpret_cast<void*>(GetProcAddress(nvcuda, "cuDeviceGetAttribute"));
  void* fnLoad = reinterpret_cast<void*>(GetProcAddress(nvcuda, "cuModuleLoadData"));
  if (!fnAttr || !fnLoad)
    return 0;
  // Take the real entry points straight from nvcuda's exports instead of the import slot. A slot can already hold
  // the hook of an earlier load of this DLL (same image base after unload/reload) or a hook whose image is gone,
  // and copying either of those into g_real* would hand the hook a pointer that crashes on its first call.
  pinPluginImage();
  g_realGetAttr = reinterpret_cast<PfnGetAttr>(fnAttr);
  g_realLoad = reinterpret_cast<PfnModuleLoad>(fnLoad);
  reuseResolve();
  auto* base = reinterpret_cast<unsigned char*>(module);
  auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE)
    return 0;
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
  if (nt->Signature != IMAGE_NT_SIGNATURE)
    return 0;
  const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (!dir.VirtualAddress)
    return 0;
  auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
  int hits = 0;
  for (; imp->Name; imp++) {
    if (_stricmp(reinterpret_cast<const char*>(base + imp->Name), "nvcuda.dll") != 0)
      continue;
    auto* thunk =
        reinterpret_cast<IMAGE_THUNK_DATA*>(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
    auto* slot = reinterpret_cast<void**>(base + imp->FirstThunk);
    for (; thunk->u1.AddressOfData; thunk++, slot++) {
      if (IMAGE_SNAP_BY_ORDINAL(thunk->u1.Ordinal))
        continue;
      auto* byName = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + thunk->u1.AddressOfData);
      const char* name = reinterpret_cast<const char*>(byName->Name);
      void* replacement = nullptr;
      if (strcmp(name, "cuDeviceGetAttribute") == 0)
        replacement = reinterpret_cast<void*>(&hookGetAttr);
      else if (strcmp(name, "cuModuleLoadData") == 0)
        replacement = reinterpret_cast<void*>(&hookLoadData);
      else
        replacement = reuseHookFor(name);
      if (!replacement)
        continue;
      if (*slot == replacement) {
        // Already points at this image's hook (patched by an earlier environment): nothing to rewrite.
        hits++;
        continue;
      }
      DWORD oldProt = 0;
      if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt))
        continue;
      *slot = replacement;
      VirtualProtect(slot, sizeof(void*), oldProt, &oldProt);
      hits++;
    }
  }
  if (g_realGetAttr && g_realLoad)
    g_patched.store(1);
  return hits;
}

}  // namespace vfg
