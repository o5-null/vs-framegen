// MFG-Unlocker provider: candidate scanning and identity/version inspection.
//
// Nothing here executes the candidate: the file is mapped read-only and inspected as a PE image
// (export table) plus its version resource and Authenticode signer. The rules follow
// MFG-Unlocker's dlssg_provider_policy.h and dlssg_provider_selection.cpp:
//   - identity: exports NVSDK_NGX_D3D12_PopulateDeviceParameters_Impl (owned, not a forwarder) and
//     does NOT export NVSDK_NGX_DirectSR_Create (that is a DLSS 5 SR provider)
//   - version: VS_FIXEDFILEINFO (FileVersion) is one of the 16 310.x builds that passed the
//     Ampere/Ada provider layout validation
//   - signer: Authenticode verified against the Windows trust store, signer CN and O both
//     "NVIDIA Corporation"

#include "engines/ngx/ngx_provider_mfg.h"

#include <softpub.h>
#include <wincrypt.h>
#include <wintrust.h>

#include <algorithm>
#include <cstring>

namespace vdlssg {
namespace {

struct SupportedVersion {
  uint16_t major, minor, build;
};

// MFG-Unlocker dlssg_provider_policy.h kSupportedVersions; kept in the same order.
constexpr SupportedVersion kSupportedProviders[] = {
    {310, 1, 0},   {310, 2, 0},   {310, 2, 1},  {310, 3, 0},  {310, 4, 0},   {310, 5, 0},
    {310, 5, 2},   {310, 5, 3},   {310, 6, 0},  {310, 7, 0},  {310, 7, 128}, {310, 7, 129},
    {310, 8, 0},   {310, 9, 0},   {310, 9, 1},  {310, 9, 16},
};

constexpr char kPopulateDeviceParametersExport[] = "NVSDK_NGX_D3D12_PopulateDeviceParameters_Impl";
constexpr char kDirectSrCreateExport[] = "NVSDK_NGX_DirectSR_Create";

bool IsAmd64PeImage(const uint8_t* data, size_t bytes, const IMAGE_NT_HEADERS64*& ntOut,
                    const IMAGE_SECTION_HEADER*& sectionsOut) {
  if (!data || bytes < sizeof(IMAGE_DOS_HEADER) + sizeof(IMAGE_NT_HEADERS64)) return false;
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(data);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
      size_t(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > bytes) {
    return false;
  }
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(data + dos->e_lfanew);
  if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
      nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
      nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXPORT ||
      nt->FileHeader.SizeOfOptionalHeader < sizeof(IMAGE_OPTIONAL_HEADER64) ||
      nt->FileHeader.NumberOfSections == 0 || nt->FileHeader.NumberOfSections > 96) {
    return false;
  }
  const size_t sectionOffset = size_t(dos->e_lfanew) + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) +
                               nt->FileHeader.SizeOfOptionalHeader;
  const size_t sectionBytes = size_t(nt->FileHeader.NumberOfSections) * sizeof(IMAGE_SECTION_HEADER);
  if (sectionOffset > bytes || sectionBytes > bytes - sectionOffset) return false;
  ntOut = nt;
  sectionsOut = reinterpret_cast<const IMAGE_SECTION_HEADER*>(data + sectionOffset);
  return true;
}

// Maps an RVA to file bytes, returning null when the range is not backed by headers or a section.
const uint8_t* RvaToBytes(const uint8_t* data, size_t bytes, const IMAGE_NT_HEADERS64* nt,
                          const IMAGE_SECTION_HEADER* sections, uint32_t rva, size_t count) {
  if (rva < nt->OptionalHeader.SizeOfHeaders &&
      count <= size_t(nt->OptionalHeader.SizeOfHeaders) - rva) {
    return (size_t(rva) + count <= bytes) ? data + rva : nullptr;
  }
  for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
    const IMAGE_SECTION_HEADER& s = sections[i];
    if (rva < s.VirtualAddress) continue;
    const uint32_t offset = rva - s.VirtualAddress;
    if (offset > s.SizeOfRawData || count > size_t(s.SizeOfRawData) - offset) continue;
    const size_t fileAt = size_t(s.PointerToRawData) + offset;
    return (fileAt <= bytes && count <= bytes - fileAt) ? data + fileAt : nullptr;
  }
  return nullptr;
}

