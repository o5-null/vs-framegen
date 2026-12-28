// lsfg_pipeline.cpp - LSFG 3.1 Vulkan compute pipeline (8-bit quality variant).
//
// Geometry and shader wiring follow the Lossless Scaling 3.1 frame generator:
//   pre-pass:  mipmaps -> alpha0..alpha3 (7 pyramid levels) -> beta0..beta4
//   main pass: gamma0..gamma4 (7 levels) -> delta0..delta4 + epsilon0..epsilon4 (levels 4..6)
//              -> generate (blends at timestamp)
// The SPIR-V blobs from lsfg-vk.dll address every resource by a global binding number, so one
// shared descriptor set (table kBindings) serves all 26 pipelines.

#include "engines/lsfg/lsfg_pipeline.h"

#include <algorithm>
#include <cstring>

namespace lsfg {
namespace {

enum Shader {
  kMipmaps = 0,
  kGenerate,
  kGamma0, kGamma1, kGamma2, kGamma3, kGamma4,
  kDelta0, kDelta1, kDelta2, kDelta3, kDelta4,
  kAlpha0, kAlpha1, kAlpha2, kAlpha3,
  kEps0, kEps1, kEps2, kEps3, kEps4,
  kBeta0, kBeta1, kBeta2, kBeta3, kBeta4,
  kShaderCount
};

struct ShaderDesc {
  uint32_t rid;
  const char* name;
};

constexpr ShaderDesc kShaders[kShaderCount] = {
    {kResourceMipmaps, "mipmaps"}, {1, "generate"},
    {3, "gamma0"}, {4, "gamma1"}, {5, "gamma2"}, {6, "gamma3"}, {7, "gamma4"},
    {8, "delta0"}, {9, "delta1"}, {10, "delta2"}, {11, "delta3"}, {12, "delta4"},
    {13, "alpha0"}, {14, "alpha1"}, {15, "alpha2"}, {16, "alpha3"},
    {17, "epsilon0"}, {18, "epsilon1"}, {19, "epsilon2"}, {20, "epsilon3"}, {21, "epsilon4"},
    {22, "beta0"}, {23, "beta1"}, {24, "beta2"}, {25, "beta3"}, {26, "beta4"},
};

struct PushConstants {
  uint32_t specialFlag;
  uint32_t subiteration;
};

struct BindingSpec {
  uint32_t binding;
  VkDescriptorType type;
  uint32_t count;
};

constexpr BindingSpec kBindings[] = {
    {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
    {1, VK_DESCRIPTOR_TYPE_SAMPLER, 1},
    {2, VK_DESCRIPTOR_TYPE_SAMPLER, 1},
    {3, VK_DESCRIPTOR_TYPE_SAMPLER, 1},
    {4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1},
    {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 7},
    {6, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 7},
    {7, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 7},
    {8, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 7},
    {9, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 7},
    {10, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 7},
    {11, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 7},
    {12, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 7},
    {13, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 7},
    {14, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 7},
    {15, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1},
    {16, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1},
    {17, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1},
    {18, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1},
    {19, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1},
    {20, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1},
    {21, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1},
    {22, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1},
    {23, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 6},
    {24, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 6},
    {25, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 7},
    {26, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 7},
    {27, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 7},
    {28, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 7},
    {29, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 7},
    {30, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 7},
    {31, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 7},
    {32, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 7},
    {33, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 7},
    {34, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 7},
    {35, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3},
    {36, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3},
    {37, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3},
    {38, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3},
    {39, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3},
    {40, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3},
    {41, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3},
    {42, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3},
    {43, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3},
    {44, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3},
    {45, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3},
    {46, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3},
    {47, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3},
    {48, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3},
    {49, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3},
    {50, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3},
    {51, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3},
    {52, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3},
    {53, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3},
    {54, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3},
    {55, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1},
};
constexpr size_t kBindingCount = sizeof(kBindings) / sizeof(kBindings[0]);

Dim gridOf(Dim d, uint32_t add, uint32_t shift) {
  return {std::max(1u, (d.w + add) >> shift), std::max(1u, (d.h + add) >> shift)};
}

Dim mipExtent(Dim base, uint32_t level) {
  return {std::max(1u, base.w >> level), std::max(1u, base.h >> level)};
}

// Full compute memory barrier: makes every earlier shader write visible to later compute reads.
void computeBarrier(VkCommandBuffer cmd) {
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

}  // namespace

bool Pipeline::init(VkDeviceCtx* ctx, const std::wstring& dllPath, uint32_t width, uint32_t height,
                    const Options& options, std::string& error) {
  c_ = ctx;
  width_ = width;
  height_ = height;
  opts_ = options;
  flow_ = opts_.flow > 0.05f ? opts_.flow : 1.0f;
  opts_.flow = flow_;
  mul_ = opts_.performance ? 1u : 2u;
  frameBytes_ = VkDeviceSize(width) * height * 4;
  flowW_ = std::max(1u, uint32_t(float(width) * flow_));
  flowH_ = std::max(1u, uint32_t(float(height) * flow_));

  // Format support check for the three storage formats the shaders use.
  const VkFormat formats[] = {VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8B8A8_UNORM,
                              VK_FORMAT_R16G16B16A16_SFLOAT};
  for (VkFormat f : formats) {
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(c_->phys, f, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) ||
        !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
      error = "Vulkan device does not support storage/sampled image format " + std::to_string(int(f));
      return false;
    }
  }

  // Export mode exposes one readback buffer to CUDA, so the pipeline runs one slot and the caller
  // waits for it before reading the result; see LsfgSession::generateDevice.
  slotCount_ = opts_.exportBuffers ? 1 : kSlots;
  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pci.queueFamilyIndex = c_->family;
  if (vkCreateCommandPool(c_->device, &pci, nullptr, &pool_) != VK_SUCCESS) {
    error = "vkCreateCommandPool failed";
    shutdown();
    return false;
  }
  VkCommandBuffer cmds[1 + kSlots] = {};
  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = pool_;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = 1 + kSlots;
  if (vkAllocateCommandBuffers(c_->device, &cai, cmds) != VK_SUCCESS) {
    error = "vkAllocateCommandBuffers failed";
    shutdown();
    return false;
  }
  cmdPre_ = cmds[0];
  for (int i = 0; i < kSlots; i++) slots_[i].cmdMain = cmds[1 + i];
  VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  if (vkCreateFence(c_->device, &fci, nullptr, &fencePre_) != VK_SUCCESS) {
    error = "vkCreateFence failed";
    shutdown();
    return false;
  }
  for (int i = 0; i < kSlots; i++) {
    if (vkCreateFence(c_->device, &fci, nullptr, &slots_[i].fence) != VK_SUCCESS) {
      error = "vkCreateFence failed";
      shutdown();
      return false;
    }
  }
  if (!createResources(error) || !createDescriptors(error) ||
      !createPipelines(dllPath, error)) {
    shutdown();
    return false;
  }
  if (!opts_.exportBuffers) {
    VkBuffer rb[kSlots] = {};
    for (int i = 0; i < slotCount_; i++) rb[i] = slots_[i].readbackBuf;
    if (!yuv_.init(c_, width_, height_, slotCount_, uploadBuf_, source_->image, output_->image, rb,
                   error)) {
      shutdown();
      return false;
    }
  }
  if (!transitionAll(error)) {
    shutdown();
    return false;
  }
  return true;
}

void Pipeline::shutdown() {
  if (!c_ || !c_->device) return;
  // Any slot or pre-pass still in flight must finish before its buffers and images go away.
  waitIdle();
  yuv_.shutdown();
  VkDevice dev = c_->device;
  for (auto* img : images_) {
    if (img->view) vkDestroyImageView(dev, img->view, nullptr);
    if (img->image) vkDestroyImage(dev, img->image, nullptr);
    if (img->mem) vkFreeMemory(dev, img->mem, nullptr);
    delete img;
  }
  images_.clear();
  for (auto& pipe : pipes_) {
    if (pipe) vkDestroyPipeline(dev, pipe, nullptr);
    pipe = VK_NULL_HANDLE;
  }
  for (auto& mod : shaderMods_) {
    if (mod) vkDestroyShaderModule(dev, mod, nullptr);
    mod = VK_NULL_HANDLE;
  }
  for (auto& s : samplers_) {
    if (s) vkDestroySampler(dev, s, nullptr);
    s = VK_NULL_HANDLE;
  }
  auto dropBuf = [&](VkBuffer& buf, VkDeviceMemory& mem) {
    if (buf) vkDestroyBuffer(dev, buf, nullptr);
    if (mem) vkFreeMemory(dev, mem, nullptr);
    buf = VK_NULL_HANDLE;
    mem = VK_NULL_HANDLE;
  };
  dropBuf(uboPreBuf_, uboPreMem_);
  dropBuf(uploadBuf_, uploadMem_);
  for (int i = 0; i < kSlots; i++) {
    dropBuf(slots_[i].uboBuf, slots_[i].uboMem);
    dropBuf(slots_[i].readbackBuf, slots_[i].readbackMem);
    slots_[i].ubo = nullptr;
    slots_[i].readback = nullptr;
    slots_[i].pending = false;
    slots_[i].descSet = VK_NULL_HANDLE;
    if (slots_[i].fence) vkDestroyFence(dev, slots_[i].fence, nullptr);
    slots_[i].fence = VK_NULL_HANDLE;
    slots_[i].cmdMain = VK_NULL_HANDLE;
  }
  uboPre_ = nullptr;
  upload_ = nullptr;
  if (descPool_) vkDestroyDescriptorPool(dev, descPool_, nullptr);
  if (setLayout_) vkDestroyDescriptorSetLayout(dev, setLayout_, nullptr);
  if (pipeLayout_) vkDestroyPipelineLayout(dev, pipeLayout_, nullptr);
  descPool_ = VK_NULL_HANDLE;
  setLayout_ = VK_NULL_HANDLE;
  pipeLayout_ = VK_NULL_HANDLE;
  descPre_ = VK_NULL_HANDLE;
  if (fencePre_) vkDestroyFence(dev, fencePre_, nullptr);
  if (pool_) vkDestroyCommandPool(dev, pool_, nullptr);
  fencePre_ = VK_NULL_HANDLE;
  prePending_ = false;
  pool_ = VK_NULL_HANDLE;
  cmdPre_ = VK_NULL_HANDLE;
  c_ = nullptr;
}

Pipeline::Img* Pipeline::makeImage(uint32_t w, uint32_t h, VkFormat format, uint32_t layers,
                                   VkImageUsageFlags usage, std::string& error) {
  Img* img = new Img();
  img->w = w;
  img->h = h;
  img->layers = layers;
  img->format = format;
  if (!c_->createImage(w, h, format, layers, usage, img->image, img->mem, error)) {
    delete img;
    return nullptr;
  }
  img->view = c_->createView(img->image, format, layers);
  if (!img->view) {
    error = "vkCreateImageView failed";
    vkDestroyImage(c_->device, img->image, nullptr);
    vkFreeMemory(c_->device, img->mem, nullptr);
    delete img;
    return nullptr;
  }
  images_.push_back(img);
  return img;
}

bool Pipeline::createResources(std::string& error) {
  const VkImageUsageFlags both = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  const VkFormat rgba8 = VK_FORMAT_R8G8B8A8_UNORM;
  const VkFormat r8 = VK_FORMAT_R8_UNORM;
  const VkFormat rgba16f = VK_FORMAT_R16G16B16A16_SFLOAT;

  // Extents of the alpha pyramid: alpha0/1 at level E1, alpha2/3 at half that (E2).
  for (uint32_t i = 0; i < 7; i++) {
    const uint32_t sh = 6 - i;
    e1_[i].w = std::max(1u, ((flowW_ >> sh) + 1u) >> 1);
    e1_[i].h = std::max(1u, ((flowH_ >> sh) + 1u) >> 1);
    e2_[i].w = std::max(1u, (e1_[i].w + 1u) >> 1);
    e2_[i].h = std::max(1u, (e1_[i].h + 1u) >> 1);
  }

  source_ = makeImage(width_, height_, rgba8, 2,
                      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                          VK_IMAGE_USAGE_STORAGE_BIT,
                      error);
  if (!source_) return false;
  output_ = makeImage(width_, height_, rgba8, 1,
                      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, error);
  if (!output_) return false;

  Dim fd{flowW_, flowH_};
  for (uint32_t k = 0; k < 7; k++) {
    Dim d = mipExtent(fd, k);
    mip_[k] = makeImage(d.w, d.h, r8, 1, both, error);
    if (!mip_[k]) return false;
  }
  const Dim betaBase = e2_[6];
  for (uint32_t k = 0; k < 6; k++) {
    Dim d = mipExtent(betaBase, k);
    betaMip_[k] = makeImage(d.w, d.h, r8, 1, both, error);
    if (!betaMip_[k]) return false;
  }
  // Layer counts follow v3_1.cpp: the performance shader set halves them (mul_ = 1 vs 2). alpha3
  // selects its layer group with (iteration % 3) * (2*mul_), so alphaRes holds 3 groups of
  // 2*mul_ = 6*mul_ layers.
  const uint32_t mul = mul_;
  for (uint32_t i = 0; i < 7; i++) {
    alphaFf0_[i] = makeImage(e1_[i].w, e1_[i].h, rgba8, 1 * mul, both, error);
    alphaFf1_[i] = makeImage(e1_[i].w, e1_[i].h, rgba8, 1 * mul, both, error);
    alphaFf2_[i] = makeImage(e2_[i].w, e2_[i].h, rgba8, 2 * mul, both, error);
    alphaRes_[i] = makeImage(e2_[i].w, e2_[i].h, rgba8, 6 * mul, both, error);
    if (!alphaFf0_[i] || !alphaFf1_[i] || !alphaFf2_[i] || !alphaRes_[i]) return false;
    const uint32_t layers[4] = {3, 2 * mul, 2 * mul, 2 * mul};
    for (uint32_t s = 0; s < 4; s++) {
      gammaFf_[i][s] = makeImage(e2_[i].w, e2_[i].h, rgba8, layers[s], both, error);
      if (!gammaFf_[i][s]) return false;
    }
    gammaRes_[i] = makeImage(e2_[i].w, e2_[i].h, rgba16f, 1, both, error);
    if (!gammaRes_[i]) return false;
  }
  for (uint32_t s = 0; s < 4; s++) {
    betaFf_[s] = makeImage(betaBase.w, betaBase.h, rgba8, 2, both, error);
    if (!betaFf_[s]) return false;
  }
  for (uint32_t k = 0; k < 3; k++) {
    const Dim d = e2_[k + 4];
    const uint32_t dLayers[4] = {3, 2 * mul, 2 * mul, 2 * mul};
    for (uint32_t s = 0; s < 4; s++) {
      deltaFf_[k][s] = makeImage(d.w, d.h, rgba8, dLayers[s], both, error);
      epsFf_[k][s] = makeImage(d.w, d.h, rgba8, 1 * mul, both, error);
      if (!deltaFf_[k][s] || !epsFf_[k][s]) return false;
    }
    deltaRes_[k] = makeImage(d.w, d.h, rgba16f, 1, both, error);
    epsRes_[k] = makeImage(d.w, d.h, rgba16f, 1, both, error);
    if (!deltaRes_[k] || !epsRes_[k]) return false;
  }

  // Samplers: 0 = clamp-to-border black, 1 = clamp-to-border white, 2 = clamp-to-edge.
  auto makeSampler = [&](VkSamplerAddressMode mode, VkCompareOp cmp, VkBorderColor border) {
    VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    ci.magFilter = VK_FILTER_LINEAR;
    ci.minFilter = VK_FILTER_LINEAR;
    ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    ci.addressModeU = mode;
    ci.addressModeV = mode;
    ci.addressModeW = mode;
    ci.compareOp = cmp;
    ci.maxLod = VK_LOD_CLAMP_NONE;
    ci.borderColor = border;
    VkSampler out = VK_NULL_HANDLE;
    if (vkCreateSampler(c_->device, &ci, nullptr, &out) != VK_SUCCESS) return VkSampler(VK_NULL_HANDLE);
    return out;
  };
  samplers_[0] = makeSampler(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, VK_COMPARE_OP_NEVER,
                             VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK);
  samplers_[1] = makeSampler(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, VK_COMPARE_OP_NEVER,
                             VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE);
  samplers_[2] = makeSampler(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_COMPARE_OP_ALWAYS,
                             VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK);
  if (!samplers_[0] || !samplers_[1] || !samplers_[2]) {
    error = "vkCreateSampler failed";
    return false;
  }

  // Buffers: one UBO per main slot plus one for the pre-pass, upload staging (cur at 0, prev at
  // frameBytes), and one readback staging buffer per slot so a finished frame can be unpacked
  // while the other slot is still in flight on the GPU.
  auto makeUbo = [&](VkBuffer& buf, VkDeviceMemory& mem, UniformBuffer*& map) -> bool {
    if (!c_->createBuffer(sizeof(UniformBuffer), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          buf, mem, error))
      return false;
    void* ptr = nullptr;
    if (vkMapMemory(c_->device, mem, 0, sizeof(UniformBuffer), 0, &ptr) != VK_SUCCESS) {
      error = "map UBO failed";
      return false;
    }
    map = static_cast<UniformBuffer*>(ptr);
    return true;
  };
  if (!makeUbo(uboPreBuf_, uboPreMem_, uboPre_)) return false;
  for (int i = 0; i < slotCount_; i++)
    if (!makeUbo(slots_[i].uboBuf, slots_[i].uboMem, slots_[i].ubo)) return false;
  if (opts_.exportBuffers) {
    // GPU-resident mode: CUDA imports these allocations and writes/reads them; no host mapping.
    if (!c_->createExportableBuffer(frameBytes_ * 2, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, uploadBuf_,
                                    uploadMem_, error))
      return false;
    if (!c_->createExportableBuffer(frameBytes_, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                    slots_[0].readbackBuf, slots_[0].readbackMem, error))
      return false;
  } else {
    // The CPU path also runs the GPU YUV conversion (lsfg_yuv_convert.h): the upload slots and
    // readback buffers are storage buffers for the conversion shaders, and the transfer usage
    // stays for the RGBA8 fallback path.
    if (!c_->createBuffer(frameBytes_ * 2,
                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          uploadBuf_, uploadMem_, error))
      return false;
    for (int i = 0; i < slotCount_; i++) {
      Slot& s = slots_[i];
      // Readback is consumed by the CPU as fast as possible: a write-combined (uncached) staging
      // mapping costs ~1 s per 1080p frame, so prefer a cached host type and fall back if absent.
      if (!c_->createBuffer(frameBytes_,
                            VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT |
                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            s.readbackBuf, s.readbackMem, error) &&
          !c_->createBuffer(frameBytes_,
                            VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            s.readbackBuf, s.readbackMem, error))
        return false;
    }
  }
  if (!opts_.exportBuffers) {
    void* ptr = nullptr;
    if (vkMapMemory(c_->device, uploadMem_, 0, frameBytes_ * 2, 0, &ptr) != VK_SUCCESS) {
      error = "map upload buffer failed";
      return false;
    }
    upload_ = static_cast<uint8_t*>(ptr);
    for (int i = 0; i < slotCount_; i++) {
      Slot& s = slots_[i];
      if (vkMapMemory(c_->device, s.readbackMem, 0, frameBytes_, 0, &ptr) != VK_SUCCESS) {
        error = "map readback buffer failed";
        return false;
      }
      s.readback = static_cast<uint8_t*>(ptr);
    }
  }
  return true;
}

bool Pipeline::createDescriptors(std::string& error) {
  std::vector<VkDescriptorSetLayoutBinding> layout(kBindingCount);
  uint32_t counts[4] = {};
  for (size_t i = 0; i < kBindingCount; i++) {
    layout[i].binding = kBindings[i].binding;
    layout[i].descriptorType = kBindings[i].type;
    layout[i].descriptorCount = kBindings[i].count;
    layout[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    const int slot = kBindings[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                         ? 0
                         : (kBindings[i].type == VK_DESCRIPTOR_TYPE_SAMPLER
                                ? 1
                                : (kBindings[i].type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ? 2 : 3));
    counts[slot] += kBindings[i].count;
  }
  VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  lci.bindingCount = uint32_t(layout.size());
  lci.pBindings = layout.data();
  if (vkCreateDescriptorSetLayout(c_->device, &lci, nullptr, &setLayout_) != VK_SUCCESS) {
    error = "vkCreateDescriptorSetLayout failed";
    return false;
  }
  const VkDescriptorType types[4] = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLER,
                                     VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
  VkDescriptorPoolSize sizes[4];
  for (int i = 0; i < 4; i++) sizes[i] = {types[i], counts[i]};
  const int setCount = slotCount_ + 1;  // main slots + pre-pass
  VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pci.maxSets = uint32_t(setCount);
  pci.poolSizeCount = 4;
  pci.pPoolSizes = sizes;
  // Pool sizes are totals across every set, not per set.
  for (int i = 0; i < 4; i++) sizes[i].descriptorCount = counts[i] * uint32_t(setCount);
  if (vkCreateDescriptorPool(c_->device, &pci, nullptr, &descPool_) != VK_SUCCESS) {
    error = "vkCreateDescriptorPool failed";
    return false;
  }
  std::vector<VkDescriptorSet> sets(static_cast<size_t>(setCount));
  VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  dsai.descriptorPool = descPool_;
  dsai.descriptorSetCount = uint32_t(setCount);
  std::vector<VkDescriptorSetLayout> setLayouts(size_t(setCount), setLayout_);
  dsai.pSetLayouts = setLayouts.data();
  if (vkAllocateDescriptorSets(c_->device, &dsai, sets.data()) != VK_SUCCESS) {
    error = "vkAllocateDescriptorSets failed";
    return false;
  }
  descPre_ = sets[size_t(slotCount_)];
  for (int i = 0; i < slotCount_; i++) slots_[i].descSet = sets[size_t(i)];

  // Pipeline layout: one descriptor set + 8 bytes of push constants (specialFlag, subiteration).
  VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PushConstants)};
  VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plci.setLayoutCount = 1;
  plci.pSetLayouts = &setLayout_;
  plci.pushConstantRangeCount = 1;
  plci.pPushConstantRanges = &pcr;
  if (vkCreatePipelineLayout(c_->device, &plci, nullptr, &pipeLayout_) != VK_SUCCESS) {
    error = "vkCreatePipelineLayout failed";
    return false;
  }

  // Fill descriptors: each main slot and the pre-pass gets a full set holding every binding used
  // by any shader; only the UBO buffer differs between sets.
  auto addView = [](std::vector<VkDescriptorImageInfo>& v, const Img* img) {
    VkDescriptorImageInfo ii{};
    ii.sampler = VK_NULL_HANDLE;
    ii.imageView = img->view;
    ii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    v.push_back(ii);
  };
  auto updateSet = [&](VkDescriptorSet set, VkBuffer ubo) -> bool {
    VkDescriptorBufferInfo bufInfo{ubo, 0, sizeof(UniformBuffer)};
    std::vector<std::vector<VkDescriptorImageInfo>> imageInfos(kBindingCount);
    std::vector<VkWriteDescriptorSet> writes;
    writes.reserve(kBindingCount);
    for (size_t i = 0; i < kBindingCount; i++) {
      const BindingSpec& bs = kBindings[i];
      VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      w.dstSet = set;
      w.dstBinding = bs.binding;
      w.descriptorCount = bs.count;
      w.descriptorType = bs.type;
      auto& v = imageInfos[i];
      v.reserve(bs.count);
      if (bs.type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
        w.pBufferInfo = &bufInfo;
      } else if (bs.type == VK_DESCRIPTOR_TYPE_SAMPLER) {
        for (uint32_t k = 0; k < bs.count; k++) {
          VkDescriptorImageInfo ii{};
          ii.sampler = samplers_[bs.binding - 1];
          v.push_back(ii);
        }
        w.pImageInfo = v.data();
      } else {
      switch (bs.binding) {
        case 4: addView(v, source_); break;
        case 5: case 6: for (int k = 0; k < 7; k++) addView(v, mip_[k]); break;
        case 7: case 8: for (int k = 0; k < 7; k++) addView(v, alphaFf0_[k]); break;
        case 9: case 10: for (int k = 0; k < 7; k++) addView(v, alphaFf1_[k]); break;
        case 11: case 12: for (int k = 0; k < 7; k++) addView(v, alphaFf2_[k]); break;
        case 13: case 14: for (int k = 0; k < 7; k++) addView(v, alphaRes_[k]); break;
        case 15: case 16: addView(v, betaFf_[0]); break;
        case 17: case 18: addView(v, betaFf_[1]); break;
        case 19: case 20: addView(v, betaFf_[2]); break;
        case 21: case 22: addView(v, betaFf_[3]); break;
        case 23: case 24: for (int k = 0; k < 6; k++) addView(v, betaMip_[k]); break;
        case 25: case 26: for (int k = 0; k < 7; k++) addView(v, gammaFf_[k][0]); break;
        case 27: case 28: for (int k = 0; k < 7; k++) addView(v, gammaFf_[k][1]); break;
        case 29: case 30: for (int k = 0; k < 7; k++) addView(v, gammaFf_[k][2]); break;
        case 31: case 32: for (int k = 0; k < 7; k++) addView(v, gammaFf_[k][3]); break;
        case 33: case 34: for (int k = 0; k < 7; k++) addView(v, gammaRes_[k]); break;
        case 35: case 36: for (int k = 0; k < 3; k++) addView(v, deltaFf_[k][0]); break;
        case 37: case 38: for (int k = 0; k < 3; k++) addView(v, deltaFf_[k][1]); break;
        case 39: case 40: for (int k = 0; k < 3; k++) addView(v, deltaFf_[k][2]); break;
        case 41: case 42: for (int k = 0; k < 3; k++) addView(v, deltaFf_[k][3]); break;
        case 43: case 44: for (int k = 0; k < 3; k++) addView(v, deltaRes_[k]); break;
        case 45: case 46: for (int k = 0; k < 3; k++) addView(v, epsFf_[k][0]); break;
        case 47: case 48: for (int k = 0; k < 3; k++) addView(v, epsFf_[k][1]); break;
        case 49: case 50: for (int k = 0; k < 3; k++) addView(v, epsFf_[k][2]); break;
        case 51: case 52: for (int k = 0; k < 3; k++) addView(v, epsFf_[k][3]); break;
        case 53: case 54: for (int k = 0; k < 3; k++) addView(v, epsRes_[k]); break;
        case 55: addView(v, output_); break;
        default: break;
      }
      if (v.size() != bs.count) {
        error = "descriptor binding " + std::to_string(bs.binding) + " has " +
                std::to_string(v.size()) + " views, expected " + std::to_string(bs.count);
        return false;
      }
      w.pImageInfo = v.data();
    }
    writes.push_back(w);
  }
    vkUpdateDescriptorSets(c_->device, uint32_t(writes.size()), writes.data(), 0, nullptr);
    return true;
  };
  if (!updateSet(descPre_, uboPreBuf_)) return false;
  for (int i = 0; i < slotCount_; i++)
    if (!updateSet(slots_[i].descSet, slots_[i].uboBuf)) return false;
  return true;
}

bool Pipeline::createPipelines(const std::wstring& dllPath, std::string& error) {
  for (int i = 0; i < kShaderCount; i++) {
    // mipmaps and generate have a single variant in every mode; the 24 intermediate shaders are
    // stored four times: quality (base), performance (+24), half quality (+48), half performance
    // (+72) -- the same arithmetic as lsfg-vk's ShaderLibrary::shader().
    const bool base = i == kMipmaps || i == kGenerate;
    const uint32_t offset =
        base ? 0u : (opts_.halfPrecision ? 48u : 0u) + (opts_.performance ? 24u : 0u);
    const uint32_t rid = kShaders[i].rid + offset;
    std::vector<uint32_t> words;
    if (!loadShaderResource(dllPath, rid, words, error)) {
      error = std::string("shader ") + kShaders[i].name + " (rid " + std::to_string(rid) + "): " +
              error;
      return false;
    }
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = words.size() * 4;
    smci.pCode = words.data();
    if (vkCreateShaderModule(c_->device, &smci, nullptr, &shaderMods_[i]) != VK_SUCCESS) {
      error = std::string("vkCreateShaderModule failed for ") + kShaders[i].name;
      return false;
    }
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = shaderMods_[i];
    ci.stage.pName = "main";
    ci.layout = pipeLayout_;
    const VkResult res = vkCreateComputePipelines(c_->device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipes_[i]);
    if (res != VK_SUCCESS) {
      error = std::string("vkCreateComputePipelines failed for ") + kShaders[i].name;
      return false;
    }
  }
  return true;
}

bool Pipeline::transitionAll(std::string& error) {
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkResetCommandBuffer(cmdPre_, 0);
  if (vkBeginCommandBuffer(cmdPre_, &bi) != VK_SUCCESS) {
    error = "vkBeginCommandBuffer failed";
    return false;
  }
  std::vector<VkImageMemoryBarrier> barriers;
  barriers.reserve(images_.size());
  for (const auto* img : images_) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                      VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.image = img->image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, img->layers};
    barriers.push_back(b);
  }
  vkCmdPipelineBarrier(cmdPre_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                       0, nullptr, 0, nullptr, uint32_t(barriers.size()), barriers.data());
  // Start from zeroed images so the first frame never depends on driver-allocated memory content.
  VkClearColorValue zero{};
  for (const auto* img : images_) {
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, img->layers};
    vkCmdClearColorImage(cmdPre_, img->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
  }
  VkMemoryBarrier clearBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  clearBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  clearBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                               VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
  vkCmdPipelineBarrier(cmdPre_, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                       1, &clearBarrier, 0, nullptr, 0, nullptr);
  vkEndCommandBuffer(cmdPre_);
  vkResetFences(c_->device, 1, &fencePre_);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmdPre_;
  if (vkQueueSubmit(c_->queue, 1, &si, fencePre_) != VK_SUCCESS) {
    error = "vkQueueSubmit failed";
    return false;
  }
  return waitFence(fencePre_, error);
}

