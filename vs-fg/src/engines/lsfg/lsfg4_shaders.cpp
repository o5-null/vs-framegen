// lsfg4_shaders.cpp - extract LSFG 4.0 DXBC from Lossless.dll, translate with vkd3d, cache on disk.

#include "engines/lsfg/lsfg4_shaders.h"

#include "common/fg_log.h"

#include <windows.h>
#include <shlobj.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace lsfg {
namespace {

const char* const kCacheSchema = "lsfg4-shader-cache-v1";

std::string wideToUtf8(const std::wstring& wide) {
  if (wide.empty()) return std::string();
  const int need =
      WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), int(wide.size()), nullptr, 0, nullptr, nullptr);
  if (need <= 0) return std::string();
  std::string text(size_t(need), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), int(wide.size()), &text[0], need, nullptr, nullptr);
  return text;
}

std::wstring joinPath(const std::wstring& dir, const std::wstring& leaf) {
  if (dir.empty()) return leaf;
  const wchar_t last = dir.back();
  if (last == L'\\' || last == L'/') return dir + leaf;
  return dir + L"\\" + leaf;
}

bool fileExists(const std::wstring& path) {
  return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

uint16_t rd16(const uint8_t* p) { return uint16_t(p[0] | (uint16_t(p[1]) << 8)); }
uint32_t rd32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

struct PeSection {
  uint32_t va, vs, ro, rs;
};

bool rvaToOffset(const std::vector<PeSection>& secs, uint32_t rva, uint32_t& off) {
  for (const auto& s : secs) {
    const uint32_t span = s.vs > s.rs ? s.vs : s.rs;
    if (rva >= s.va && rva < s.va + span) {
      off = rva - s.va + s.ro;
      return true;
    }
  }
  return false;
}

// Reads RT_RCDATA resources `first` .. `first+count-1` out of a PE file in one pass.
bool extractRcData(const std::wstring& path, uint32_t first, uint32_t count,
                   std::vector<std::vector<uint8_t>>& out, std::string& error) {
  out.assign(count, std::vector<uint8_t>());
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) {
    error = "cannot open " + wideToUtf8(path);
    return false;
  }
  const std::streamoff len = file.tellg();
  if (len < 64) {
    error = "file too small";
    return false;
  }
  std::vector<uint8_t> d(static_cast<size_t>(len));
  file.seekg(0);
  file.read(reinterpret_cast<char*>(d.data()), len);
  if (d[0] != 'M' || d[1] != 'Z') {
    error = "not a PE file";
    return false;
  }
  const uint32_t pe = rd32(d.data() + 0x3c);
  if (pe + 24 > d.size() || std::memcmp(d.data() + pe, "PE\0\0", 4) != 0) {
    error = "bad PE header";
    return false;
  }
  const uint16_t nsect = rd16(d.data() + pe + 6);
  const uint16_t optsz = rd16(d.data() + pe + 20);
  const uint32_t opt = pe + 24;
  const uint32_t secBase = opt + optsz;
  if (secBase + uint32_t(nsect) * 40 > d.size()) {
    error = "section table out of bounds";
    return false;
  }
  std::vector<PeSection> secs(static_cast<size_t>(nsect));
  for (size_t i = 0; i < secs.size(); i++) {
    const uint8_t* s = d.data() + secBase + i * 40;
    secs[i] = {rd32(s + 12), rd32(s + 8), rd32(s + 20), rd32(s + 16)};
  }
  const uint32_t rsrcRva = rd32(d.data() + opt + 112 + 2 * 8);
  uint32_t base = 0;
  if (!rvaToOffset(secs, rsrcRva, base)) {
    error = "no resource table";
    return false;
  }
  auto forEachEntry = [&](uint32_t dirOff, auto&& fn) -> bool {
    if (size_t(base + dirOff) + 16 > d.size()) return false;
    const uint16_t named = rd16(d.data() + base + dirOff + 12);
    const uint16_t ids = rd16(d.data() + base + dirOff + 14);
    const uint32_t n = uint32_t(named) + ids;
    if (size_t(base + dirOff) + 16 + size_t(n) * 8 > d.size()) return false;
    for (uint32_t i = 0; i < n; i++) {
      const uint8_t* e = d.data() + base + dirOff + 16 + i * 8;
      fn(rd32(e), rd32(e + 4));
    }
    return true;
  };
  uint32_t found = 0;
  forEachEntry(0, [&](uint32_t type, uint32_t typeOffs) {
    if (type != kLsfg4ResourceType || !(typeOffs & 0x80000000u)) return;
    const uint32_t typeDir = typeOffs & 0x7fffffffu;
    forEachEntry(typeDir, [&](uint32_t key, uint32_t keyOffs) {
      if (key < first || key >= first + count || !(keyOffs & 0x80000000u)) return;
      const uint32_t langDir = keyOffs & 0x7fffffffu;
      forEachEntry(langDir, [&](uint32_t, uint32_t langOffs) {
        const uint32_t entryOff = langOffs & 0x7fffffffu;
        if (size_t(base + entryOff) + 8 > d.size()) return;
        const uint32_t rva = rd32(d.data() + base + entryOff);
        const uint32_t size = rd32(d.data() + base + entryOff + 4);
        uint32_t off = 0;
        if (!rvaToOffset(secs, rva, off) || size_t(off) + size > d.size() || size < 4) return;
        const uint32_t idx = key - first;
        if (out[idx].empty()) {
          out[idx].assign(d.begin() + off, d.begin() + off + size);
          found++;
        }
      });
    });
  });
  if (found != count) {
    error = "Lossless.dll carries only " + std::to_string(found) + " of " + std::to_string(count) +
            " LSFG 4.0 shader resources (" + std::to_string(first) + ".." +
            std::to_string(first + count - 1) + ")";
    return false;
  }
  return true;
}

