// lsfg4_vk_signature.h - LSFG 4.0 pipeline graph signature (port of lsfg-vk's v4_0 pipeline).
//
// The official lsfg-vk LSFG 4.0 pipeline is a fixed compute graph of 52 shaders (resources
// 101..133 of lsfg-vk.dll, +30 for the fp16 variants) operating on a few hundred intermediate
// images. This module rebuilds the same signature at run time (upstream builds it consteval):
// image list, descriptor list, per-shader binding map, pass list and dependency stages.
// lsfg4_vk_shaders.cpp patches the SPIR-V binding numbers from the per-shader binding map and
// lsfg4_vk_pipeline.cpp allocates images/descriptors and records the stages.
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace lsfg {

// Image flags (same values as lsfg-vk's ImageFlag).
constexpr uint32_t kL4ImgMipmaps = 1u << 0;
constexpr uint32_t kL4ImgPinned = 1u << 1;
constexpr uint32_t kL4ImgExternalInput = 1u << 2;
constexpr uint32_t kL4ImgExternalOutput = 1u << 3;
constexpr uint32_t kL4ImgHbdVariant = 1u << 4;
constexpr uint32_t kL4ImgReadBeforeWrite = 1u << 5;
constexpr uint32_t kL4ImgCeiled = 1u << 6;

// Pass flags (same values as lsfg-vk's PassFlag).
constexpr uint32_t kL4PassAggregate = 1u << 0;
constexpr uint32_t kL4PassSpecial = 1u << 1;
constexpr uint32_t kL4PassHbdVariant = 1u << 2;
constexpr uint32_t kL4PassTwiceAsWide = 1u << 3;
constexpr uint32_t kL4PassSkipLeading = 1u << 4;
constexpr uint32_t kL4PassSkipTrailing = 1u << 5;
constexpr uint32_t kL4PassSpecial2 = 1u << 6;

struct Lsfg4VkDim {
  uint32_t w = 0;
  uint32_t h = 0;
};

// Sequence of (value + add) >> shift operations applied to the base extent; `flow` selects the
// flow-scaled extent instead of the frame extent as the starting point.
struct Lsfg4VkExtentOp {
  bool flow = false;
  std::vector<std::pair<uint32_t, uint32_t>> ops;

  Lsfg4VkExtentOp() = default;
  explicit Lsfg4VkExtentOp(bool useFlow) : flow(useFlow) {}
  // Same meaning as lsfg-vk's ExtentOp(add, shift): starts from the flow extent.
  Lsfg4VkExtentOp(uint32_t add, uint32_t shift) : flow(true), ops{{add, shift}} {}

  Lsfg4VkExtentOp& operator+=(const Lsfg4VkExtentOp& other) {
    ops.insert(ops.end(), other.ops.begin(), other.ops.end());
    return *this;
  }
};

inline Lsfg4VkExtentOp operator+(Lsfg4VkExtentOp a, const Lsfg4VkExtentOp& b) {
  a += b;
  return a;
}

struct Lsfg4VkImageSig {
  VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
  uint32_t flags = 0;
  Lsfg4VkExtentOp extent;
  uint32_t count = 1;
};

struct Lsfg4VkBindingSig {
  bool storage = false;
  std::vector<size_t> resources;  // image indices; 0 is the external input image
};

struct Lsfg4VkPassSig {
  std::string shader;
  uint32_t flags = 0;
  std::vector<size_t> inputs;   // 0 marks the unused/INVALID resource (bound to image 0)
  std::vector<size_t> outputs;
  Lsfg4VkExtentOp dispatch;
};

struct Lsfg4VkShaderInfo {
  std::string name;
  bool hasHbdVariant = false;
  // Descriptor binding numbers (>= 4) in SPIR-V declaration order: sampled inputs first, then
  // storage outputs.
  std::vector<uint32_t> descriptorMap;
};

struct Lsfg4VkStageSig {
  std::vector<size_t> passes;  // sorted by shader name
};

struct Lsfg4VkSignature {
  std::vector<Lsfg4VkShaderInfo> shaders;
  std::vector<Lsfg4VkImageSig> images;
  std::vector<Lsfg4VkBindingSig> descriptors;
  std::vector<Lsfg4VkPassSig> passes;
  std::vector<Lsfg4VkStageSig> stages;
  std::vector<size_t> splitIndices;  // stage index where the main pass (generate) begins
};

// The single static LSFG 4.0 signature, built once on first use.
const Lsfg4VkSignature& lsfg4VkSignature();

// Applies an extent operation chain; `doubleWidth` halves the width (TwiceAsWide passes).
Lsfg4VkDim lsfg4VkApply(const Lsfg4VkDim& base, const Lsfg4VkDim& flow, const Lsfg4VkExtentOp& op,
                        bool doubleWidth);

}  // namespace lsfg
