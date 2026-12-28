// lsfg4_pipeline.cpp - LSFG 4.0 compute graph (port of MAKO's Lsfg40Graph, simplified to serial
// dispatch with one global compute barrier between passes and to the CPU/RGBA8 path).

#include "engines/lsfg/lsfg4_pipeline.h"

#include "common/fg_log.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>
#include <vector>

namespace lsfg {
namespace {

constexpr VkImageUsageFlags kUsageInternal = VK_IMAGE_USAGE_STORAGE_BIT |
                                             VK_IMAGE_USAGE_SAMPLED_BIT |
                                             VK_IMAGE_USAGE_TRANSFER_DST_BIT;
constexpr VkImageUsageFlags kUsageSource =
    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
constexpr VkImageUsageFlags kUsageDest = VK_IMAGE_USAGE_STORAGE_BIT |
                                         VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
constexpr VkDeviceSize kNoUbo = ~VkDeviceSize(0);

// LSFG 4.0's 32-byte constant buffer, identical to MAKO's Lsfg40Constants.
struct Lsfg40Ubo {
  int32_t inputOffset[2];
  uint32_t advancedColorKind;
  uint32_t hdrSupport;
  float resolutionInvScale;
  float timestamp;
  uint32_t pad[2];
};
static_assert(sizeof(Lsfg40Ubo) == 32, "LSFG 4.0 constant buffer must be 32 bytes");

// Descriptor bindings of the shared layout (must match lsfg4_shaders.cpp's translateOne).
constexpr uint32_t kBindingUbo = 0;
constexpr uint32_t kBindingSamplerFirst = 16;
constexpr uint32_t kBindingSampledFirst = 32;
constexpr uint32_t kBindingStorageFirst = 48;

// Sampler count per shader stage (0 = 401 .. 31 = 432); 2 for shaders declaring s0 and s1.
bool stageUsesTwoSamplers(int stage) {
  switch (kLsfg4FirstRid + uint32_t(stage)) {
    case 401: case 402: case 403: case 404: case 405: case 410:
    case 411: case 415: case 422: case 426: case 432:
      return true;
    default:
      return false;
  }
}

uint32_t ceilDiv(uint32_t v, uint32_t d) { return std::max(1u, (v + d - 1u) / d); }

using Dim = Lsfg4Dim;

Dim levelExtent(Dim flow, uint32_t level) {
  return {ceilDiv(flow.w, 1u << level), ceilDiv(flow.h, 1u << level)};
}

Dim scaledExtent(Dim flow, float scale) {
  return {std::max(1u, uint32_t(std::ceil(float(flow.w) * scale))),
          std::max(1u, uint32_t(std::ceil(float(flow.h) * scale)))};
}

Dim helperExtent(Dim flow, uint32_t levels) { return levelExtent(flow, std::min(2u, levels)); }

Dim groups(Dim extent, uint32_t x, uint32_t y) { return {ceilDiv(extent.w, x), ceilDiv(extent.h, y)}; }

uint32_t pyramidLevels(Dim flow) {
  const uint32_t shorter = std::min(flow.w, flow.h);
  uint32_t levels = 10;
  while (levels > 1u && ceilDiv(shorter, 1u << (levels + 1u)) < 2u) --levels;
  return levels;
}

}  // namespace

// ---------------------------------------------------------------- image / resource helpers
Lsfg4Pipeline::Img* Lsfg4Pipeline::makeImage(uint32_t w, uint32_t h, VkFormat format,
                                             VkImageUsageFlags usage, std::string& error) {
  std::unique_ptr<Img> img(new Img());
  img->w = w;
  img->h = h;
  img->format = format;
  if (!c_->createImage(w, h, format, 1, usage, img->image, img->mem, error)) return nullptr;
  img->view = c_->createView(img->image, format, 1);
  if (!img->view) {
    error = "vkCreateImageView failed for LSFG 4.0 image";
    vkDestroyImage(c_->device, img->image, nullptr);
    vkFreeMemory(c_->device, img->mem, nullptr);
    return nullptr;
  }
  owned_.push_back(std::move(img));
  return owned_.back().get();
}

Lsfg4Pipeline::Img* Lsfg4Pipeline::feature(size_t p, uint32_t l, size_t k) {
  return features_.at((p * levels_ + l) * 4 + k);
}

Lsfg4Pipeline::Img* Lsfg4Pipeline::at(const std::vector<Img*>& images, uint32_t level) {
  return level < images.size() ? images[level] : zero_;
}

// ---------------------------------------------------------------- init / shutdown
bool Lsfg4Pipeline::init(VkDeviceCtx* ctx, const Lsfg4ShaderSet& shaders, uint32_t width,
                         uint32_t height, const Lsfg4Options& options, std::string& error) {
  c_ = ctx;
  width_ = width;
  height_ = height;
  flowScale_ = std::min(1.0f, std::max(0.25f, options.flow));
  hdr_ = options.hdr;
  // MAKO: flowExtent = trunc(extent / flow).
  flow_.w = std::max(1u, uint32_t(float(width) / flowScale_));
  flow_.h = std::max(1u, uint32_t(float(height) / flowScale_));
  levels_ = pyramidLevels(flow_);
  refined_ = std::min(3u, levels_);
  synth_ = levels_;
  frameBytes_ = VkDeviceSize(width) * height * 4;

  if (!createResources(error)) {
    shutdown();
    return false;
  }
  if (!createDescriptors(error) || !buildPipelines(shaders, error) || !buildPasses(error) ||
      !transitionAll(error)) {
    shutdown();
    return false;
  }
  return true;
}

void Lsfg4Pipeline::shutdown() {
  if (c_ && c_->device) {
    waitIdle();
    if (pool_) {
      vkDestroyCommandPool(c_->device, pool_, nullptr);
      pool_ = VK_NULL_HANDLE;
    }
    for (int i = 0; i < kSlots; i++) {
      if (slots_[i].fence) vkDestroyFence(c_->device, slots_[i].fence, nullptr);
      slots_[i] = Slot();
    }
    if (fencePre_) {
      vkDestroyFence(c_->device, fencePre_, nullptr);
      fencePre_ = nullptr;
    }
    cmdPre_ = VK_NULL_HANDLE;
    prePending_ = false;
    for (int i = 0; i < kLsfg4StageCount; i++) {
      if (pipes_[i]) vkDestroyPipeline(c_->device, pipes_[i], nullptr);
      pipes_[i] = VK_NULL_HANDLE;
    }
    if (descPool_) {
      vkDestroyDescriptorPool(c_->device, descPool_, nullptr);
      descPool_ = VK_NULL_HANDLE;
    }
    if (pipeLayout_) {
      vkDestroyPipelineLayout(c_->device, pipeLayout_, nullptr);
      pipeLayout_ = VK_NULL_HANDLE;
    }
    if (setLayout_) {
      vkDestroyDescriptorSetLayout(c_->device, setLayout_, nullptr);
      setLayout_ = VK_NULL_HANDLE;
    }
    for (int i = 0; i < 2; i++) {
      if (samplers_[i]) vkDestroySampler(c_->device, samplers_[i], nullptr);
      samplers_[i] = VK_NULL_HANDLE;
    }
    if (uploadBuf_) vkDestroyBuffer(c_->device, uploadBuf_, nullptr);
    if (uploadMem_) vkFreeMemory(c_->device, uploadMem_, nullptr);
    if (uboBuf_) vkDestroyBuffer(c_->device, uboBuf_, nullptr);
    if (uboMem_) vkFreeMemory(c_->device, uboMem_, nullptr);
    uploadBuf_ = VK_NULL_HANDLE;
    uploadMem_ = VK_NULL_HANDLE;
    upload_ = nullptr;
    uboBuf_ = VK_NULL_HANDLE;
    uboMem_ = VK_NULL_HANDLE;
    uboMap_ = nullptr;
    for (auto& img : owned_) {
      if (img->view) vkDestroyImageView(c_->device, img->view, nullptr);
      if (img->image) vkDestroyImage(c_->device, img->image, nullptr);
      if (img->mem) vkFreeMemory(c_->device, img->mem, nullptr);
    }
    owned_.clear();
    prepass_[0].clear();
    prepass_[1].clear();
    outputs_[0].clear();
    outputs_[1].clear();
  }
  c_ = nullptr;
}

bool Lsfg4Pipeline::createResources(std::string& error) {
  const VkFormat rgba8 = VK_FORMAT_R8G8B8A8_UNORM;
  const VkFormat r8 = VK_FORMAT_R8_UNORM;
  const VkFormat r16 = VK_FORMAT_R16_SFLOAT;
  const VkFormat rg16 = VK_FORMAT_R16G16_SFLOAT;
  const VkFormat formats[] = {r8, r16, rg16, rgba8};
  for (VkFormat f : formats) {
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(c_->phys, f, &fp);
    const VkFormatFeatureFlags need =
        VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if ((fp.optimalTilingFeatures & need) != need) {
      error = "Vulkan device '" + std::string(c_->props.deviceName) +
              "' lacks storage/sampled support for an LSFG 4.0 image format (" +
              std::to_string(int(f)) + ")";
      return false;
    }
  }

  const uint32_t L = levels_, R = refined_, M = synth_;
  Img* img = nullptr;
  // Frame copies + pyramid.
  for (size_t p = 0; p < 2; p++) {
    img = makeImage(width_, height_, rgba8, kUsageInternal, error);
    if (!img) return false;
    frameCopies_[p] = img;
  }
  pyramid_.resize(L);
  for (uint32_t l = 0; l < L; l++) {
    const Dim d = levelExtent(flow_, l);
    pyramid_[l] = makeImage(d.w, d.h, rgba8, kUsageInternal, error);
    if (!pyramid_[l]) return false;
  }
  features_.resize(size_t(2) * L * 4);
  for (size_t p = 0; p < 2; p++)
    for (uint32_t l = 0; l < L; l++)
      for (size_t k = 0; k < 4; k++) {
        const Dim d = levelExtent(flow_, l + 2);
        img = makeImage(d.w, d.h, rgba8, kUsageInternal, error);
        if (!img) return false;
        features_[(p * L + l) * 4 + k] = img;
      }
  globalFeatures_.resize(4);
  for (size_t i = 0; i < 4; i++) {
    const Dim d = scaledExtent(flow_, 0.5f);
    globalFeatures_[i] = makeImage(d.w, d.h, rgba8, kUsageInternal, error);
    if (!globalFeatures_[i]) return false;
  }
  scratch_.resize(L + 2);
  for (uint32_t u = 0; u < L + 2; u++) {
    const size_t n = u == 0 ? 6 : 8;
    const Dim d = levelExtent(flow_, u + 1);
    scratch_[u].reserve(n);
    for (size_t k = 0; k < n; k++) {
      img = makeImage(d.w, d.h, rgba8, kUsageInternal, error);
      if (!img) return false;
      scratch_[u].push_back(img);
    }
  }
  scratchB_.resize(L + 2);
  for (uint32_t u = 1; u < L + 2; u++) {
    const Dim d = levelExtent(flow_, u + 1);
    scratchB_[u].reserve(8);
    for (size_t k = 0; k < 8; k++) {
      img = makeImage(d.w, d.h, rgba8, kUsageInternal, error);
      if (!img) return false;
      scratchB_[u].push_back(img);
    }
  }
  featureScratch_.resize(L);
  for (uint32_t l = 0; l < L; l++) {
    const Dim d = levelExtent(flow_, l + 2);
    featureScratch_[l].reserve(8);
    for (size_t k = 0; k < 8; k++) {
      img = makeImage(d.w, d.h, rgba8, kUsageInternal, error);
      if (!img) return false;
      featureScratch_[l].push_back(img);
    }
  }
  auto fill = [&](std::vector<Img*>& images, uint32_t n, VkFormat format) -> bool {
    images.resize(n);
    for (uint32_t l = 0; l < n; l++) {
      const Dim d = levelExtent(flow_, l + 2);
      images[l] = makeImage(d.w, d.h, format, kUsageInternal, error);
      if (!images[l]) return false;
    }
    return true;
  };
  if (!fill(motionA_, L, rg16) || !fill(motionB_, L, rg16) || !fill(refinedA_, R, rg16) ||
      !fill(refinedB_, R, rg16) || !fill(blendA0_, M, r16) || !fill(blendA1_, M, r16) ||
      !fill(blendB0_, M, r16) || !fill(blendB1_, M, r16))
    return false;

  const Dim quarter = scaledExtent(flow_, 0.25f);
  const Dim half = scaledExtent(flow_, 0.5f);
  const Dim helper = helperExtent(flow_, L);
  tail0_ = makeImage(quarter.w, quarter.h, r16, kUsageInternal, error);
  tail1_ = makeImage(quarter.w, quarter.h, r16, kUsageInternal, error);
  uiMask_ = makeImage(half.w, half.h, r8, kUsageInternal, error);
  uiHistory_ = makeImage(half.w, half.h, r16, kUsageInternal, error);
  zero_ = makeImage(helper.w, helper.h, rgba8, kUsageInternal, error);
  sink_ = makeImage(helper.w, helper.h, rgba8, kUsageInternal, error);
  sinkB_ = makeImage(helper.w, helper.h, rgba8, kUsageInternal, error);
  if (!tail0_ || !tail1_ || !uiMask_ || !uiHistory_ || !zero_ || !sink_ || !sinkB_) return false;
  for (size_t p = 0; p < 2; p++) {
    sourceImages_[p] = makeImage(width_, height_, rgba8, kUsageSource, error);
    if (!sourceImages_[p]) return false;
  }
  for (int s = 0; s < kSlots; s++) {
    destImages_[s] = makeImage(width_, height_, rgba8, kUsageDest, error);
    if (!destImages_[s]) return false;
  }

  // Samplers: s0 border black (BNB), s1 edge clamp (EAB), both linear, no compare.
  auto makeSampler = [&](VkSamplerAddressMode mode, VkCompareOp cmp) -> VkSampler {
    VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    ci.magFilter = VK_FILTER_LINEAR;
    ci.minFilter = VK_FILTER_LINEAR;
    ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    ci.addressModeU = mode;
    ci.addressModeV = mode;
    ci.addressModeW = mode;
    ci.compareOp = cmp;
    ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    ci.maxLod = VK_LOD_CLAMP_NONE;
    VkSampler out = VK_NULL_HANDLE;
    if (vkCreateSampler(c_->device, &ci, nullptr, &out) != VK_SUCCESS) return VK_NULL_HANDLE;
    return out;
  };
  samplers_[0] = makeSampler(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, VK_COMPARE_OP_NEVER);
  samplers_[1] = makeSampler(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_COMPARE_OP_ALWAYS);
  if (!samplers_[0] || !samplers_[1]) {
    error = "vkCreateSampler failed";
    return false;
  }

  // UBO pool: index 0 = pre-pass constants, 1+slot = output constants.
  const VkDeviceSize uboBytes = VkDeviceSize(1 + kSlots) * sizeof(Lsfg40Ubo);
  if (!c_->createBuffer(uboBytes, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                        uboBuf_, uboMem_, error))
    return false;
  void* ptr = nullptr;
  if (vkMapMemory(c_->device, uboMem_, 0, uboBytes, 0, &ptr) != VK_SUCCESS) {
    error = "map LSFG 4.0 UBO failed";
    return false;
  }
  uboMap_ = static_cast<uint8_t*>(ptr);

  if (!c_->createBuffer(frameBytes_ * 2, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                        uploadBuf_, uploadMem_, error))
    return false;
  if (vkMapMemory(c_->device, uploadMem_, 0, frameBytes_ * 2, 0, &ptr) != VK_SUCCESS) {
    error = "map LSFG 4.0 upload buffer failed";
    return false;
  }
  upload_ = static_cast<uint8_t*>(ptr);

  for (int i = 0; i < kSlots; i++) {
    Slot& s = slots_[i];
    // Prefer cached host memory for readback (write-combined mappings are ~30x slower to read).
    if (!c_->createBuffer(frameBytes_, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT |
                              VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          s.readbackBuf, s.readbackMem, error) &&
        !c_->createBuffer(frameBytes_, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                              VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          s.readbackBuf, s.readbackMem, error))
      return false;
    if (vkMapMemory(c_->device, s.readbackMem, 0, frameBytes_, 0, &ptr) != VK_SUCCESS) {
      error = "map LSFG 4.0 readback buffer failed";
      return false;
    }
    s.readback = static_cast<uint8_t*>(ptr);
  }

  VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  cpci.queueFamilyIndex = c_->family;
  if (vkCreateCommandPool(c_->device, &cpci, nullptr, &pool_) != VK_SUCCESS) {
    error = "vkCreateCommandPool(LSFG 4.0) failed";
    return false;
  }
  VkCommandBuffer cmds[1 + kSlots] = {};
  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = pool_;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = 1 + kSlots;
  if (vkAllocateCommandBuffers(c_->device, &cai, cmds) != VK_SUCCESS) {
    error = "vkAllocateCommandBuffers(LSFG 4.0) failed";
    return false;
  }
  cmdPre_ = cmds[0];
  VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  if (vkCreateFence(c_->device, &fci, nullptr, &fencePre_) != VK_SUCCESS) {
    error = "vkCreateFence(pre) failed";
    return false;
  }
  for (int i = 0; i < kSlots; i++) {
    slots_[i].cmdMain = cmds[1 + i];
    if (vkCreateFence(c_->device, &fci, nullptr, &slots_[i].fence) != VK_SUCCESS) {
      error = "vkCreateFence(main) failed";
      return false;
    }
  }
  return true;
}

bool Lsfg4Pipeline::createDescriptors(std::string& error) {
  VkDescriptorSetLayoutBinding bindings[1 + 2 + 13 + 8] = {};
  uint32_t n = 0;
  auto add = [&](uint32_t binding, VkDescriptorType type) {
    bindings[n].binding = binding;
    bindings[n].descriptorType = type;
    bindings[n].descriptorCount = 1;
    bindings[n].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    n++;
  };
  add(kBindingUbo, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
  add(kBindingSamplerFirst, VK_DESCRIPTOR_TYPE_SAMPLER);
  add(kBindingSamplerFirst + 1, VK_DESCRIPTOR_TYPE_SAMPLER);
  for (uint32_t i = 0; i < 13; i++) add(kBindingSampledFirst + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
  for (uint32_t i = 0; i < 8; i++) add(kBindingStorageFirst + i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
  VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  lci.bindingCount = n;
  lci.pBindings = bindings;
  if (vkCreateDescriptorSetLayout(c_->device, &lci, nullptr, &setLayout_) != VK_SUCCESS) {
    error = "vkCreateDescriptorSetLayout(LSFG 4.0) failed";
    return false;
  }
  VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plci.setLayoutCount = 1;
  plci.pSetLayouts = &setLayout_;
  if (vkCreatePipelineLayout(c_->device, &plci, nullptr, &pipeLayout_) != VK_SUCCESS) {
    error = "vkCreatePipelineLayout(LSFG 4.0) failed";
    return false;
  }
  // Upper bound of sets: two parities of the graph (~730 sets at 1080p) plus outputs.
  const uint32_t maxSets = 1024;
  VkDescriptorPoolSize sizes[4] = {
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, maxSets},
      {VK_DESCRIPTOR_TYPE_SAMPLER, maxSets * 2},
      {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, maxSets * 13},
      {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, maxSets * 8},
  };
  VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pci.maxSets = maxSets;
  pci.poolSizeCount = 4;
  pci.pPoolSizes = sizes;
  if (vkCreateDescriptorPool(c_->device, &pci, nullptr, &descPool_) != VK_SUCCESS) {
    error = "vkCreateDescriptorPool(LSFG 4.0) failed";
    return false;
  }
  return true;
}

bool Lsfg4Pipeline::buildPipelines(const Lsfg4ShaderSet& shaders, std::string& error) {
  for (uint32_t i = 0; i < kLsfg4StageCount; i++) {
    if (shaders.spirv[i].empty() || shaders.spirv[i][0] != 0x07230203u) {
      error = "LSFG 4.0 shader " + std::to_string(kLsfg4FirstRid + i) + " is missing";
      return false;
    }
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = shaders.spirv[i].size() * sizeof(uint32_t);
    smci.pCode = shaders.spirv[i].data();
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(c_->device, &smci, nullptr, &module) != VK_SUCCESS) {
      error = "vkCreateShaderModule failed for LSFG 4.0 shader " +
              std::to_string(kLsfg4FirstRid + i);
      return false;
    }
    VkComputePipelineCreateInfo pci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pci.stage.module = module;
    pci.stage.pName = "main";
    pci.layout = pipeLayout_;
    const VkResult res = vkCreateComputePipelines(c_->device, VK_NULL_HANDLE, 1, &pci, nullptr,
                                                  &pipes_[i]);
    vkDestroyShaderModule(c_->device, module, nullptr);
    if (res != VK_SUCCESS) {
      error = "vkCreateComputePipelines failed for LSFG 4.0 shader " +
              std::to_string(kLsfg4FirstRid + i) + " (" + std::to_string(int(res)) + ")";
      return false;
    }
  }
  return true;
}

bool Lsfg4Pipeline::addPass(std::vector<Pass>& list, int stage, const std::vector<Img*>& sampled,
                            const std::vector<Img*>& storage, VkDeviceSize uboOffset, Dim g,
                            std::string& error) {
  if (stage < 0 || stage >= int(kLsfg4StageCount) || sampled.size() > 13 ||
      storage.size() > 8) {
    error = "LSFG 4.0 pass binding overflow (stage " + std::to_string(kLsfg4FirstRid + stage) +
            ", srv " + std::to_string(sampled.size()) + ", uav " + std::to_string(storage.size()) +
            ")";
    return false;
  }
  VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  ai.descriptorPool = descPool_;
  ai.descriptorSetCount = 1;
  ai.pSetLayouts = &setLayout_;
  VkDescriptorSet set = VK_NULL_HANDLE;
  if (vkAllocateDescriptorSets(c_->device, &ai, &set) != VK_SUCCESS) {
    error = "vkAllocateDescriptorSets failed (LSFG 4.0 graph too large for the pool)";
    return false;
  }
  const uint32_t nSamp = stageUsesTwoSamplers(stage) ? 2u : 1u;
  const bool hasUbo = uboOffset != kNoUbo;
  VkDescriptorBufferInfo bufInfo{};
  std::vector<VkDescriptorImageInfo> sInfos(nSamp), imgInfos(sampled.size()),
      stInfos(storage.size());
  std::vector<VkWriteDescriptorSet> writes;
  writes.reserve((hasUbo ? 1 : 0) + nSamp + sampled.size() + storage.size());
  if (hasUbo) {
    bufInfo.buffer = uboBuf_;
    bufInfo.offset = uboOffset;
    bufInfo.range = sizeof(Lsfg40Ubo);
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.dstBinding = kBindingUbo;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    w.pBufferInfo = &bufInfo;
    writes.push_back(w);
  }
  for (uint32_t i = 0; i < nSamp; i++) {
    sInfos[i].sampler = samplers_[i];
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.dstBinding = kBindingSamplerFirst + i;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    w.pImageInfo = &sInfos[i];
    writes.push_back(w);
  }
  for (size_t i = 0; i < sampled.size(); i++) {
    imgInfos[i].imageView = sampled[i]->view;
    imgInfos[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.dstBinding = kBindingSampledFirst + uint32_t(i);
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    w.pImageInfo = &imgInfos[i];
    writes.push_back(w);
  }
  for (size_t i = 0; i < storage.size(); i++) {
    stInfos[i].imageView = storage[i]->view;
    stInfos[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.dstBinding = kBindingStorageFirst + uint32_t(i);
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    w.pImageInfo = &stInfos[i];
    writes.push_back(w);
  }
  vkUpdateDescriptorSets(c_->device, uint32_t(writes.size()), writes.data(), 0, nullptr);
  Pass pass;
  pass.stage = stage;
  pass.gx = g.w;
  pass.gy = g.h;
  pass.set = set;
  list.push_back(pass);
  return true;
}

bool Lsfg4Pipeline::buildPasses(std::string& error) {
  const uint32_t L = levels_, R = refined_, M = synth_;
  const Dim flow = flow_;
  struct Spec {
    int stage = 0;
    std::vector<Img*> sampled;
    std::vector<Img*> storage;
    VkDeviceSize ubo = kNoUbo;
    Dim g;
  };
  auto join = [](std::vector<Img*> a, const std::vector<Img*>& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
  };
  auto rangeOf = [](const std::vector<Img*>& v, size_t first, size_t n) {
    return std::vector<Img*>(v.begin() + first, v.begin() + first + n);
  };
  auto features4 = [&](size_t p, uint32_t l) {
    return std::vector<Img*>{feature(p, l, 0), feature(p, l, 1), feature(p, l, 2),
                             feature(p, l, 3)};
  };
  auto motionGroups = [&](uint32_t level) { return groups(levelExtent(flow, level), 8, 4); };

  std::vector<Spec> pre[2], out[2];
  for (size_t p = 0; p < 2; p++) {
    const size_t q = 1 - p;  // the previous real frame
    std::vector<Spec>& v = pre[p];
    // 401: copy the frame and build pyramid levels 0..6.
    {
      Spec s;
      s.stage = 0;
      s.sampled = {sourceImages_[p]};
      s.storage.push_back(frameCopies_[p]);
      for (uint32_t l = 0; l < 7; l++) s.storage.push_back(l < L ? pyramid_[l] : sink_);
      s.ubo = 0;
      s.g = groups(Dim{width_, height_}, 64, 64);
      v.push_back(s);
    }
    // 402: continue the pyramid past level 6.
    if (L > 7) {
      Spec s;
      s.stage = 1;
      s.sampled = {pyramid_[6]};
      for (uint32_t l = 7; l < 10; l++) s.storage.push_back(l < L ? pyramid_[l] : sink_);
      s.g = groups(flow, 512, 512);
      v.push_back(s);
    }
    // Features: six steps over every level (coarsest first).
    {
      std::vector<Spec> steps[6];
      for (uint32_t i = 0; i < L; i++) {
        const uint32_t l = L - 1 - i;
        const Dim here = groups(levelExtent(flow, l + 1), 8, 8);
        const Dim below = groups(levelExtent(flow, l + 2), 8, 8);
        std::vector<Img*> edges;
        if (l == 0) {
          edges = {globalFeatures_[p * 2], globalFeatures_[p * 2 + 1]};
        } else {
          edges = rangeOf(scratch_[l], 4, 2);
        }
        Spec s;
        s.stage = 15;  // 416
        s.sampled = {pyramid_[l]};
        s.storage = rangeOf(scratch_[l], 0, 2);
        s.g = here;
        steps[0].push_back(s);
        s.stage = 16;  // 417
        s.sampled = rangeOf(scratch_[l], 0, 2);
        s.storage = rangeOf(scratch_[l], 2, 2);
        steps[1].push_back(s);
        s.stage = 17;  // 418
        s.sampled = rangeOf(scratch_[l], 0, 4);
        s.storage = edges;
        steps[2].push_back(s);
        s.stage = 18;  // 419
        s.sampled = edges;
        s.storage = rangeOf(featureScratch_[l], 0, 4);
        s.g = below;
        steps[3].push_back(s);
        s.stage = 19;  // 420
        s.sampled = join(edges, rangeOf(featureScratch_[l], 0, 4));
        s.storage = rangeOf(featureScratch_[l], 4, 4);
        steps[4].push_back(s);
        s.stage = 20;  // 421
        s.sampled = rangeOf(featureScratch_[l], 4, 4);
        s.storage = features4(p, l);
        steps[5].push_back(s);
      }
      for (auto& step : steps) v.insert(v.end(), step.begin(), step.end());
    }
    // UI detection passes (always on, like Lossless Scaling's default).
    std::vector<Spec> ui;
    {
      const Dim half = groups(scaledExtent(flow, 0.5f), 8, 8);
      const Dim quarter = groups(scaledExtent(flow, 0.25f), 8, 8);
      Spec s;
      s.stage = 26;  // 427
      s.sampled = {globalFeatures_[q * 2], globalFeatures_[q * 2 + 1], globalFeatures_[p * 2],
                   globalFeatures_[p * 2 + 1]};
      s.storage = rangeOf(scratch_[0], 0, 2);
      s.g = half;
      ui.push_back(s);
      s.stage = 27;  // 428
      s.sampled = join(rangeOf(scratch_[0], 0, 2), {uiHistory_});
      s.storage = rangeOf(scratch_[1], 2, 2);
      s.g = quarter;
      ui.push_back(s);
      s.stage = 28;  // 429
      s.sampled = rangeOf(scratch_[1], 2, 2);
      s.storage = rangeOf(scratch_[1], 0, 2);
      ui.push_back(s);
      s.stage = 29;  // 430
      s.sampled = rangeOf(scratch_[1], 0, 2);
      s.storage = rangeOf(scratch_[1], 2, 2);
      ui.push_back(s);
      s.stage = 30;  // 431
      s.sampled = rangeOf(scratch_[1], 2, 2);
      s.storage = {uiMask_, uiHistory_};
      s.g = half;
      ui.push_back(s);
    }
    // Bidirectional motion, coarse to fine.
    for (uint32_t i = 0; i < L; i++) {
      const uint32_t l = L - 1 - i;
      auto direction = [&](bool forward) {
        const std::vector<std::vector<Img*>>& set = forward ? scratch_ : scratchB_;
        auto rng = [&](uint32_t level, size_t first, size_t n) {
          return rangeOf(set.at(level), first, n);
        };
        Img* sinkImg = forward ? sink_ : sinkB_;
        std::vector<Spec> r;
        const std::vector<Img*> ordered =
            forward ? join(features4(q, l), features4(p, l))
                    : join(features4(p, l), features4(q, l));
        const std::vector<Img*>& motion = forward ? motionA_ : motionB_;
        const std::vector<Img*>& refined = forward ? refinedA_ : refinedB_;
        const std::vector<Img*>& blend0 = forward ? blendA0_ : blendB0_;
        const std::vector<Img*>& blend1 = forward ? blendA1_ : blendB1_;
        auto add = [&](int stage, std::vector<Img*> smp, std::vector<Img*> st, Dim g) {
          Spec s;
          s.stage = stage;
          s.sampled = std::move(smp);
          s.storage = std::move(st);
          s.g = g;
          r.push_back(s);
        };
        add(4, join(ordered, {at(motion, l + 1)}), rng(l + 1, 0, 3), motionGroups(l + 2));  // 405
        add(5, rng(l + 1, 0, 3), rng(l + 2, 0, 4), motionGroups(l + 3));                   // 406
        add(6, rng(l + 2, 0, 4), rng(l + 2, 4, 4), motionGroups(l + 3));                   // 407
        add(7, rng(l + 2, 4, 4), rng(l + 2, 0, 4), motionGroups(l + 3));                   // 408
        add(8, rng(l + 2, 0, 4), rng(l + 2, 4, 4), motionGroups(l + 3));                   // 409
        add(31, rng(l + 2, 4, 4), rng(l + 1, 0, 4), motionGroups(l + 2));                  // 432
        add(9, join(rng(l + 1, 0, 4), {at(motion, l + 1)}), {motion[l]},
            motionGroups(l + 2));  // 410
        if (l < R) {
          add(10, join(ordered, {at(refined, l + 1)}), rng(l + 1, 0, 4),
              motionGroups(l + 2));  // 411
          add(11, rng(l + 1, 0, 4), rng(l + 2, 0, 4), motionGroups(l + 3));  // 412
          add(12, rng(l + 2, 0, 4), rng(l + 2, 4, 4), motionGroups(l + 3));  // 413
          add(13, rng(l + 2, 4, 4), rng(l + 2, 0, 4), motionGroups(l + 3));  // 414
          add(31, rng(l + 2, 0, 4), rng(l + 1, 0, 4), motionGroups(l + 2));  // 432
          add(14, join(rng(l + 1, 0, 4), {at(refined, l + 1)}), {refined[l]},
              motionGroups(l + 2));  // 415
        }
        if (l < M) {
          add(21, join(ordered, {motion[l], at(refined, l)}), rng(l + 1, 0, 2),
              motionGroups(l + 2));  // 422
          add(22, rng(l + 1, 0, 2), rng(l + 2, 0, 2), motionGroups(l + 3));  // 423
          add(23, rng(l + 2, 0, 2), rng(l + 2, 2, 2), motionGroups(l + 3));  // 424
          add(24, rng(l + 2, 2, 2), rng(l + 2, 0, 2), motionGroups(l + 3));  // 425
          add(31, join(rng(l + 2, 0, 2), {zero_, zero_}),
              join(rng(l + 1, 0, 2), {sinkImg, sinkImg}), motionGroups(l + 2));  // 432
          add(25, join(rng(l + 1, 0, 2), {at(blend0, l + 1), at(blend1, l + 1)}),
              {blend0[l], blend1[l]}, motionGroups(l + 2));  // 426
        }
        return r;
      };
      const std::vector<Spec> fwd = direction(true);
      const std::vector<Spec> bwd = direction(false);
      if (fwd.size() != bwd.size()) {
        error = "LSFG 4.0 motion directions differ in length";
        return false;
      }
      const bool overlapUi = i == 0 && L >= 2;
      if (i == 0 && !overlapUi) v.insert(v.end(), ui.begin(), ui.end());
      for (size_t k = 0; k < fwd.size(); k++) {
        v.push_back(fwd[k]);
        v.push_back(bwd[k]);
        if (overlapUi && k < ui.size()) v.push_back(ui[k]);
      }
    }
    // 403: occlusion at a quarter of flow resolution.
    {
      Spec s;
      s.stage = 2;
      s.sampled = {refinedA_[0], refinedB_[0], blendA1_[0], blendB1_[0]};
      s.storage = {tail0_, tail1_};
      s.g = groups(Dim{width_, height_}, 64, 64);
      v.push_back(s);
    }
    // 404: one synthesis pass per output slot.
    for (int slot = 0; slot < kSlots; slot++) {
      Spec s;
      s.stage = 3;
      s.sampled = {frameCopies_[q], frameCopies_[p], motionA_[0], motionB_[0], refinedA_[0],
                   refinedB_[0], blendA0_[0], blendB0_[0], blendA1_[0], blendB1_[0], tail0_,
                   tail1_, uiMask_};
      s.storage = {destImages_[slot]};
      s.ubo = VkDeviceSize(1 + slot) * sizeof(Lsfg40Ubo);
      s.g = groups(Dim{width_, height_}, 16, 16);
      out[p].push_back(s);
    }
  }

  prepass_[0].clear();
  prepass_[1].clear();
  outputs_[0].clear();
  outputs_[1].clear();
  for (int p = 0; p < 2; p++) {
    for (const Spec& s : pre[p])
      if (!addPass(prepass_[p], s.stage, s.sampled, s.storage, s.ubo, s.g, error)) return false;
    for (const Spec& s : out[p])
      if (!addPass(outputs_[p], s.stage, s.sampled, s.storage, s.ubo, s.g, error)) return false;
  }
  passCount_ = uint32_t(prepass_[0].size() + prepass_[1].size() + outputs_[0].size() +
                        outputs_[1].size());
  return true;
}

bool Lsfg4Pipeline::transitionAll(std::string& error) {
  std::vector<VkImageMemoryBarrier> barriers;
  barriers.reserve(owned_.size());
  for (const auto& img : owned_) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img->image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    barriers.push_back(b);
  }
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (vkBeginCommandBuffer(cmdPre_, &bi) != VK_SUCCESS) {
    error = "vkBeginCommandBuffer(LSFG 4.0 init) failed";
    return false;
  }
  vkCmdPipelineBarrier(cmdPre_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr,
                       uint32_t(barriers.size()), barriers.data());
  const VkClearColorValue clear{};
  const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  for (const auto& img : owned_)
    vkCmdClearColorImage(cmdPre_, img->image, VK_IMAGE_LAYOUT_GENERAL, &clear, 1, &range);
  for (auto& b : barriers) {
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  }
  vkCmdPipelineBarrier(cmdPre_, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
                       uint32_t(barriers.size()), barriers.data());
  if (vkEndCommandBuffer(cmdPre_) != VK_SUCCESS) {
    error = "vkEndCommandBuffer(LSFG 4.0 init) failed";
    return false;
  }
  vkResetFences(c_->device, 1, &fencePre_);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmdPre_;
  if (vkQueueSubmit(c_->queue, 1, &si, fencePre_) != VK_SUCCESS) {
    error = "vkQueueSubmit(LSFG 4.0 init) failed";
    return false;
  }
  return waitFence(fencePre_, error);
}

// ---------------------------------------------------------------- recording
void Lsfg4Pipeline::computeBarrier(VkCommandBuffer cmd) {
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

void Lsfg4Pipeline::writeUbo(uint32_t index, float timestamp) {
  Lsfg40Ubo u{};
  u.inputOffset[0] = 0;
  u.inputOffset[1] = 0;
  u.advancedColorKind = hdr_ ? 2u : 0u;
  u.hdrSupport = hdr_ ? 1u : 0u;
  u.resolutionInvScale = flowScale_;
  u.timestamp = timestamp;
  std::memcpy(uboMap_ + VkDeviceSize(index) * sizeof(Lsfg40Ubo), &u, sizeof(u));
}

void Lsfg4Pipeline::recordPrePass(VkCommandBuffer cmd, uint32_t iteration) {
  const uint32_t p = iteration & 1u;
  const uint32_t q = 1u - p;
  // Look-ahead submits the next pair's pre-pass while the previous pair's main pass is still in
  // flight on this queue: order every earlier queue access before the pre-pass overwrites the
  // source images it read (see lsfg::Pipeline::recordUploadAndPrePass).
  {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                       VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = mb.srcAccessMask;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         1, &mb, 0, nullptr, 0, nullptr);
  }
  // regions[0] is the current frame (upload slot uploadCurSlot_), regions[1] the previous frame
  // (the other slot); see lsfg::Pipeline::recordUploadAndPrePass.
  const int curSlot = uploadCurSlot_ & 1;
  VkBufferImageCopy regions[2] = {};
  for (int k = 0; k < 2; k++) {
    regions[k].bufferOffset = VkDeviceSize(k == 0 ? curSlot : 1 - curSlot) * frameBytes_;
    regions[k].bufferRowLength = 0;
    regions[k].bufferImageHeight = 0;
    regions[k].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    regions[k].imageOffset = {0, 0, 0};
    regions[k].imageExtent = {width_, height_, 1};
  }
  vkCmdCopyBufferToImage(cmd, uploadBuf_, sourceImages_[p]->image, VK_IMAGE_LAYOUT_GENERAL, 1,
                         &regions[0]);
  // A reused previous frame is still in sourceImages_[q] from the previous pair's pre-pass.
  if (!yuvReusePrev_) {
    vkCmdCopyBufferToImage(cmd, uploadBuf_, sourceImages_[q]->image, VK_IMAGE_LAYOUT_GENERAL, 1,
                           &regions[1]);
  }
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       0, 1, &mb, 0, nullptr, 0, nullptr);

  for (const Pass& pass : prepass_[p]) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes_[pass.stage]);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout_, 0, 1, &pass.set, 0,
                            nullptr);
    vkCmdDispatch(cmd, std::max(1u, pass.gx), std::max(1u, pass.gy), 1);
    computeBarrier(cmd);
  }
}

