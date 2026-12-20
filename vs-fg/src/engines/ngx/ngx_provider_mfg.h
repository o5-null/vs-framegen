// MFG-Unlocker provider: candidate inspection helpers (header).
//
// The provider skeleton's offline-verifiable half: walking the pack folder for candidate provider
// DLLs, and inspecting each one without executing it (PE export identity, embedded
// VS_FIXEDFILEINFO version, Authenticode signer). Mirrors MFG-Unlocker's
// dlssg_provider_policy.h / dlssg_provider_selection.cpp.
#pragma once

#include <Windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace vdlssg {

struct MfgProviderVersion {
  uint16_t major = 0;
  uint16_t minor = 0;
  uint16_t build = 0;
};

struct MfgCandidate {
  std::wstring path;
  MfgProviderVersion version;
  bool nvidiaSigned = false;
};

struct MfgCandidatePick {
  bool valid = false;
  std::wstring path;
  MfgProviderVersion version;
  bool nvidiaSigned = false;
};

// True when the version triple is one MFG-Unlocker validates for the Ampere/Ada provider layout:
// 310.1.0 .. 310.9.16, the 16 builds listed in its dlssg_provider_policy.h table.
bool mfgIsSupportedVersion(const MfgProviderVersion& version);
uint64_t mfgVersionRank(const MfgProviderVersion& version);

// Fills `candidates` with provider DLL paths under `proxyDir`. Search order:
//   1. `proxyDir\nvngx_dlssg.dll` (provider placed directly in the engine pack folder)
//   2. `proxyDir\mfg\*.dll`      (MFG-Unlocker style subfolder)
//   3. `proxyDir\versions\<numeric>\files\160_E658700.bin`, newest first (MFG-Unlocker's OTA model
//      layout; a .bin there is the provider image).
// Returns false only when the proxyDir itself cannot be read; an empty list with true means the
// folder is there but holds nothing that looks like a provider.
bool mfgCollectProviderCandidates(const std::wstring& proxyDir,
                                  std::vector<std::wstring>& candidates);

// Inspects a provider image on disk without executing it: PA64 PE, exposes
// NVSDK_NGX_D3D12_PopulateDeviceParameters_Impl (owned, not forwarded) and not
// NVSDK_NGX_DirectSR_Create, embedded VS_FIXEDFILEINFO version is in the supported table, and the
// Authenticode signer is NVIDIA Corporation. Fills `out` only when all hold.
bool mfgInspectProvider(const std::wstring& path, MfgCandidate& out);

// Re-checks the mapped module: its file version resource matches `expected` and it still exposes
// the DLSS-G provider identity export. Used right after LoadLibraryW so a file swapped between
// inspection and load cannot slip through.
bool mfgMappedProviderMatches(HMODULE module, const MfgProviderVersion& expected);

// Loads the NVIDIA NGX runtime (`_nvngx.dll`) from the system/DriverStore, the way MFG-Unlocker
// does (adapter_discovery::DriverNgxRuntimePath). The DLSS-G provider's Init_Ext refuses callers
// that are not the runtime ("Error: Not called from NGX runtime"), so the second argument is the
// runtime module handle it expects to see as the caller. Returns nullptr when no driver runtime is
// installed. The module is deliberately pinned for the process lifetime.
HMODULE mfgLoadDriverRuntime(std::wstring* outPath);

}  // namespace vdlssg