bool readFileBytes(const std::wstring& path, std::vector<uint8_t>& bytes) {
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) return false;
  const std::streamoff len = file.tellg();
  if (len <= 0) return false;
  bytes.resize(static_cast<size_t>(len));
  file.seekg(0);
  file.read(reinterpret_cast<char*>(bytes.data()), len);
  return bool(file);
}

bool writeFileBytes(const std::wstring& path, const void* data, size_t size) {
  const std::wstring tmp = path + L".tmp";
  {
    std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
    if (!file) return false;
    file.write(static_cast<const char*>(data), std::streamsize(size));
    if (!file) return false;
  }
  return MoveFileExW(tmp.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

bool loadSpvFile(const std::wstring& path, std::vector<uint32_t>& spirv) {
  std::vector<uint8_t> bytes;
  if (!readFileBytes(path, bytes)) return false;
  if (bytes.size() < 20 || (bytes.size() & 3u) != 0) return false;
  if (rd32(bytes.data()) != 0x07230203u) return false;
  spirv.resize(bytes.size() / 4);
  std::memcpy(spirv.data(), bytes.data(), bytes.size());
  return true;
}

uint64_t fnv1a(const void* data, size_t size, uint64_t seed = 1469598103934665603ull) {
  const uint8_t* p = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < size; i++) {
    seed ^= p[i];
    seed *= 1099511628211ull;
  }
  return seed;
}

// ---------------------------------------------------------------- vkd3d-shader 2.2 ABI (minimal)
// Layouts match vkd3d-shader.h (the same structs MAKO passes); only the fields needed to compile
// one DXBC compute shader to SPIR-V are declared.
struct Vkd3dShaderCode {
  const void* code;
  size_t size;
};

struct Vkd3dDescriptorBinding {
  uint32_t set;
  uint32_t binding;
  uint32_t count;
};

struct Vkd3dResourceBinding {
  int32_t type;  // 0 SRV, 1 UAV, 2 CBV, 3 sampler
  uint32_t space;
  uint32_t reg;
  int32_t vis;
  uint32_t flags;
  Vkd3dDescriptorBinding binding;
};

struct Vkd3dInterfaceInfo {
  int32_t type;
  const void* next;
  const Vkd3dResourceBinding* bindings;
  uint32_t bindingCount;
  void* pc;
  uint32_t pcc;
  void* cs;
  uint32_t csc;
  void* uavc;
  uint32_t uavcc;
};

struct Vkd3dSpirvTargetInfo {
  int32_t type;
  const void* next;
  const char* entry;
  int32_t env;
  void* ext;
  uint32_t extc;
  void* params;
  uint32_t paramc;
  uint8_t dual;
  void* osw;
  uint32_t oswc;
};

struct Vkd3dCompileInfo {
  int32_t type;
  const void* next;
  Vkd3dShaderCode source;
  int32_t srcType;
  int32_t dstType;
  void* opts;
  uint32_t optCount;
  int32_t logLevel;
  const char* sourceName;
};

// Per-shader interface contract (SRV, UAV, CBV, sampler counts), matching the DXBC register
// declarations of each Lossless.dll 4.0 compute shader.
struct ShaderSpec {
  uint32_t rid;
  uint32_t sampled;
  uint32_t storage;
  uint32_t uniform;
  uint32_t samplers;
};

const ShaderSpec kSpecs[kLsfg4StageCount] = {
    {401, 1, 8, 1, 2},  {402, 1, 3, 0, 2},  {403, 4, 2, 0, 2},  {404, 13, 1, 1, 2},
    {405, 9, 3, 0, 2},  {406, 3, 4, 0, 1},  {407, 4, 4, 0, 1},  {408, 4, 4, 0, 1},
    {409, 4, 4, 0, 1},  {410, 5, 1, 0, 2},  {411, 9, 4, 0, 2},  {412, 4, 4, 0, 1},
    {413, 4, 4, 0, 1},  {414, 4, 4, 0, 1},  {415, 5, 1, 0, 2},  {416, 1, 2, 0, 1},
    {417, 2, 2, 0, 1},  {418, 4, 2, 0, 1},  {419, 2, 4, 0, 1},  {420, 6, 4, 0, 1},
    {421, 4, 4, 0, 1},  {422, 10, 2, 0, 2}, {423, 2, 2, 0, 1},  {424, 2, 2, 0, 1},
    {425, 2, 2, 0, 1},  {426, 4, 2, 0, 2},  {427, 4, 2, 0, 1},  {428, 3, 2, 0, 1},
    {429, 2, 2, 0, 1},  {430, 2, 2, 0, 1},  {431, 2, 2, 0, 1},  {432, 4, 4, 0, 2}};

typedef int (*Vkd3dCompileFn)(const Vkd3dCompileInfo*, Vkd3dShaderCode*, char**);
typedef void (*Vkd3dFreeCodeFn)(Vkd3dShaderCode*);
typedef void (*Vkd3dFreeMessagesFn)(char**);

// Translates one DXBC blob to SPIR-V using the explicit binding layout the pipeline expects:
// CBV -> binding 0, samplers -> 16.., SRVs -> 32.., UAVs -> 48...
bool translateOne(Vkd3dCompileFn compile, Vkd3dFreeCodeFn freeCode, Vkd3dFreeMessagesFn freeMsgs,
                  uint32_t rid, const std::vector<uint8_t>& dxbc, std::vector<uint32_t>& spirv,
                  std::string& error) {
  const ShaderSpec& spec = kSpecs[rid - kLsfg4FirstRid];
  std::vector<Vkd3dResourceBinding> bindings;
  const int32_t kUnusedVis = 1000000000;  // VKD3D_SHADER_VARIABLE_UNUSED_MASK style value
  for (uint32_t i = 0; i < spec.uniform; i++) {
    Vkd3dResourceBinding b = {2, 0, i, kUnusedVis, 1, {0, i, 1}};
    bindings.push_back(b);
  }
  for (uint32_t i = 0; i < spec.samplers; i++) {
    Vkd3dResourceBinding b = {3, 0, i, kUnusedVis, 0, {0, 16 + i, 1}};
    bindings.push_back(b);
  }
  for (uint32_t i = 0; i < spec.sampled; i++) {
    Vkd3dResourceBinding b = {0, 0, i, kUnusedVis, 2, {0, 32 + i, 1}};
    bindings.push_back(b);
  }
  for (uint32_t i = 0; i < spec.storage; i++) {
    Vkd3dResourceBinding b = {1, 0, i, kUnusedVis, 2, {0, 48 + i, 1}};
    bindings.push_back(b);
  }

  Vkd3dSpirvTargetInfo target{};
  target.type = 4;
  target.env = 2;
  Vkd3dInterfaceInfo iface{};
  iface.type = 1;
  iface.next = &target;
  iface.bindings = bindings.data();
  iface.bindingCount = uint32_t(bindings.size());
  Vkd3dShaderCode source{dxbc.data(), dxbc.size()};
  std::string name = "shader_" + std::to_string(rid) + ".dxbc";
  Vkd3dCompileInfo ci{};
  ci.type = 0;
  ci.next = &iface;
  ci.source = source;
  ci.srcType = 1;
  ci.dstType = 1;
  ci.logLevel = 2;
  ci.sourceName = name.c_str();

  Vkd3dShaderCode out{};
  char* messages = nullptr;
  const int rc = compile(&ci, &out, &messages);
  std::string msg;
  if (messages) {
    msg = messages;
    freeMsgs(&messages);
  }
  if (rc != 0 || !out.code || out.size < 20) {
    error = "vkd3d translation of shader " + std::to_string(rid) + " failed (rc=" +
            std::to_string(rc) + ")" + (msg.empty() ? "" : ": " + msg.substr(0, 400));
    if (out.code) freeCode(&out);
    return false;
  }
  spirv.resize(out.size / 4);
  std::memcpy(spirv.data(), out.code, out.size);
  freeCode(&out);
  if (spirv[0] != 0x07230203u) {
    error = "vkd3d output for shader " + std::to_string(rid) + " is not SPIR-V";
    return false;
  }
  return true;
}

}  // namespace