void Lsfg4Pipeline::recordMainPass(VkCommandBuffer cmd, int parity, int slot) {
  // Everything the pre-pass wrote (and earlier submits) must be visible before 404 reads it.
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask =
      VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
  mb.dstAccessMask =
      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
  vkCmdPipelineBarrier(cmd,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);

  const Pass& pass = outputs_[parity][slot];
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes_[pass.stage]);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout_, 0, 1, &pass.set, 0,
                          nullptr);
  vkCmdDispatch(cmd, std::max(1u, pass.gx), std::max(1u, pass.gy), 1);
  computeBarrier(cmd);

  VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  ib.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  ib.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  ib.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  ib.image = destImages_[slot]->image;
  ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);

  VkBufferImageCopy region{};
  region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.imageExtent = {width_, height_, 1};
  vkCmdCopyImageToBuffer(cmd, destImages_[slot]->image, VK_IMAGE_LAYOUT_GENERAL,
                         slots_[slot].readbackBuf, 1, &region);
}

// ---------------------------------------------------------------- submission / sync
bool Lsfg4Pipeline::waitFence(VkFence fence, std::string& error) {
  const VkResult res = vkWaitForFences(c_->device, 1, &fence, VK_TRUE, 10ull * 1000 * 1000 * 1000);
  if (res != VK_SUCCESS) {
    error = std::string("vkWaitForFences failed (") + std::to_string(int(res)) + ")";
    return false;
  }
  return true;
}