uint8_t* Pipeline::uploadPrev() { return upload_ ? upload_ + frameBytes_ : nullptr; }
uint8_t* Pipeline::uploadCur() { return upload_; }
uint8_t* Pipeline::uploadSlot(int slot) {
  return upload_ ? upload_ + VkDeviceSize(slot & 1) * frameBytes_ : nullptr;
}
const uint8_t* Pipeline::readback(int slot) const {
  return (slot >= 0 && slot < slotCount_) ? slots_[slot].readback : nullptr;
}

bool Pipeline::exportBufferHandles(uint64_t& uploadHandle, uint64_t& readbackHandle,
                                   std::string& error) {
  uploadHandle = 0;
  readbackHandle = 0;
  if (!opts_.exportBuffers) {
    error = "the LSFG pipeline was not created in GPU-resident mode";
    return false;
  }
  if (!c_->exportMemoryHandle(uploadMem_, uploadHandle, error)) return false;
  if (!c_->exportMemoryHandle(slots_[0].readbackMem, readbackHandle, error)) {
    CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(uploadHandle)));
    uploadHandle = 0;
    return false;
  }
  return true;
}

void Pipeline::writeUbo(UniformBuffer* ubo, uint32_t iteration, float timestamp) {
  ubo->timestamp = timestamp;
  ubo->iteration = iteration;
  ubo->transferFunction = opts_.transferFunction;
  ubo->colorSpace = opts_.colorSpace;
  ubo->resolutionInvScale = 1.0f / flow_;
  ubo->uiThreshold = 0.5f;
}

