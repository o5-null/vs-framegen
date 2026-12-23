// lsfg4_vk_shaders.cpp - loads lsfg-vk.dll resources 101..163 and patches the SPIR-V to the
// shared descriptor layout of Lsfg4VkSignature (port of lsfg-vk's library/patch.cpp + library.cpp
// LSFG 4.0 entries).
#include "engines/lsfg/lsfg4_vk_shaders.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>

#include "engines/lsfg/lsfg4_vk_signature.h"
#include "engines/lsfg/lsfg_vk.h"
#include "engines/lsfg/lsfg4_vk_mipmaps.inc"

namespace lsfg {
namespace {

bool fileExistsW(const std::wstring& path) {
  const DWORD attr = GetFileAttributesW(path.c_str());
  return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

constexpr uint32_t kOpDecorate = 71;
constexpr uint32_t kDecoBinding = 33;
constexpr uint32_t kOpTypeImage = 25;
constexpr uint32_t kCapStorageImageExtendedFormats = 0x31;

// Maps a signature shader name to its resource id in lsfg-vk.dll and whether the fp16 (+30)
// offset applies. Returns 0 for unknown names.
uint32_t ridForShader(const std::string& name, bool& fp16) {
  fp16 = true;
  if (name == "lsfg4.0-mipmaps1") {
    fp16 = false;
    return 101;
  }
  if (name == "lsfg4.0-prepare") {
    fp16 = false;
    return 102;
  }
  if (name == "lsfg4.0-generate") {
    fp16 = false;
    return 103;
  }
  std::string base = name;
  if (base.size() > 4 && (base.compare(base.size() - 4, 4, ".fwd") == 0 ||
                          base.compare(base.size() - 4, 4, ".bwd") == 0))
    base.resize(base.size() - 4);
  const size_t dash = base.rfind('-');
  if (dash == std::string::npos) return 0;
  const std::string tail = base.substr(dash + 1);
  size_t p = 0;
  while (p < tail.size() && std::isalpha(static_cast<unsigned char>(tail[p]))) ++p;
  if (p == 0 || p == tail.size()) return 0;
  const std::string kind = tail.substr(0, p);
  const uint32_t idx = uint32_t(std::strtoul(tail.c_str() + p, nullptr, 10));
  if (kind == "alpha" && idx <= 5) return 104 + idx;
  if (kind == "beta" && idx <= 4) return 110 + idx;
  if (kind == "gamma" && idx <= 6) return 115 + idx;
  if (kind == "delta" && idx <= 5) return 122 + idx;
  if (kind == "epsilon" && idx <= 5) return 128 + idx;
  return 0;
}

// Rewrites the DescriptorSet decoration (always set 0) of every descriptor binding (binding >= 4)
// to the next entry of `bindings` (binding numbers already include the +4 descriptor base).
bool patchBindings(std::vector<uint32_t>& code, const std::vector<uint32_t>& bindings,
                   std::string& error) {
  size_t count = 0;
  for (size_t i = 5; i < code.size();) {
    const uint32_t word = code[i];
    if ((word & 0xFFFFu) == kOpDecorate && i + 3 < code.size() && code[i + 2] == kDecoBinding &&
        code[i + 3] >= 4) {
      if (count >= bindings.size()) {
        error = "shader has more descriptor bindings than the signature provides";
        return false;
      }
      code[i + 3] = bindings[count++];
    }
    i += std::max((word >> 16) & 0xFFFFu, 1u);
  }
  if (count != bindings.size()) {
    error = "shader has " + std::to_string(count) + " descriptor bindings, signature expects " +
            std::to_string(bindings.size());
    return false;
  }
  return true;
}

// Variant 0 = RGBA8 (0x04), 1 = RGB10A2 (0x0B), 2 = RGBA16F (0x02). Also declares
// StorageImageExtendedFormats so the non-RGBA8 formats are valid.
bool patchGenerate(std::vector<uint32_t>& code, uint32_t variant, std::string& error) {
  if (variant > 2) {
    error = "unsupported generate format variant";
    return false;
  }
  static const uint32_t kFormats[3] = {0x04u, 0x0Bu, 0x02u};
  if (code.size() > 9 && (code[8] != kCapStorageImageExtendedFormats || code[9] != 0x00020011u))
    code.insert(code.begin() + 8, {kCapStorageImageExtendedFormats, 0x00020011u});
  for (size_t i = 5; i + 8 < code.size();) {
    const uint32_t word = code[i];
    if ((word & 0xFFFFu) == kOpTypeImage && code[i + 8] != 0u) {
      code[i + 8] = kFormats[variant];
      return true;
    }
    i += std::max((word >> 16) & 0xFFFFu, 1u);
  }
  error = "generate shader has no storage image type with a format operand";
  return false;
}

}  // namespace

bool loadLsfg4VkShaders(const std::wstring& dllPath, bool halfPrecision, Lsfg4VkShaderSet& out,
                        std::string& error) {
  out.spirv.clear();
  if (!fileExistsW(dllPath)) {
    error = "lsfg-vk.dll not found";
    return false;
  }
  const Lsfg4VkSignature& sig = lsfg4VkSignature();
  out.spirv.resize(sig.shaders.size());
  for (size_t i = 0; i < sig.shaders.size(); i++) {
    const std::string& name = sig.shaders[i].name;
    std::vector<uint32_t> words;
    if (name == "lsfg4.0-mipmaps0") {
      words.assign(kLsfg4VkMipmaps0, kLsfg4VkMipmaps0 + sizeof(kLsfg4VkMipmaps0) / sizeof(uint32_t));
    } else {
      bool fp16 = false;
      const uint32_t baseRid = ridForShader(name, fp16);
      if (baseRid == 0) {
        error = "no resource mapping for shader " + name;
        return false;
      }
      const uint32_t rid = baseRid + ((fp16 && halfPrecision) ? 30u : 0u);
      if (!loadShaderResource(dllPath, rid, words, error)) {
        error = "LSFG 4.0 shader " + name + " (resource " + std::to_string(rid) +
                ") not available: " + error;
        return false;
      }
      if (!patchBindings(words, sig.shaders[i].descriptorMap, error)) {
        error = "LSFG 4.0 shader " + name + ": " + error;
        return false;
      }
      if (name == "lsfg4.0-generate" && !patchGenerate(words, 0, error)) {
        error = "LSFG 4.0 shader " + name + ": " + error;
        return false;
      }
    }
    out.spirv[i] = std::move(words);
  }
  return true;
}

}  // namespace lsfg