bool Lsfg4Pipeline::submitPrePassLocked(uint32_t iteration, std::string& error) {
  if (prePending_ && !waitPrePass(error)) return false;
  writeUbo(0, 0.0f);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkResetCommandBuffer(cmdPre_, 0);
  if (vkBeginCommandBuffer(cmdPre_, &bi) != VK_SUCCESS) {
    error = "vkBeginCommandBuffer(LSFG 4.0 pre) failed";
    return false;
  }
  recordPrePass(cmdPre_, iteration);
  vkEndCommandBuffer(cmdPre_);
  vkResetFences(c_->device, 1, &fencePre_);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmdPre_;
  if (vkQueueSubmit(c_->queue, 1, &si, fencePre_) != VK_SUCCESS) {
    error = "vkQueueSubmit(LSFG 4.0 pre) failed";
    return false;
  }
  prePending_ = true;
  return true;
}

bool Lsfg4Pipeline::waitPrePass(std::string& error) {
  if (!prePending_) return true;
  if (!waitFence(fencePre_, error)) return false;
  prePending_ = false;
  return true;
}

bool Lsfg4Pipeline::runPrePass(uint32_t iteration, std::string& error) {
  if (!submitPrePassLocked(iteration, error)) return false;
  return waitPrePass(error);
}