void Pipeline::flushUbo(VkDeviceMemory mem) {
  VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
  range.memory = mem;
  range.offset = 0;
  range.size = VK_WHOLE_SIZE;
  vkFlushMappedMemoryRanges(c_->device, 1, &range);
}

bool Pipeline::waitFence(VkFence fence, std::string& error) {
  const VkResult res = vkWaitForFences(c_->device, 1, &fence, VK_TRUE, 10ull * 1000 * 1000 * 1000);
  if (res != VK_SUCCESS) {
    error = std::string("vkWaitForFences failed (") + std::to_string(int(res)) + ")";
    return false;
  }
  return true;
}

void Pipeline::dispatchPass(VkCommandBuffer cmd, int shader, uint32_t gx, uint32_t gy,
                            uint32_t special, uint32_t sub) {
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes_[shader]);
  const PushConstants pc{special, sub};
  vkCmdPushConstants(cmd, pipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
  vkCmdDispatch(cmd, std::max(1u, gx), std::max(1u, gy), 1);
}

void Pipeline::recordUploadAndPrePass(VkCommandBuffer cmd, uint32_t iteration) {
  const uint32_t curLayer = iteration & 1u;
  const uint32_t prevLayer = (iteration + 1u) & 1u;
  // regions[0] is the current frame (upload slot uploadCurSlot_), regions[1] the previous frame
  // (the other slot). The session may have left `prev` in the slot the previous pair's `cur` was
  // packed into, so the two buffer offsets are not always 0 and frameBytes_.
  const int curSlot = uploadCurSlot_ & 1;
  if (uploadYuv_ && yuv_.valid()) {
    // Packed YUV upload slots -> source_ layers on the GPU (ends with a compute->compute barrier).
    // When the previous frame was reused its layer still holds that frame's conversion.
    yuv_.recordUpload(cmd, curSlot, curLayer, prevLayer, yuvParams_, !yuvReusePrev_);
  } else {
    // A reused previous frame is still in its layer from the previous pair's pre-pass: copy only
    // the current frame (its upload slot is the one the host did not just overwrite).
    // Look-ahead submits the next pair's pre-pass while the previous pair's main pass is still in
    // flight on this queue: that main pass reads the source layers this copy overwrites, so the
    // copy waits for the previous main pass's compute stages to complete. (The packed-YUV branch
    // copies to a private staging buffer instead and puts the same wait in front of its shader.)
    {
      VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      mb.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, 1, &mb, 0, nullptr, 0, nullptr);
    }
    const int regionCount = yuvReusePrev_ ? 1 : 2;
    VkBufferImageCopy regions[2] = {};
    for (int k = 0; k < regionCount; k++) {
      regions[k].bufferOffset = VkDeviceSize(k == 0 ? curSlot : 1 - curSlot) * frameBytes_;
      regions[k].bufferRowLength = 0;
      regions[k].bufferImageHeight = 0;
      regions[k].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, k == 0 ? curLayer : prevLayer, 1};
      regions[k].imageOffset = {0, 0, 0};
      regions[k].imageExtent = {width_, height_, 1};
    }
    vkCmdCopyBufferToImage(cmd, uploadBuf_, source_->image, VK_IMAGE_LAYOUT_GENERAL, regionCount,
                           regions);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 1, &mb, 0, nullptr, 0, nullptr);
  }

  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout_, 0, 1, &descPre_, 0,
                          nullptr);
  const Dim fd{flowW_, flowH_};
  Dim gr = gridOf(fd, 63, 6);
  dispatchPass(cmd, kMipmaps, gr.w, gr.h, 0, 0);
  computeBarrier(cmd);
  for (int s = 0; s < 4; s++) {
    for (int i = 0; i < 7; i++) {
      const Dim d = s < 2 ? e1_[i] : e2_[i];
      gr = gridOf(d, 7, 3);
      dispatchPass(cmd, kAlpha0 + s, gr.w, gr.h, 0, uint32_t(i));
    }
    computeBarrier(cmd);
  }
  for (int s = 0; s < 4; s++) {
    gr = gridOf(e2_[6], 7, 3);
    dispatchPass(cmd, kBeta0 + s, gr.w, gr.h, 0, 0);
    computeBarrier(cmd);
  }
  gr = gridOf(e2_[6], 31, 5);
  dispatchPass(cmd, kBeta4, gr.w, gr.h, 0, 0);
  computeBarrier(cmd);
}

