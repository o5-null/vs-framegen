// lsfg4_vk_pipeline.cpp - official LSFG 4.0 Vulkan compute pipeline (see header).
#include "engines/lsfg/lsfg4_vk_pipeline.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace lsfg {
namespace {

struct PushConstants4 {
  uint32_t specialFlag;
  uint32_t subiteration;
  uint32_t specialFlag2;
};

struct PendingBarrier {
  VkImage image;
  VkImageSubresourceRange range;
  VkAccessFlags srcAccess;
  VkAccessFlags dstAccess;
};

}  // namespace

bool Lsfg4VkPipeline::init(VkDeviceCtx* ctx, const Lsfg4VkShaderSet& shaders, uint32_t width,
                           uint32_t height, const Options& options, std::string& error) {
  c_ = ctx;
  width_ = width;
  height_ = height;
  opts_ = options;
  flow_ = opts_.flow > 0.05f ? opts_.flow : 1.0f;
  opts_.flow = flow_;
  opts_.performance = false;  // 4.0 ships a single (quality) shader set
  frameBytes_ = VkDeviceSize(width) * height * 4;
  flowW_ = std::max(1u, uint32_t(float(width) * flow_));
  flowH_ = std::max(1u, uint32_t(float(height) * flow_));
  // lsfg-vk calculateMaxIters: clamp(ceil(log2(min(w,h) * flow)) - 2, 6, 10).
  const float scaledMin = float(std::min(width, height)) * flow_;
  const uint32_t n = uint32_t(std::ceil(std::log2(scaledMin)) - 2.0f);
  iters_ = std::min(10u, std::max(6u, n));

  sig_ = &lsfg4VkSignature();
  if (shaders.spirv.size() != sig_->shaders.size()) {
    error = "LSFG 4.0 shader set does not match the pipeline signature";
    c_ = nullptr;
    return false;
  }

  // The shaders use R8/R16/RG16/RGBA8 storage and sampled images (extended formats feature).
  VkFormat seen[16] = {};
  size_t seenCount = 0;
  for (const auto& img : sig_->images) {
    bool known = false;
    for (size_t i = 0; i < seenCount; i++)
      if (seen[i] == img.format) known = true;
    if (!known && seenCount < 16) seen[seenCount++] = img.format;
  }
  for (size_t i = 0; i < seenCount; i++) {
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(c_->phys, seen[i], &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) ||
        !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
      error = "Vulkan device does not support storage/sampled image format " +
              std::to_string(int(seen[i])) + " required by lsfg_model=4.0";
      shutdown();
      return false;
    }
  }

  // GPU-resident mode exports a single readback slot (same reason as lsfg::Pipeline).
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
  if (!createResources(error) || !createDescriptors(error) || !createPipelines(shaders, error) ||
      !buildStages(error)) {
    shutdown();
    return false;
  }
  if (!opts_.exportBuffers) {
    VkBuffer rb[kSlots] = {};
    for (int i = 0; i < slotCount_; i++) rb[i] = slots_[i].readbackBuf;
    if (!yuv_.init(c_, width_, height_, slotCount_, uploadBuf_, images_[inputImage_].subimages[0].image,
                   images_[outputImage_].subimages[0].image, rb, error)) {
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

void Lsfg4VkPipeline::shutdown() {
  if (!c_ || !c_->device) {
    c_ = nullptr;
    return;
  }
  waitIdle();
  yuv_.shutdown();
  VkDevice dev = c_->device;
  for (auto& img : images_) {
    for (auto& sub : img.subimages) {
      if (sub.view) vkDestroyImageView(dev, sub.view, nullptr);
      if (sub.image) vkDestroyImage(dev, sub.image, nullptr);
      if (sub.mem) vkFreeMemory(dev, sub.mem, nullptr);
    }
    img.subimages.clear();
  }
  images_.clear();
  for (auto& pipe : pipes_) {
    if (pipe) vkDestroyPipeline(dev, pipe, nullptr);
    pipe = VK_NULL_HANDLE;
  }
  pipes_.clear();
  for (auto& mod : shaderMods_) {
    if (mod) vkDestroyShaderModule(dev, mod, nullptr);
    mod = VK_NULL_HANDLE;
  }
  shaderMods_.clear();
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
  stages_.clear();
  sig_ = nullptr;
  c_ = nullptr;
}

bool Lsfg4VkPipeline::createResources(std::string& error) {
  const Lsfg4VkDim frame{width_, height_};
  const Lsfg4VkDim flow{flowW_, flowH_};
  images_.resize(sig_->images.size());
  inputImage_ = outputImage_ = UINT32_MAX;
  for (size_t idx = 0; idx < sig_->images.size(); idx++) {
    const auto& is = sig_->images[idx];
    Img& img = images_[idx];
    img.sig = &is;
    if (is.flags & kL4ImgExternalInput) inputImage_ = uint32_t(idx);
    if (is.flags & kL4ImgExternalOutput) outputImage_ = uint32_t(idx);
    const Lsfg4VkDim base = lsfg4VkApply(frame, flow, is.extent, false);
    VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                              VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (is.flags & kL4ImgExternalOutput) usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const bool isMip = (is.flags & kL4ImgMipmaps) != 0;
    const bool ceiled = (is.flags & kL4ImgCeiled) != 0;
    const bool external = (is.flags & (kL4ImgExternalInput | kL4ImgExternalOutput)) != 0;
    if (external) {
      // External input/output images are a single (possibly layered) image at the base extent.
      SubImage sub;
      sub.layers = is.count;
      if (!c_->createImage(base.w, base.h, is.format, is.count, usage, sub.image, sub.mem,
                           error)) {
        error = "LSFG 4.0 image " + std::to_string(idx) + ": " + error;
        return false;
      }
      img.subimages.push_back(sub);
    } else {
      for (uint32_t i = 0; i < is.count; i++) {
        const uint32_t bias = ceiled ? ((1u << i) - 1u) : 0u;
        const uint32_t w = std::max(1u, (base.w + bias) >> i);
        const uint32_t h = std::max(1u, (base.h + bias) >> i);
        const uint32_t layers = isMip ? 1u : is.count;
        SubImage sub;
        sub.layers = layers;
        if (!c_->createImage(w, h, is.format, layers, usage, sub.image, sub.mem, error)) {
          error = "LSFG 4.0 image " + std::to_string(idx) + ": " + error;
          return false;
        }
        img.subimages.push_back(sub);
        if (!isMip) break;
      }
    }
    const bool layered = img.subimages.size() == 1 && is.count > 1;
    for (auto& sub : img.subimages) {
      sub.view = c_->createView(sub.image, is.format, layered ? is.count : 1);
      if (!sub.view) {
        error = "vkCreateImageView failed (LSFG 4.0 image " + std::to_string(idx) + ")";
        return false;
      }
    }
  }
  if (inputImage_ == UINT32_MAX || outputImage_ == UINT32_MAX) {
    error = "LSFG 4.0 signature has no external input or output image";
    return false;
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
    if (vkCreateSampler(c_->device, &ci, nullptr, &out) != VK_SUCCESS)
      return VkSampler(VK_NULL_HANDLE);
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
    // CPU path also runs the GPU YUV conversion (lsfg_yuv_convert.h): staging buffers are storage
    // buffers for the conversion shaders; the transfer usage stays for the RGBA8 fallback path.
    if (!c_->createBuffer(frameBytes_ * 2,
                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          uploadBuf_, uploadMem_, error))
      return false;
    for (int i = 0; i < slotCount_; i++) {
      Slot& s = slots_[i];
      if (!c_->createBuffer(frameBytes_,
                            VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT |
                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            s.readbackBuf, s.readbackMem, error) &&
          !c_->createBuffer(frameBytes_,
                            VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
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

bool Lsfg4VkPipeline::createDescriptors(std::string& error) {
  const size_t descCount = sig_->descriptors.size();
  std::vector<uint32_t> counts(descCount, 1);
  for (size_t d = 0; d < descCount; d++) {
    const auto& desc = sig_->descriptors[d];
    uint32_t cnt = uint32_t(desc.resources.size());
    if (cnt == 1) {
      const auto& im = sig_->images[desc.resources.front()];
      if (im.flags & kL4ImgMipmaps) cnt = im.count;
    }
    counts[d] = cnt;
  }
  std::vector<VkDescriptorSetLayoutBinding> layout(4 + descCount);
  layout[0].binding = 0;
  layout[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  layout[0].descriptorCount = 1;
  layout[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  for (uint32_t b = 1; b <= 3; b++) {
    layout[b].binding = b;
    layout[b].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    layout[b].descriptorCount = 1;
    layout[b].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  }
  uint32_t sampledCount = 0, storageCount = 0;
  for (size_t d = 0; d < descCount; d++) {
    VkDescriptorSetLayoutBinding& lb = layout[4 + d];
    lb.binding = uint32_t(4 + d);
    lb.descriptorType = sig_->descriptors[d].storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                                     : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    lb.descriptorCount = counts[d];
    lb.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    if (sig_->descriptors[d].storage) storageCount += counts[d];
    else sampledCount += counts[d];
  }
  VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  lci.bindingCount = uint32_t(layout.size());
  lci.pBindings = layout.data();
  if (vkCreateDescriptorSetLayout(c_->device, &lci, nullptr, &setLayout_) != VK_SUCCESS) {
    error = "vkCreateDescriptorSetLayout failed";
    return false;
  }
  const int setCount = slotCount_ + 1;  // main slots + pre-pass
  const VkDescriptorPoolSize sizes[4] = {
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, uint32_t(setCount)},
      {VK_DESCRIPTOR_TYPE_SAMPLER, uint32_t(3 * setCount)},
      {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, sampledCount * uint32_t(setCount)},
      {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, storageCount * uint32_t(setCount)}};
  VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pci.maxSets = uint32_t(setCount);
  pci.poolSizeCount = 4;
  pci.pPoolSizes = sizes;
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

  VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PushConstants4)};
  VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plci.setLayoutCount = 1;
  plci.pSetLayouts = &setLayout_;
  plci.pushConstantRangeCount = 1;
  plci.pPushConstantRanges = &pcr;
  if (vkCreatePipelineLayout(c_->device, &plci, nullptr, &pipeLayout_) != VK_SUCCESS) {
    error = "vkCreatePipelineLayout failed";
    return false;
  }

  // Every set binds the same views; only the UBO differs between the pre-pass and main slots.
  std::vector<std::vector<VkDescriptorImageInfo>> infos(descCount);
  for (size_t d = 0; d < descCount; d++) {
    auto& v = infos[d];
    for (size_t r : sig_->descriptors[d].resources) {
      for (const auto& sub : images_[r].subimages) {
        VkDescriptorImageInfo ii{};
        ii.sampler = VK_NULL_HANDLE;
        ii.imageView = sub.view;
        ii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        v.push_back(ii);
      }
    }
    if (v.size() != counts[d]) {
      error = "LSFG 4.0 descriptor " + std::to_string(d) + " has " + std::to_string(v.size()) +
              " views, expected " + std::to_string(counts[d]);
      return false;
    }
  }
  auto updateSet = [&](VkDescriptorSet set, VkBuffer ubo) {
    VkDescriptorBufferInfo bufInfo{ubo, 0, sizeof(UniformBuffer)};
    std::vector<VkWriteDescriptorSet> writes;
    writes.reserve(layout.size());
    VkWriteDescriptorSet w0{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w0.dstSet = set;
    w0.dstBinding = 0;
    w0.descriptorCount = 1;
    w0.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    w0.pBufferInfo = &bufInfo;
    writes.push_back(w0);
    VkDescriptorImageInfo samplerInfo[3] = {};
    for (uint32_t b = 1; b <= 3; b++) {
      samplerInfo[b - 1].sampler = samplers_[b - 1];
      VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      w.dstSet = set;
      w.dstBinding = b;
      w.descriptorCount = 1;
      w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
      w.pImageInfo = &samplerInfo[b - 1];
      writes.push_back(w);
    }
    for (size_t d = 0; d < descCount; d++) {
      VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      w.dstSet = set;
      w.dstBinding = uint32_t(4 + d);
      w.descriptorCount = counts[d];
      w.descriptorType = sig_->descriptors[d].storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                                      : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
      w.pImageInfo = infos[d].data();
      writes.push_back(w);
    }
    vkUpdateDescriptorSets(c_->device, uint32_t(writes.size()), writes.data(), 0, nullptr);
  };
  updateSet(descPre_, uboPreBuf_);
  for (int i = 0; i < slotCount_; i++) updateSet(slots_[i].descSet, slots_[i].uboBuf);
  return true;
}

bool Lsfg4VkPipeline::createPipelines(const Lsfg4VkShaderSet& shaders, std::string& error) {
  const size_t n = sig_->shaders.size();
  shaderMods_.assign(n, VK_NULL_HANDLE);
  pipes_.assign(n, VK_NULL_HANDLE);
  for (size_t i = 0; i < n; i++) {
    const std::string& name = sig_->shaders[i].name;
    const std::vector<uint32_t>& words = shaders.spirv[i];
    if (words.empty() || words[0] != 0x07230203u) {
      error = "LSFG 4.0 shader " + name + " is empty or not SPIR-V";
      return false;
    }
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = words.size() * 4;
    smci.pCode = words.data();
    if (vkCreateShaderModule(c_->device, &smci, nullptr, &shaderMods_[i]) != VK_SUCCESS) {
      error = "vkCreateShaderModule failed for " + name;
      return false;
    }
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = shaderMods_[i];
    ci.stage.pName = "main";
    ci.layout = pipeLayout_;
    if (vkCreateComputePipelines(c_->device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipes_[i]) !=
        VK_SUCCESS) {
      error = "vkCreateComputePipelines failed for " + name;
      return false;
    }
  }
  return true;
}

bool Lsfg4VkPipeline::buildStages(std::string& error) {
  std::unordered_map<std::string, uint32_t> shaderIndex;
  for (size_t i = 0; i < sig_->shaders.size(); i++) shaderIndex[sig_->shaders[i].name] = uint32_t(i);
  const Lsfg4VkDim frame{width_, height_};
  const Lsfg4VkDim flow{flowW_, flowH_};
  std::unordered_map<std::string, uint32_t> indices;
  stages_.clear();
  stages_.resize(sig_->stages.size());
  for (size_t s = 0; s < sig_->stages.size(); s++) {
    Stage& st = stages_[s];
    std::string lastShader;
    for (size_t pi : sig_->stages[s].passes) {
      const auto& pass = sig_->passes[pi];
      for (size_t in : pass.inputs) st.sampledImages.push_back(uint32_t(in));
      for (size_t out : pass.outputs) st.storageImages.push_back(uint32_t(out));
      auto sit = shaderIndex.find(pass.shader);
      if (sit == shaderIndex.end()) {
        error = "LSFG 4.0 pass references unknown shader " + pass.shader;
        return false;
      }
      if (st.subStages.empty() || lastShader != pass.shader) {
        SubStage ss;
        ss.shader = sit->second;
        st.subStages.push_back(ss);
        lastShader = pass.shader;
      }
      SubIteration it;
      it.index = indices[pass.shader]++;
      it.dispatch = lsfg4VkApply(frame, flow, pass.dispatch,
                                 (pass.flags & kL4PassTwiceAsWide) != 0);
      it.flags = pass.flags;
      st.subStages.back().iterations.push_back(it);
    }
  }
  // SkipTrailing / SkipLeading decide which iterations run at this resolution; the first
  // non-skipped SkipLeading iteration gets the Special flag.
  for (auto& st : stages_) {
    for (auto& ss : st.subStages) {
      const auto tit = indices.find(sig_->shaders[ss.shader].name);
      const int64_t total = tit == indices.end() ? 0 : int64_t(tit->second);
      for (auto& it : ss.iterations) {
        if (it.flags & kL4PassSkipTrailing) {
          it.skip = it.index >= iters_;
        } else if (it.flags & kL4PassSkipLeading) {
          const int64_t lead = total - int64_t(iters_);
          it.skip = int64_t(it.index) < lead;
          if (int64_t(it.index) == lead) it.flags |= kL4PassSpecial;
        }
      }
    }
  }
  splitStage_ = sig_->splitIndices.empty() ? stages_.size() : sig_->splitIndices.front();
  if (splitStage_ > stages_.size()) {
    error = "LSFG 4.0 signature split index is out of range";
    return false;
  }
  return true;
}

bool Lsfg4VkPipeline::transitionAll(std::string& error) {
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkResetCommandBuffer(cmdPre_, 0);
  if (vkBeginCommandBuffer(cmdPre_, &bi) != VK_SUCCESS) {
    error = "vkBeginCommandBuffer failed";
    return false;
  }
  std::vector<VkImageMemoryBarrier> barriers;
  for (const auto& img : images_) {
    for (const auto& sub : img.subimages) {
      VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      b.srcAccessMask = 0;
      b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                        VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
      b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      b.image = sub.image;
      b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, sub.layers};
      barriers.push_back(b);
    }
  }
  vkCmdPipelineBarrier(cmdPre_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                       0, nullptr, 0, nullptr, uint32_t(barriers.size()), barriers.data());
  // Zero every image so the first frames never depend on driver memory content (betaTemporalImage
  // is read before it is written on the first pre-pass).
  VkClearColorValue zero{};
  for (const auto& img : images_) {
    for (const auto& sub : img.subimages) {
      VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, sub.layers};
      vkCmdClearColorImage(cmdPre_, sub.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
    }
  }
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                     VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
  vkCmdPipelineBarrier(cmdPre_, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                       1, &mb, 0, nullptr, 0, nullptr);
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

uint8_t* Lsfg4VkPipeline::uploadPrev() { return upload_ ? upload_ + frameBytes_ : nullptr; }
uint8_t* Lsfg4VkPipeline::uploadCur() { return upload_; }
uint8_t* Lsfg4VkPipeline::uploadSlot(int slot) {
  return upload_ ? upload_ + VkDeviceSize(slot & 1) * frameBytes_ : nullptr;
}
const uint8_t* Lsfg4VkPipeline::readback(int slot) const {
  return (slot >= 0 && slot < slotCount_) ? slots_[slot].readback : nullptr;
}

bool Lsfg4VkPipeline::exportBufferHandles(uint64_t& uploadHandle, uint64_t& readbackHandle,
                                          std::string& error) {
  uploadHandle = 0;
  readbackHandle = 0;
  if (!opts_.exportBuffers) {
    error = "the LSFG 4.0 pipeline was not created in GPU-resident mode";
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

void Lsfg4VkPipeline::writeUbo(UniformBuffer* ubo, uint32_t iteration, float timestamp) {
  ubo->timestamp = timestamp;
  ubo->iteration = iteration;
  ubo->transferFunction = opts_.transferFunction;
  ubo->colorSpace = opts_.colorSpace;
  ubo->resolutionInvScale = 1.0f / flow_;
  ubo->uiThreshold = 0.5f;
}

void Lsfg4VkPipeline::flushUbo(VkDeviceMemory mem) {
  VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
  range.memory = mem;
  range.offset = 0;
  range.size = VK_WHOLE_SIZE;
  vkFlushMappedMemoryRanges(c_->device, 1, &range);
}

bool Lsfg4VkPipeline::waitFence(VkFence fence, std::string& error) {
  const VkResult res =
      vkWaitForFences(c_->device, 1, &fence, VK_TRUE, 10ull * 1000 * 1000 * 1000);
  if (res != VK_SUCCESS) {
    error = std::string("vkWaitForFences failed (") + std::to_string(int(res)) + ")";
    return false;
  }
  return true;
}

void Lsfg4VkPipeline::recordStages(VkCommandBuffer cmd, size_t beginStage, size_t endStage,
                                   VkDescriptorSet set) {
  if (beginStage >= endStage) return;
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout_, 0, 1, &set, 0,
                          nullptr);
  std::unordered_map<VkImage, PendingBarrier> pending;
  auto touch = [&](uint32_t imgIdx, VkAccessFlags dstAccess) {
    for (const auto& sub : images_[imgIdx].subimages) {
      auto it = pending.find(sub.image);
      if (it != pending.end()) {
        it->second.dstAccess = dstAccess;
      } else {
        PendingBarrier b;
        b.image = sub.image;
        b.range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, sub.layers};
        b.srcAccess = 0;
        b.dstAccess = dstAccess;
        pending.emplace(sub.image, b);
      }
    }
  };
  auto carry = [&](uint32_t imgIdx, VkAccessFlags srcAccess, VkAccessFlags dstAccess) {
    for (const auto& sub : images_[imgIdx].subimages) {
      PendingBarrier b;
      b.image = sub.image;
      b.range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, sub.layers};
      b.srcAccess = srcAccess;
      b.dstAccess = dstAccess;
      pending[sub.image] = b;
    }
  };
  for (size_t s = beginStage; s < endStage; s++) {
    const Stage& stage = stages_[s];
    for (uint32_t idx : stage.sampledImages) touch(idx, VK_ACCESS_SHADER_READ_BIT);
    for (uint32_t idx : stage.storageImages) touch(idx, VK_ACCESS_SHADER_WRITE_BIT);
    if (!pending.empty()) {
      std::vector<VkImageMemoryBarrier> bars;
      bars.reserve(pending.size());
      for (const auto& kv : pending) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = kv.second.srcAccess;
        b.dstAccessMask = kv.second.dstAccess;
        b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.image = kv.second.image;
        b.subresourceRange = kv.second.range;
        bars.push_back(b);
      }
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
                           uint32_t(bars.size()), bars.data());
      pending.clear();
    }
    for (const auto& ss : stage.subStages) {
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes_[ss.shader]);
      for (const auto& it : ss.iterations) {
        if (it.skip) continue;
        PushConstants4 pc{};
        pc.specialFlag = (it.flags & kL4PassSpecial) ? 1u : 0u;
        pc.subiteration = it.index;
        pc.specialFlag2 = (it.flags & kL4PassSpecial2) ? 1u : 0u;
        vkCmdPushConstants(cmd, pipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, std::max(1u, it.dispatch.w), std::max(1u, it.dispatch.h), 1);
      }
    }
    for (uint32_t idx : stage.sampledImages)
      carry(idx, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
    for (uint32_t idx : stage.storageImages)
      carry(idx, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
  }
}

void Lsfg4VkPipeline::recordUploadAndPrePass(VkCommandBuffer cmd, uint32_t iteration) {
  const uint32_t curLayer = iteration & 1u;
  const uint32_t prevLayer = (iteration + 1u) & 1u;
  // regions[0] is the current frame (upload slot uploadCurSlot_), regions[1] the previous frame
  // (the other slot); see lsfg::Pipeline::recordUploadAndPrePass.
  const int curSlot = uploadCurSlot_ & 1;
  if (uploadYuv_ && yuv_.valid()) {
    // Packed YUV upload slots -> source image layers on the GPU (ends with a compute barrier).
    // When the previous frame was reused its layer still holds that frame's conversion.
    yuv_.recordUpload(cmd, curSlot, curLayer, prevLayer, yuvParams_, !yuvReusePrev_);
  } else {
    // A reused previous frame is still in its layer from the previous pair's pre-pass.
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
    vkCmdCopyBufferToImage(cmd, uploadBuf_, images_[inputImage_].subimages[0].image,
                           VK_IMAGE_LAYOUT_GENERAL, regionCount, regions);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 1, &mb, 0, nullptr, 0, nullptr);
  }
  recordStages(cmd, 0, splitStage_, descPre_);
}

void Lsfg4VkPipeline::recordMainPass(VkCommandBuffer cmd, int slot) {
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask =
      VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
  mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
  recordStages(cmd, splitStage_, stages_.size(), slots_[slot].descSet);
  if (readbackYuv_ && yuv_.valid()) {
    // Generated frame -> packed YUV in the readback buffer on the GPU.
    yuv_.recordReadback(cmd, slot, yuvParams_);
    return;
  }
  VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  ib.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  ib.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  ib.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  ib.image = images_[outputImage_].subimages[0].image;
  ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0, 0, nullptr, 0, nullptr, 1, &ib);
  VkBufferImageCopy region{};
  region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.imageExtent = {width_, height_, 1};
  vkCmdCopyImageToBuffer(cmd, images_[outputImage_].subimages[0].image,
                         VK_IMAGE_LAYOUT_GENERAL, slots_[slot].readbackBuf, 1, &region);
}

bool Lsfg4VkPipeline::submitPrePassLocked(uint32_t iteration, std::string& error) {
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

bool Lsfg4VkPipeline::waitPrePass(std::string& error) {
  if (!prePending_) return true;
  if (!waitFence(fencePre_, error)) return false;
  prePending_ = false;
  return true;
}

bool Lsfg4VkPipeline::runPrePass(uint32_t iteration, std::string& error) {
  if (!submitPrePassLocked(iteration, error)) return false;
  return waitPrePass(error);
}

bool Lsfg4VkPipeline::submitPrePass(uint32_t iteration, std::string& error) {
  return submitPrePassLocked(iteration, error);
}

bool Lsfg4VkPipeline::runMain(uint32_t iteration, float timestamp, int slot, std::string& error) {
  if (slot < 0 || slot >= slotCount_) {
    error = "LSFG 4.0 main pass slot " + std::to_string(slot) + " is out of range";
    return false;
  }
  Slot& s = slots_[slot];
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

bool Lsfg4VkPipeline::waitSlot(int slot, std::string& error) {
  if (slot < 0 || slot >= slotCount_) {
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

void Lsfg4VkPipeline::waitIdle() {
  std::string ignored;
  waitPrePass(ignored);
  for (int i = 0; i < slotCount_; i++) {
    if (slots_[i].pending) waitSlot(i, ignored);
  }
}

}  // namespace lsfg