// True when a mapped (already loaded) image exports `name` as an owned function. Uses the mapped
// view; the callers already validated the module is one of ours.
bool ModuleExportsName(HMODULE module, const char* name) {
  const auto* base = reinterpret_cast<const uint8_t*>(module);
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
  if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
  const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
  if (!dir.VirtualAddress || dir.Size < sizeof(IMAGE_EXPORT_DIRECTORY)) return false;
  const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
  if (!exports->NumberOfNames || exports->NumberOfNames > 65536) return false;
  const auto* names =
      reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
  const auto* ordinals =
      reinterpret_cast<const WORD*>(base + exports->AddressOfNameOrdinals);
  const auto* functions =
      reinterpret_cast<const DWORD*>(base + exports->AddressOfFunctions);
  for (DWORD i = 0; i < exports->NumberOfNames; ++i) {
    const char* exported = reinterpret_cast<const char*>(base + names[i]);
    if (std::strcmp(exported, name) != 0) continue;
    if (ordinals[i] >= exports->NumberOfFunctions) return false;
    const DWORD target = functions[ordinals[i]];
    if (!target) return false;
    // Forwarded exports point inside the export directory; owned code lives outside it.
    return target < dir.VirtualAddress || target - dir.VirtualAddress >= dir.Size;
  }
  return false;
}

bool ReadVersionFromFile(const wchar_t* path, MfgProviderVersion& version) {
  DWORD ignored = 0;
  const DWORD size = GetFileVersionInfoSizeW(path, &ignored);
  if (size == 0) return false;
  std::vector<uint8_t> buffer(size);
  if (!GetFileVersionInfoW(path, 0, size, buffer.data())) return false;
  VS_FIXEDFILEINFO* fixed = nullptr;
  UINT len = 0;
  if (!VerQueryValueW(buffer.data(), L"\\", reinterpret_cast<void**>(&fixed), &len) || !fixed ||
      len < sizeof(VS_FIXEDFILEINFO) || fixed->dwSignature != VS_FFI_SIGNATURE) {
    return false;
  }
  version.major = HIWORD(fixed->dwFileVersionMS);
  version.minor = LOWORD(fixed->dwFileVersionMS);
  version.build = HIWORD(fixed->dwFileVersionLS);
  return true;
}

bool IsNvidiaSigned(const std::wstring& path) {
  WINTRUST_FILE_INFO subject{};
  subject.cbStruct = sizeof(subject);
  subject.pcwszFilePath = path.c_str();
  WINTRUST_DATA trust{};
  trust.cbStruct = sizeof(trust);
  trust.dwUIChoice = WTD_UI_NONE;
  trust.dwUnionChoice = WTD_CHOICE_FILE;
  trust.pFile = &subject;
  trust.dwStateAction = WTD_STATEACTION_VERIFY;
  // Local-only verification, like MFG-Unlocker: no network on a loader path, no revocation fetch.
  trust.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL | WTD_REVOCATION_CHECK_NONE;
  GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
  const LONG result = WinVerifyTrust(reinterpret_cast<HWND>(INVALID_HANDLE_VALUE), &action, &trust);
  bool nvidia = false;
  if (result == ERROR_SUCCESS) {
    auto* provider = WTHelperProvDataFromStateData(trust.hWVTStateData);
    auto* signer = provider ? WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0) : nullptr;
    if (signer && signer->csCertChain && signer->pasCertChain && signer->pasCertChain[0].pCert) {
      wchar_t commonName[256]{};
      wchar_t organization[256]{};
      nvidia =
          CertGetNameStringW(signer->pasCertChain[0].pCert, CERT_NAME_ATTR_TYPE, 0,
                             const_cast<char*>(szOID_COMMON_NAME), commonName,
                             DWORD(sizeof(commonName) / sizeof(wchar_t))) > 1 &&
          CertGetNameStringW(signer->pasCertChain[0].pCert, CERT_NAME_ATTR_TYPE, 0,
                             const_cast<char*>(szOID_ORGANIZATION_NAME), organization,
                             DWORD(sizeof(organization) / sizeof(wchar_t))) > 1 &&
          wcscmp(commonName, L"NVIDIA Corporation") == 0 &&
          wcscmp(organization, L"NVIDIA Corporation") == 0;
    }
  }
  trust.dwStateAction = WTD_STATEACTION_CLOSE;
  WinVerifyTrust(reinterpret_cast<HWND>(INVALID_HANDLE_VALUE), &action, &trust);
  return nvidia;
}

