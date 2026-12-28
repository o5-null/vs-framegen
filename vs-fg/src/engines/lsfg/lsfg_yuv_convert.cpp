// lsfg_yuv_convert.cpp - GPU-side YUV420P8 <-> RGBA8 conversion pipelines (see the header).
#include "engines/lsfg/lsfg_yuv_convert.h"

#include "engines/lsfg/lsfg_yuv_shaders.h"

namespace lsfg {

namespace {

const VkFormat kRgba8 = VK_FORMAT_R8G8B8A8_UNORM;

// A 2D view of one layer of a layered image (the shaders write one source layer per dispatch).
VkImageView makeLayerView(VkDevice dev, VkImage image, uint32_t layer) {
  VkImageViewCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  ci.image = image;
  ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  ci.format = kRgba8;
  ci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
  VkImageView view = VK_NULL_HANDLE;
  if (vkCreateImageView(dev, &ci, nullptr, &view) != VK_SUCCESS) return VK_NULL_HANDLE;
  return view;
}

bool makeModule(VkDevice dev, const uint32_t* words, size_t count, VkShaderModule& out,
                std::string& error) {
  VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  ci.codeSize = count * sizeof(uint32_t);
  ci.pCode = words;
  if (vkCreateShaderModule(dev, &ci, nullptr, &out) != VK_SUCCESS) {
    error = "vkCreateShaderModule failed (yuv convert)";
    return false;
  }
  return true;
}

}  // namespace

bool YuvConvert::init(VkDeviceCtx* ctx, uint32_t width, uint32_t height, int slotCount,
                      VkBuffer uploadBuf, VkImage sourceImage, VkImage outputImage,
                      const VkBuffer* readbackBufs, std::string& error) {
  static_assert(sizeof(Push) == 76, "push constant block must match the shaders");
  c_ = ctx;
  width_ = width;
  height_ = height;
  VkDevice dev = c_->device;

  // One descriptor set layout shared by both shaders: binding 0 storage buffer (YUV upload), 1/2
  // storage images (source layer / generated frame), 3 storage buffer (YUV readback).
  VkDescriptorSetLayoutBinding bindings[4] = {};
  bindings[0] = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bindings[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bindings[2] = {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bindings[3] = {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  lci.bindingCount = 4;
  lci.pBindings = bindings;
  if (vkCreateDescriptorSetLayout(dev, &lci, nullptr, &setLayout_) != VK_SUCCESS) {
    error = "vkCreateDescriptorSetLayout failed (yuv convert)";
    return false;
  }
  VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
  VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plci.setLayoutCount = 1;
  plci.pSetLayouts = &setLayout_;
  plci.pushConstantRangeCount = 1;
  plci.pPushConstantRanges = &pcr;
  if (vkCreatePipelineLayout(dev, &plci, nullptr, &pipeLayout_) != VK_SUCCESS) {
    error = "vkCreatePipelineLayout failed (yuv convert)";
    return false;
  }

  sourceViews_[0] = makeLayerView(dev, sourceImage, 0);
  sourceViews_[1] = makeLayerView(dev, sourceImage, 1);
  outputView_ = c_->createView(outputImage, kRgba8, 1);
  if (!sourceViews_[0] || !sourceViews_[1] || !outputView_) {
    error = "vkCreateImageView failed (yuv convert)";
    return false;
  }

  if (!makeModule(dev, kYuv420ToRgba8Spirv, sizeof(kYuv420ToRgba8Spirv) / sizeof(uint32_t), inMod_,
                  error) ||
      !makeModule(dev, kRgba8ToYuv420Spirv, sizeof(kRgba8ToYuv420Spirv) / sizeof(uint32_t), outMod_,
                  error))
    return false;
  auto makePipe = [&](VkShaderModule mod, VkPipeline& pipe) -> bool {
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = mod;
    ci.stage.pName = "main";
    ci.layout = pipeLayout_;
    return vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &pipe) == VK_SUCCESS;
  };
  if (!makePipe(inMod_, inPipe_) || !makePipe(outMod_, outPipe_)) {
    error = "vkCreateComputePipelines failed (yuv convert)";
    return false;
  }

  // Two input sets (one per source layer) plus one output set per readback slot; every set fills
  // all four bindings, the unused ones pointing at valid objects.
  if (slotCount < 1 || slotCount > 2) {
    error = "YuvConvert: invalid slot count " + std::to_string(slotCount);
    return false;
  }
  const int setCount = 2 + slotCount;
  VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, uint32_t(2 * setCount)},
                                   {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, uint32_t(2 * setCount)}};
  VkDescriptorPoolCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dci.maxSets = uint32_t(setCount);
  dci.poolSizeCount = 2;
  dci.pPoolSizes = sizes;
  if (vkCreateDescriptorPool(dev, &dci, nullptr, &pool_) != VK_SUCCESS) {
    error = "vkCreateDescriptorPool failed (yuv convert)";
    return false;
  }
  VkDescriptorSet sets[4] = {};
  VkDescriptorSetLayout layouts[4] = {};
  for (int i = 0; i < setCount; i++) layouts[i] = setLayout_;
  VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  dsai.descriptorPool = pool_;
  dsai.descriptorSetCount = uint32_t(setCount);
  dsai.pSetLayouts = layouts;
  if (vkAllocateDescriptorSets(dev, &dsai, sets) != VK_SUCCESS) {
    error = "vkAllocateDescriptorSets failed (yuv convert)";
    return false;
  }
  inSets_[0] = sets[0];
  inSets_[1] = sets[1];
  for (int i = 0; i < slotCount; i++) outSets_[i] = sets[2 + i];

  // Device-local output buffers for the readback shader (see the header: host-visible storage
  // stores from shaders are far too slow). The readback shader only fills the packed YUV part
  // (packedBytes_), not the whole 4-byte-per-pixel slot.
  const uint32_t cw = (width_ + 1u) / 2u;
  const uint32_t ch = (height_ + 1u) / 2u;
  const uint32_t yStride = (width_ + 3u) & ~3u;
  const uint32_t cwStride = (cw + 3u) & ~3u;
  slotBytes_ = VkDeviceSize(width_) * height_ * 4u;
  packedBytes_ = VkDeviceSize(yStride) * height_ + 2u * VkDeviceSize(cwStride) * ch;
  uploadBuf_ = uploadBuf;
  if (!c_->createBuffer(packedBytes_ * 2u,
                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, uploadDevBuf_, uploadDevMem_, error)) {
    error = "YuvConvert: " + error;
    return false;
  }
  for (int i = 0; i < slotCount; i++) {
    readbackBufs_[i] = readbackBufs[i];
    if (!c_->createBuffer(packedBytes_, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, yuvBufs_[i], yuvMems_[i], error)) {
      error = "YuvConvert: " + error;
      return false;
    }
  }

  auto writeSet = [&](VkDescriptorSet set, VkBuffer yuvBuf, VkImageView layerView,
                      VkBuffer readbackBuf) {
    VkDescriptorBufferInfo b0{yuvBuf, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo b3{readbackBuf, 0, VK_WHOLE_SIZE};
    VkDescriptorImageInfo i1{VK_NULL_HANDLE, layerView, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo i2{VK_NULL_HANDLE, outputView_, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w[4] = {};
    for (int k = 0; k < 4; k++) {
      w[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      w[k].dstSet = set;
      w[k].dstBinding = uint32_t(k);
      w[k].descriptorCount = 1;
    }
    w[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w[0].pBufferInfo = &b0;
    w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    w[1].pImageInfo = &i1;
    w[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    w[2].pImageInfo = &i2;
    w[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w[3].pBufferInfo = &b3;
    vkUpdateDescriptorSets(dev, 4, w, 0, nullptr);
  };
  for (int layer = 0; layer < 2; layer++)
    writeSet(inSets_[layer], uploadDevBuf_, sourceViews_[layer], readbackBufs[0]);
  for (int i = 0; i < slotCount; i++)
    writeSet(outSets_[i], uploadDevBuf_, sourceViews_[0], yuvBufs_[i]);
  return true;
}

void YuvConvert::shutdown() {
  if (!c_ || !c_->device) {
    c_ = nullptr;
    return;
  }
  VkDevice dev = c_->device;
  for (int i = 0; i < 2; i++) {
    if (yuvBufs_[i]) vkDestroyBuffer(dev, yuvBufs_[i], nullptr);
    if (yuvMems_[i]) vkFreeMemory(dev, yuvMems_[i], nullptr);
    yuvBufs_[i] = VK_NULL_HANDLE;
    yuvMems_[i] = VK_NULL_HANDLE;
    readbackBufs_[i] = VK_NULL_HANDLE;
  }
  if (uploadDevBuf_) vkDestroyBuffer(dev, uploadDevBuf_, nullptr);
  if (uploadDevMem_) vkFreeMemory(dev, uploadDevMem_, nullptr);
  uploadDevBuf_ = VK_NULL_HANDLE;
  uploadDevMem_ = VK_NULL_HANDLE;
  uploadBuf_ = VK_NULL_HANDLE;
  if (inPipe_) vkDestroyPipeline(dev, inPipe_, nullptr);
  if (outPipe_) vkDestroyPipeline(dev, outPipe_, nullptr);
  if (inMod_) vkDestroyShaderModule(dev, inMod_, nullptr);
  if (outMod_) vkDestroyShaderModule(dev, outMod_, nullptr);
  if (pool_) vkDestroyDescriptorPool(dev, pool_, nullptr);
  if (pipeLayout_) vkDestroyPipelineLayout(dev, pipeLayout_, nullptr);
  if (setLayout_) vkDestroyDescriptorSetLayout(dev, setLayout_, nullptr);
  for (auto& v : sourceViews_) {
    if (v) vkDestroyImageView(dev, v, nullptr);
    v = VK_NULL_HANDLE;
  }
  if (outputView_) vkDestroyImageView(dev, outputView_, nullptr);
  outputView_ = VK_NULL_HANDLE;
  inPipe_ = outPipe_ = VK_NULL_HANDLE;
  inMod_ = outMod_ = VK_NULL_HANDLE;
  pool_ = VK_NULL_HANDLE;
  pipeLayout_ = VK_NULL_HANDLE;
  setLayout_ = VK_NULL_HANDLE;
  inSets_[0] = inSets_[1] = outSets_[0] = outSets_[1] = VK_NULL_HANDLE;
  c_ = nullptr;
}

void YuvConvert::push(VkCommandBuffer cmd, uint32_t baseOffset, const YuvConvertParams& p) const {
  Push pc{};
  pc.baseOffset = baseOffset;
  pc.width = width_;
  pc.height = height_;
  pc.kr = p.kr;
  pc.kg = p.kg;
  pc.kb = p.kb;
  pc.lumaOffset = p.lumaOffset;
  pc.lumaScale = p.lumaScale;
  pc.chromaOffset = p.chromaOffset;
  pc.chromaScale = p.chromaScale;
  pc.lumaOutOffset = p.lumaOutOffset;
  pc.lumaOutScale = p.lumaOutScale;
  pc.chromaOutOffset = p.chromaOutOffset;
  pc.chromaOutScale = p.chromaOutScale;
  pc.shiftY = p.shiftY;
  // The shaders divide with a Markstein step: the host supplies correctly rounded reciprocals of
  // the exact float denominators the CPU kernels divide by (GPU '/' is only ~2 ulp accurate).
  const float cbDen = 2.0f * (1.0f - p.kb);
  const float crDen = 2.0f * (1.0f - p.kr);
  pc.kgInv = float(1.0 / double(p.kg));
  pc.cbDenInv = float(1.0 / double(cbDen));
  pc.crDenInv = float(1.0 / double(crDen));
  vkCmdPushConstants(cmd, pipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
}

void YuvConvert::recordUpload(VkCommandBuffer cmd, int curSlot, uint32_t curLayer,
                              uint32_t prevLayer, const YuvConvertParams& p, bool convertPrev) {
  if (!valid()) return;
  const uint32_t cur = uint32_t(curSlot) & 1u;
  const uint32_t other = 1u - cur;
  // Copy the packed YUV slot(s) to the device-local staging buffer with the DMA engine: the input
  // shader then reads device-local memory instead of host-visible memory over PCIe.
  VkBufferCopy regions[2] = {};
  uint32_t regionCount = 0;
  regions[regionCount++] = {VkDeviceSize(cur) * slotBytes_, VkDeviceSize(cur) * packedBytes_,
                            packedBytes_};
  if (convertPrev)
    regions[regionCount++] = {VkDeviceSize(other) * slotBytes_, VkDeviceSize(other) * packedBytes_,
                              packedBytes_};
  vkCmdCopyBuffer(cmd, uploadBuf_, uploadDevBuf_, regionCount, regions);
  // One barrier for both hazards: the DMA copy's writes to the staging buffer must be visible to
  // the input shader, and the previous pair's main pass (compute stages submitted earlier on this
  // queue) must finish reading the source layers before the shader overwrites them. The copy itself
  // touches only the staging buffer, so it may overlap the tail of the previous main pass.
  VkMemoryBarrier mb{};
  mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
  mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT |
                     VK_ACCESS_SHADER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd,
                       VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);

  const uint32_t gx = (width_ + 7u) / 8u;
  const uint32_t gy = (height_ + 7u) / 8u;
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, inPipe_);
  const int count = convertPrev ? 2 : 1;
  for (int k = 0; k < count; k++) {
    const uint32_t slot = k == 0 ? cur : other;
    const uint32_t layer = (k == 0 ? curLayer : prevLayer) & 1u;
    VkDescriptorSet set = inSets_[layer];
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout_, 0, 1, &set, 0,
                            nullptr);
    push(cmd, uint32_t(VkDeviceSize(slot) * packedBytes_), p);
    vkCmdDispatch(cmd, gx, gy, 1);
  }
  // Source layers are sampled by the pre-pass shaders recorded after this on the same queue.
  VkMemoryBarrier mb2{};
  mb2.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
  mb2.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  mb2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb2, 0, nullptr, 0, nullptr);
}

void YuvConvert::recordReadback(VkCommandBuffer cmd, int slot, const YuvConvertParams& p) {
  if (!valid()) return;
  // The generate pass wrote the output image with compute shader stores.
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, outPipe_);
  VkDescriptorSet set = outSets_[slot & 1];
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout_, 0, 1, &set, 0,
                          nullptr);
  push(cmd, 0, p);
  const uint32_t cw = (width_ + 1u) / 2u;
  const uint32_t ch = (height_ + 1u) / 2u;
  vkCmdDispatch(cmd, (cw + 31u) / 32u, (ch + 7u) / 8u, 1);
  // Shader output -> host-visible readback buffer through the copy engine (DMA over PCIe).
  VkMemoryBarrier mb2{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb2.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  mb2.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0, 1, &mb2, 0, nullptr, 0, nullptr);
  // Only the packed YUV bytes are copied (1.5 bytes per pixel, not the whole 4-byte slot).
  VkBufferCopy region{0, 0, packedBytes_};
  vkCmdCopyBuffer(cmd, yuvBufs_[slot & 1], readbackBufs_[slot & 1], 1, &region);
}

}  // namespace lsfg