void Pipeline::recordMainPass(VkCommandBuffer cmd, int slot) {
  // Visibility of everything the pre-pass wrote (and earlier submits) before reading it here.
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                     VK_ACCESS_TRANSFER_READ_BIT;
  mb.dstAccessMask =
      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
  VkDescriptorSet set = slots_[slot].descSet;
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout_, 0, 1, &set, 0,
                          nullptr);

  for (uint32_t i = 0; i < 7; i++) {
    const Dim gr = gridOf(e2_[i], 7, 3);
    // Gamma chain for pyramid level i; gamma0/gamma4 at i==0 must not read the previous level.
    for (uint32_t s = 0; s < 5; s++) {
      const bool special = (i == 0 && (s == 0 || s == 4));
      dispatchPass(cmd, kGamma0 + int(s), gr.w, gr.h, special ? 1u : 0u, i);
      computeBarrier(cmd);
    }
    if (i < 4) continue;
    const uint32_t sub = i - 4;  // delta/epsilon slot 0..2
    for (uint32_t s = 0; s < 5; s++) {
      const bool special = (i == 4 && (s == 0 || s == 4));
      dispatchPass(cmd, kDelta0 + int(s), gr.w, gr.h, special ? 1u : 0u, sub);
      computeBarrier(cmd);
    }
    for (uint32_t s = 0; s < 5; s++) {
      const bool special = (i == 4 && (s == 0 || s == 4));
      dispatchPass(cmd, kEps0 + int(s), gr.w, gr.h, special ? 1u : 0u, sub);
      computeBarrier(cmd);
    }
  }

  const Dim gen{std::max(1u, (width_ + 15) >> 4), std::max(1u, (height_ + 15) >> 4)};
  dispatchPass(cmd, kGenerate, gen.w, gen.h, 0, 0);

  if (readbackYuv_ && yuv_.valid()) {
    // output_ -> packed YUV in the readback buffer on the GPU; the host copies planes only.
    yuv_.recordReadback(cmd, slot, yuvParams_);
    return;
  }

  // The generated frame lives in output_ (GENERAL); make it visible to the readback copy.
  VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  ib.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  ib.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  ib.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  ib.image = output_->image;
  ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0, 0, nullptr, 0, nullptr, 1, &ib);

  VkBufferImageCopy region{};
  region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.imageExtent = {width_, height_, 1};
  vkCmdCopyImageToBuffer(cmd, output_->image, VK_IMAGE_LAYOUT_GENERAL, slots_[slot].readbackBuf, 1,
                         &region);
}

