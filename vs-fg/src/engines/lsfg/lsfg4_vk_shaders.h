// lsfg4_vk_shaders.h - LSFG 4.0 shader loading for the official lsfg-vk pipeline.
//
// lsfg-vk ships the LSFG 4.0 compute shaders as SPIR-V RT_RCDATA resources 101..133 (plus 134..163
// for the fp16 variants) of lsfg-vk.dll. The SPIR-V uses per-shader descriptor bindings, so every
// shader is patched to the shared binding map of Lsfg4VkSignature before use; mipmaps0 is not in
// the DLL and comes from the embedded copy translated from upstream's LSFG40_Mipmaps.hlsl.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lsfg {

struct Lsfg4VkShaderSet {
  // Indexed like Lsfg4VkSignature::shaders.
  std::vector<std::vector<uint32_t>> spirv;
};

// Loads and patches every LSFG 4.0 shader. `halfPrecision` selects the fp16 variants (resources
// 134..163). Returns false with a descriptive `error` when the DLL is missing or lacks 4.0
// resources (older lsfg-vk.dll builds only carry the 3.1 shaders).
bool loadLsfg4VkShaders(const std::wstring& dllPath, bool halfPrecision, Lsfg4VkShaderSet& out,
                        std::string& error);

}  // namespace lsfg