bool PeIdentityMatches(const uint8_t* data, size_t bytes) {
  const IMAGE_NT_HEADERS64* nt = nullptr;
  const IMAGE_SECTION_HEADER* sections = nullptr;
  if (!IsAmd64PeImage(data, bytes, nt, sections)) return false;
  const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
  if (!dir.VirtualAddress || dir.Size < sizeof(IMAGE_EXPORT_DIRECTORY)) return false;
  const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(
      RvaToBytes(data, bytes, nt, sections, dir.VirtualAddress, sizeof(IMAGE_EXPORT_DIRECTORY)));
  if (!exports || !exports->NumberOfNames || exports->NumberOfNames > 65536 ||
      !exports->NumberOfFunctions || exports->NumberOfFunctions > 65536) {
    return false;
  }
  const auto* names = reinterpret_cast<const DWORD*>(
      RvaToBytes(data, bytes, nt, sections, exports->AddressOfNames,
                 size_t(exports->NumberOfNames) * sizeof(DWORD)));
  const auto* ordinals = reinterpret_cast<const WORD*>(
      RvaToBytes(data, bytes, nt, sections, exports->AddressOfNameOrdinals,
                 size_t(exports->NumberOfNames) * sizeof(WORD)));
  const auto* functions = reinterpret_cast<const DWORD*>(
      RvaToBytes(data, bytes, nt, sections, exports->AddressOfFunctions,
                 size_t(exports->NumberOfFunctions) * sizeof(DWORD)));
  if (!names || !ordinals || !functions) return false;
  bool populate = false;
  bool directSr = false;
  for (DWORD i = 0; i < exports->NumberOfNames; ++i) {
    if (ordinals[i] >= exports->NumberOfFunctions || !functions[ordinals[i]]) return false;
    // Name must terminate inside the file-backed section, not just the mapping: forwarded or
    // truncated names cannot establish ownership.
    size_t length = 0;
    for (; length < 256; ++length) {
      const uint8_t* ch = RvaToBytes(data, bytes, nt, sections, names[i] + uint32_t(length), 1);
      if (!ch) return false;
      if (!*ch) break;
    }
    if (length == 256) return false;
    const char* name = reinterpret_cast<const char*>(
        RvaToBytes(data, bytes, nt, sections, names[i], length + 1));
    if (!name) return false;
    const DWORD target = functions[ordinals[i]];
    const bool owned = target < dir.VirtualAddress || target - dir.VirtualAddress >= dir.Size;
    if (std::strcmp(name, kPopulateDeviceParametersExport) == 0) {
      populate = owned && RvaToBytes(data, bytes, nt, sections, target, 1) != nullptr;
    }
    if (std::strcmp(name, kDirectSrCreateExport) == 0) directSr = true;
  }
  // DLSS-G provider identity: the device-parameter export, and not the DLSS 5 SR one.
  return populate && !directSr;
}

}  // namespace

bool mfgIsSupportedVersion(const MfgProviderVersion& version) {
  for (const SupportedVersion& s : kSupportedProviders) {
    if (version.major == s.major && version.minor == s.minor && version.build == s.build) {
      return true;
    }
  }
  return false;
}

uint64_t mfgVersionRank(const MfgProviderVersion& version) {
  return (uint64_t(version.major) << 32) | (uint64_t(version.minor) << 16) | uint64_t(version.build);
}