bool Lsfg4Pipeline::submitPrePass(uint32_t iteration, std::string& error) {
  return submitPrePassLocked(iteration, error);
}

bool Lsfg4Pipeline::runMain(uint32_t iteration, float timestamp, int slot, std::string& error) {
  if (slot < 0 || slot >= kSlots) {
    error = "LSFG 4.0 slot " + std::to_string(slot) + " is out of range";
    return false;
  }
  Slot& s = slots_[slot];
  if (s.pending && !waitSlot(slot, error)) return false;
  writeUbo(uint32_t(1 + slot), timestamp);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkResetCommandBuffer(s.cmdMain, 0);
  if (vkBeginCommandBuffer(s.cmdMain, &bi) != VK_SUCCESS) {
    error = "vkBeginCommandBuffer(LSFG 4.0 main) failed";
    return false;
  }
  recordMainPass(s.cmdMain, int(iteration & 1u), slot);
  vkEndCommandBuffer(s.cmdMain);
  vkResetFences(c_->device, 1, &s.fence);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &s.cmdMain;
  if (vkQueueSubmit(c_->queue, 1, &si, s.fence) != VK_SUCCESS) {
    error = "vkQueueSubmit(LSFG 4.0 main) failed";
    return false;
  }
  s.pending = true;
  return true;
}