bool Pipeline::submitPrePassLocked(uint32_t iteration, std::string& error) {
  // The previous pair's pre-pass precedes its main pass on the same queue, so it has normally
  // completed by the time the next pair is prepared; waiting here is a no-op in that case and
  // keeps the fence/command buffer safe if the previous main pass was never submitted.
  if (prePending_ && !waitPrePass(error)) return false;
  writeUbo(uboPre_, iteration, 0.0f);
  flushUbo(uboPreMem_);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkResetCommandBuffer(cmdPre_, 0);
  if (vkBeginCommandBuffer(cmdPre_, &bi) != VK_SUCCESS) {
    error = "vkBeginCommandBuffer(pre) failed";
    return false;
  }
  recordUploadAndPrePass(cmdPre_, iteration);
  vkEndCommandBuffer(cmdPre_);
  vkResetFences(c_->device, 1, &fencePre_);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmdPre_;
  if (vkQueueSubmit(c_->queue, 1, &si, fencePre_) != VK_SUCCESS) {
    error = "vkQueueSubmit(pre) failed";
    return false;
  }
  prePending_ = true;
  return true;
}

bool Pipeline::waitPrePass(std::string& error) {
  if (!prePending_) return true;
  if (!waitFence(fencePre_, error)) return false;
  prePending_ = false;
  return true;
}