bool mfgCollectProviderCandidates(const std::wstring& proxyDir,
                                  std::vector<std::wstring>& candidates) {
  candidates.clear();
  if (proxyDir.empty()) return false;
  const DWORD attrs = GetFileAttributesW(proxyDir.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) return false;

  auto exists = [](const std::wstring& path) {
    const DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
  };
  auto add = [&](const std::wstring& path) {
    if (!exists(path)) return;
    for (const auto& existing : candidates) {
      if (_wcsicmp(existing.c_str(), path.c_str()) == 0) return;
    }
    candidates.push_back(path);
  };

  // 1. Provider placed directly in the engine pack folder.
  add(proxyDir + L"\\nvngx_dlssg.dll");

  // 2. MFG-Unlocker style mfg\ subfolder.
  {
    WIN32_FIND_DATAW entry{};
    HANDLE search = FindFirstFileW((proxyDir + L"\\mfg\\*.dll").c_str(), &entry);
    if (search != INVALID_HANDLE_VALUE) {
      do {
        if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
          add(proxyDir + L"\\mfg\\" + entry.cFileName);
        }
      } while (FindNextFileW(search, &entry));
      FindClose(search);
    }
  }

  // 3. MFG-Unlocker OTA model layout: versions\<numeric>\files\160_E658700.bin.
  struct OtaCandidate {
    unsigned long long number;
    std::wstring path;
  };
  std::vector<OtaCandidate> ota;
  {
    WIN32_FIND_DATAW entry{};
    HANDLE search = FindFirstFileW((proxyDir + L"\\versions\\*").c_str(), &entry);
    if (search != INVALID_HANDLE_VALUE) {
      do {
        if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
        if (entry.cFileName[0] == L'.') continue;
        const std::wstring name = entry.cFileName;
        if (name.size() > 20) continue;
        bool numeric = true;
        for (wchar_t c : name) {
          if (c < L'0' || c > L'9') {
            numeric = false;
            break;
          }
        }
        if (!numeric) continue;
        const std::wstring path =
            proxyDir + L"\\versions\\" + name + L"\\files\\160_E658700.bin";
        if (!exists(path)) continue;
        ota.push_back({std::wcstoull(name.c_str(), nullptr, 10), path});
      } while (FindNextFileW(search, &entry));
      FindClose(search);
    }
  }
  std::sort(ota.begin(), ota.end(), [](const OtaCandidate& a, const OtaCandidate& b) {
    return a.number != b.number ? a.number > b.number : a.path > b.path;
  });
  for (const OtaCandidate& c : ota) add(c.path);
  return true;
}

bool mfgInspectProvider(const std::wstring& path, MfgCandidate& out) {
  out = MfgCandidate{};
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(file, &size) || size.QuadPart < 4096 ||
      size.QuadPart > 512ll * 1024 * 1024) {
    CloseHandle(file);
    return false;
  }
  HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
  const uint8_t* data =
      mapping ? static_cast<const uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0))
              : nullptr;
  bool ok = false;
  if (data) {
    const size_t bytes = size_t(size.QuadPart);
    ok = PeIdentityMatches(data, bytes);
    UnmapViewOfFile(data);
  }
  if (mapping) CloseHandle(mapping);
  CloseHandle(file);
  if (!ok) return false;

  MfgProviderVersion version{};
  if (!ReadVersionFromFile(path.c_str(), version) || !mfgIsSupportedVersion(version)) return false;
  if (!IsNvidiaSigned(path)) return false;

  out.path = path;
  out.version = version;
  out.nvidiaSigned = true;
  return true;
}

bool mfgMappedProviderMatches(HMODULE module, const MfgProviderVersion& expected) {
  if (!module) return false;
  wchar_t mappedPath[MAX_PATH + 1]{};
  const DWORD length = GetModuleFileNameW(module, mappedPath, MAX_PATH + 1);
  if (!length || length >= MAX_PATH + 1) return false;
  MfgProviderVersion version{};
  if (!ReadVersionFromFile(mappedPath, version)) return false;
  if (mfgVersionRank(version) != mfgVersionRank(expected)) return false;
  return ModuleExportsName(module, kPopulateDeviceParametersExport) &&
         !ModuleExportsName(module, kDirectSrCreateExport);
}

}  // namespace vdlssg