bool Lsfg4Pipeline::waitSlot(int slot, std::string& error) {
  if (slot < 0 || slot >= kSlots) {
    error = "LSFG 4.0 slot " + std::to_string(slot) + " is out of range";
    return false;
  }
  Slot& s = slots_[slot];
  if (!s.pending) return true;
  if (!waitFence(s.fence, error)) return false;
  s.pending = false;
  if (s.readback) {
    VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    range.memory = s.readbackMem;
    range.offset = 0;
    range.size = VK_WHOLE_SIZE;
    vkInvalidateMappedMemoryRanges(c_->device, 1, &range);
  }
  return true;
}

void Lsfg4Pipeline::waitIdle() {
  std::string ignored;
  waitPrePass(ignored);
  for (int i = 0; i < kSlots; i++) {
    if (slots_[i].pending) waitSlot(i, ignored);
  }
}

uint8_t* Lsfg4Pipeline::uploadPrev() { return upload_ ? upload_ + frameBytes_ : nullptr; }
uint8_t* Lsfg4Pipeline::uploadCur() { return upload_; }
uint8_t* Lsfg4Pipeline::uploadSlot(int slot) {
  return upload_ ? upload_ + VkDeviceSize(slot & 1) * frameBytes_ : nullptr;
}

const uint8_t* Lsfg4Pipeline::readback(int slot) const {
  if (slot < 0 || slot >= kSlots) return nullptr;
  return slots_[slot].readback;
}

}  // namespace lsfg