bool Pipeline::runPrePass(uint32_t iteration, std::string& error) {
  if (!submitPrePassLocked(iteration, error)) return false;
  return waitPrePass(error);
}

bool Pipeline::submitPrePass(uint32_t iteration, std::string& error) {
  return submitPrePassLocked(iteration, error);
}

bool Pipeline::runMain(uint32_t iteration, float timestamp, int slot, std::string& error) {
  if (slot < 0 || slot >= slotCount_) {
    error = "LSFG main pass slot " + std::to_string(slot) + " is out of range";
    return false;
  }
  Slot& s = slots_[slot];
  // A slot is normally retired by waitSlot() before reuse; waiting here keeps an out-of-order
  // caller from resetting a fence or command buffer that is still pending.
  if (s.pending && !waitSlot(slot, error)) return false;
  writeUbo(s.ubo, iteration, timestamp);
  flushUbo(s.uboMem);

  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkResetCommandBuffer(s.cmdMain, 0);
  if (vkBeginCommandBuffer(s.cmdMain, &bi) != VK_SUCCESS) {
    error = "vkBeginCommandBuffer(main) failed";
    return false;
  }
  recordMainPass(s.cmdMain, slot);
  vkEndCommandBuffer(s.cmdMain);
  vkResetFences(c_->device, 1, &s.fence);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &s.cmdMain;
  if (vkQueueSubmit(c_->queue, 1, &si, s.fence) != VK_SUCCESS) {
    error = "vkQueueSubmit(main) failed";
    return false;
  }
  s.pending = true;
  return true;
}

bool Pipeline::waitSlot(int slot, std::string& error) {
  if (slot < 0 || slot >= slotCount_) {
    error = "LSFG slot " + std::to_string(slot) + " is out of range";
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

void Pipeline::waitIdle() {
  std::string ignored;
  waitPrePass(ignored);
  for (int i = 0; i < slotCount_; i++) {
    if (slots_[i].pending) waitSlot(i, ignored);
  }
}

}  // namespace lsfg