std::wstring defaultLsfg4CacheRoot() {
  wchar_t buf[MAX_PATH] = {};
  const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
  if (n > 0 && n < MAX_PATH) return std::wstring(buf, n) + L"\\vs-framegen\\lsfg4-cache";
  const DWORD m = GetEnvironmentVariableW(L"TEMP", buf, MAX_PATH);
  if (m > 0 && m < MAX_PATH) return std::wstring(buf, m) + L"\\vs-framegen\\lsfg4-cache";
  return L"lsfg4-cache";
}

bool loadLsfg4Shaders(const std::wstring& losslessDllPath, const std::wstring& vkd3dDllPath,
                      const std::wstring& cacheRootIn, Lsfg4ShaderSet& out, Lsfg4ShaderLoadInfo& info,
                      std::string& error) {
  out = Lsfg4ShaderSet();
  info = Lsfg4ShaderLoadInfo();
  info.losslessDll = losslessDllPath;
  const std::wstring cacheRoot = cacheRootIn.empty() ? defaultLsfg4CacheRoot() : cacheRootIn;

  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW(losslessDllPath.c_str(), GetFileExInfoStandard, &fad)) {
    error = "Lossless.dll not found at " + wideToUtf8(losslessDllPath) +
            " (point lsfg_lossless_dll at the Lossless Scaling folder, or set "
            "VFG_LSFG_LOSSLESS_DLL)";
    return false;
  }
  const uint64_t fileSize = (uint64_t(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
  const uint64_t mtime = (uint64_t(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                         fad.ftLastWriteTime.dwLowDateTime;
  // Cache key: translator schema + DLL identity (path, size, mtime). Cheap to compute; a replaced
  // Lossless.dll (Steam update, different build) lands in a fresh directory.
  const std::string pathUtf8 = wideToUtf8(losslessDllPath);
  std::string keyText = std::string(kCacheSchema) + "|" + std::to_string(fileSize) + "|" +
                        std::to_string(mtime) + "|" + pathUtf8;
  uint64_t h = fnv1a(keyText.data(), keyText.size());
  char hex[17];
  _snprintf_s(hex, sizeof(hex), _TRUNCATE, "%016llx", static_cast<unsigned long long>(h));
  const std::wstring cacheDir = joinPath(cacheRoot, std::wstring(hex, hex + 16));
  info.cacheDir = cacheDir;

  bool allCached = true;
  for (uint32_t i = 0; i < kLsfg4StageCount; i++) {
    const std::wstring path = joinPath(cacheDir, std::to_wstring(kLsfg4FirstRid + i) + L".spv");
    if (loadSpvFile(path, out.spirv[i])) {
      info.cached++;
    } else {
      out.spirv[i].clear();
      allCached = false;
    }
  }
  if (allCached) {
    info.fromCache = true;
    return true;
  }

  // Cache incomplete: extract the DXBC resources and translate the missing shaders.
  std::vector<std::vector<uint8_t>> dxbc;
  if (!extractRcData(losslessDllPath, kLsfg4FirstRid, kLsfg4StageCount, dxbc, error)) return false;

  if (!fileExists(vkd3dDllPath)) {
    error = "LSFG 4.0 shaders are not in the cache (" + wideToUtf8(cacheDir) +
            ") and libvkd3d-shader was not found at " + wideToUtf8(vkd3dDllPath) +
            " (place libvkd3d-shader-1.dll next to vlsfg.dll or in proxy_dir, or set "
            "lsfg_vkd3d / VFG_LSFG_VKD3D)";
    return false;
  }
  HMODULE lib = LoadLibraryW(vkd3dDllPath.c_str());
  if (!lib) {
    error = "cannot load " + wideToUtf8(vkd3dDllPath) + " (error " +
            std::to_string(GetLastError()) + ")";
    return false;
  }
  auto compile = reinterpret_cast<Vkd3dCompileFn>(GetProcAddress(lib, "vkd3d_shader_compile"));
  auto freeCode =
      reinterpret_cast<Vkd3dFreeCodeFn>(GetProcAddress(lib, "vkd3d_shader_free_shader_code"));
  auto freeMsgs =
      reinterpret_cast<Vkd3dFreeMessagesFn>(GetProcAddress(lib, "vkd3d_shader_free_messages"));
  if (!compile || !freeCode || !freeMsgs) {
    FreeLibrary(lib);
    error = "libvkd3d-shader at " + wideToUtf8(vkd3dDllPath) +
            " lacks vkd3d_shader_compile / free exports";
    return false;
  }
  info.vkd3dDll = vkd3dDllPath;

  SHCreateDirectoryExW(nullptr, cacheDir.c_str(), nullptr);
  bool ok = true;
  for (uint32_t i = 0; i < kLsfg4StageCount && ok; i++) {
    if (!out.spirv[i].empty()) continue;  // cached copy is valid
    std::vector<uint32_t> spirv;
    if (!translateOne(compile, freeCode, freeMsgs, kLsfg4FirstRid + i, dxbc[i], spirv, error)) {
      ok = false;
      break;
    }
    const std::wstring path = joinPath(cacheDir, std::to_wstring(kLsfg4FirstRid + i) + L".spv");
    if (!writeFileBytes(path, spirv.data(), spirv.size() * sizeof(uint32_t))) {
      FGLOG_W("vlsfg", "shader cache write failed: path=%s error=%lu", wideToUtf8(path).c_str(),
              static_cast<unsigned long>(GetLastError()));
    }
    out.spirv[i].swap(spirv);
    info.translated++;
  }
  FreeLibrary(lib);
  if (!ok) return false;

  // Human-readable manifest for the cache directory (not read back; diagnostic only).
  std::string manifest;
  manifest += std::string("schema=") + kCacheSchema + "\n";
  manifest += "lossless_dll=" + pathUtf8 + "\n";
  manifest += "lossless_size=" + std::to_string(fileSize) + "\n";
  manifest += "lossless_mtime=" + std::to_string(mtime) + "\n";
  manifest += "vkd3d_dll=" + wideToUtf8(vkd3dDllPath) + "\n";
  manifest += "shaders=" + std::to_string(kLsfg4StageCount) + " (" +
              std::to_string(kLsfg4FirstRid) + ".." +
              std::to_string(kLsfg4FirstRid + kLsfg4StageCount - 1) + ")\n";
  writeFileBytes(joinPath(cacheDir, L"manifest.txt"), manifest.data(), manifest.size());
  return true;
}

}  // namespace lsfg
