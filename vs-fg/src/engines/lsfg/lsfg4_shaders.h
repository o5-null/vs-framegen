// lsfg4_shaders.h - LSFG 4.0 shader acquisition for the vlsfg plugin.
//
// LSFG 4.0 has no SPIR-V container like lsfg-vk.dll: Lossless Scaling ships 32 DXBC compute
// shaders as RT_RCDATA resources 401..432 of Lossless.dll. They are translated to SPIR-V with
// libvkd3d-shader (vkd3d 2.2, the same translator MAKO uses) and the result is written to a
// persistent on-disk cache keyed by the Lossless.dll identity, so later sessions load plain
// .spv files without needing vkd3d at all.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lsfg {

constexpr uint32_t kLsfg4FirstRid = 401;
constexpr uint32_t kLsfg4StageCount = 32;
constexpr uint32_t kLsfg4ResourceType = 10;  // RT_RCDATA

struct Lsfg4ShaderSet {
  std::vector<uint32_t> spirv[kLsfg4StageCount];  // index = rid - kLsfg4FirstRid
};

struct Lsfg4ShaderLoadInfo {
  bool fromCache = false;
  uint32_t translated = 0;
  uint32_t cached = 0;
  std::wstring cacheDir;    // directory actually used (hash subdirectory included)
  std::wstring losslessDll;
  std::wstring vkd3dDll;    // only set when translation was needed
};

// Default persistent cache root: %LOCALAPPDATA%\vs-framegen\lsfg4-cache.
std::wstring defaultLsfg4CacheRoot();

// Loads (from cache or by translating Lossless.dll's resources 401..432) all 32 LSFG 4.0 compute
// shaders. `cacheRoot` is the root directory; a per-DLL subdirectory is created inside it.
// `vkd3dDllPath` is only loaded when the cache is incomplete.
bool loadLsfg4Shaders(const std::wstring& losslessDllPath, const std::wstring& vkd3dDllPath,
                      const std::wstring& cacheRoot, Lsfg4ShaderSet& out, Lsfg4ShaderLoadInfo& info,
                      std::string& error);

}  // namespace lsfg
