#pragma once
// Command-buffer recording, submission and barrier helpers for NgxVkRunner (split out of
// ngx_vk_runner.h). Included by ngx_vk_runner.h inside namespace vdlssg after the class
// declaration.

inline bool NgxVkRunner::beginCommand(int slot, std::string& error) {
  if (slot < 0 || slot >= kSlots) {
    error = "vdlssg: vulkan channel: slot out of range";
    return false;
  }
  if (deviceLost_) {
    error = "vdlssg: vulkan channel: the Vulkan device was lost";
    return false;
  }
  if (api_.resetCommandBuffer(cmd_[slot], 0) != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkResetCommandBuffer failed";
    return false;
  }
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (api_.beginCommandBuffer(cmd_[slot], &bi) != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkBeginCommandBuffer failed";
    return false;
  }
  return true;
}

inline bool NgxVkRunner::endDiscard(int slot) {
  return api_.endCommandBuffer(cmd_[slot]) == VK_SUCCESS;
}

// Ends cmd_[slot] and submits it on fence_[slot] without waiting; waitSlotFence() collects it.
// The caller has waited the slot's previous submission (waitSlotFence) before recording.
inline bool NgxVkRunner::submitSlot(int slot, std::string& error) {
  if (deviceLost_) {
    error = "vdlssg: vulkan channel: the Vulkan device was lost";
    return false;
  }
  VkResult vr = api_.endCommandBuffer(cmd_[slot]);
  if (vr != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkEndCommandBuffer failed";
    return false;
  }
  vr = api_.resetFences(device_, 1, &fence_[slot]);
  if (vr != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkResetFences failed (" + std::to_string(int(vr)) + ")";
    return false;
  }
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd_[slot];
  vr = api_.queueSubmit(queue_, 1, &si, fence_[slot]);
  if (vr == VK_ERROR_DEVICE_LOST) deviceLost_ = true;
  if (vr != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkQueueSubmit failed (" + std::to_string(int(vr)) + ")";
    return false;
  }
  inFlight_[slot] = true;
  return true;
}

inline bool NgxVkRunner::waitSlotFence(int slot, std::string& error) {
  if (slot < 0 || slot >= kSlots) {
    error = "vdlssg: vulkan channel: slot out of range";
    return false;
  }
  if (deviceLost_) {
    error = "vdlssg: vulkan channel: the Vulkan device was lost";
    return false;
  }
  if (!inFlight_[slot]) return true;
  const VkResult vr = api_.waitForFences(device_, 1, &fence_[slot], VK_TRUE, kFenceTimeoutNs);
  if (vr == VK_TIMEOUT) {
    error = "vdlssg: vulkan channel: vkWaitForFences timed out after 5 s";
    return false;
  }
  if (vr == VK_ERROR_DEVICE_LOST) deviceLost_ = true;
  if (vr != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkWaitForFences failed (" + std::to_string(int(vr)) + ")";
    return false;
  }
  inFlight_[slot] = false;
  return true;
}

// Records the failure of the command buffer being recorded on slot (closes it without
// submitting) and fills error with the stage message.
inline void NgxVkRunner::failSlot(int slot, const char* stage, std::string& error) {
  const bool ended = endDiscard(slot);
  if (error.empty()) {
    error = std::string("vdlssg: vulkan channel: ") + stage + " failed";
    if (!ended) error += " (and vkEndCommandBuffer failed)";
  }
}

inline void NgxVkRunner::transitionToGeneral(VkCommandBuffer cmd, VkImage image) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = 0;
  b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
  b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = image;
  b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  b.subresourceRange.baseMipLevel = 0;
  b.subresourceRange.levelCount = 1;
  b.subresourceRange.baseArrayLayer = 0;
  b.subresourceRange.layerCount = 1;
  api_.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                          nullptr, 0, nullptr, 1, &b);
}

inline void NgxVkRunner::memoryBarrier(VkCommandBuffer cmd, VkAccessFlags srcAccess,
                                       VkAccessFlags dstAccess) {
  VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  b.srcAccessMask = srcAccess;
  b.dstAccessMask = dstAccess;
  // Host accesses are only supported by VK_PIPELINE_STAGE_HOST_BIT, which ALL_COMMANDS does not
  // expand to; add it whenever either side touches host memory.
  const VkAccessFlags hostBits = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT;
  VkPipelineStageFlags stages = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
  if ((srcAccess & hostBits) || (dstAccess & hostBits)) stages |= VK_PIPELINE_STAGE_HOST_BIT;
  api_.cmdPipelineBarrier(cmd, stages, stages, 0, 1, &b, 0, nullptr, 0, nullptr);
}

inline void NgxVkRunner::copyBufferToImage(VkCommandBuffer cmd, VkBuffer buffer, VkImage image,
                                           uint32_t w, uint32_t h) {
  VkBufferImageCopy region{};
  region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  region.imageSubresource.mipLevel = 0;
  region.imageSubresource.baseArrayLayer = 0;
  region.imageSubresource.layerCount = 1;
  region.imageExtent = {w, h, 1};
  api_.cmdCopyBufferToImage(cmd, buffer, image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
}

inline void NgxVkRunner::copyImageToBuffer(VkCommandBuffer cmd, VkImage image, VkBuffer buffer,
                                           uint32_t w, uint32_t h) {
  VkBufferImageCopy region{};
  region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  region.imageSubresource.mipLevel = 0;
  region.imageSubresource.baseArrayLayer = 0;
  region.imageSubresource.layerCount = 1;
  region.imageExtent = {w, h, 1};
  api_.cmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_GENERAL, buffer, 1, &region);
}

inline void NgxVkRunner::copyBuffer(VkCommandBuffer cmd, VkBuffer src, VkBuffer dst,
                                    VkDeviceSize size) {
  VkBufferCopy region{};
  region.size = size;
  api_.cmdCopyBuffer(cmd, src, dst, 1, &region);
}

// Shared upload sequence for a staged frame: order the previous pass's reads/writes of the
// textures before the transfer, make the host writes visible to the transfer, copy colour (and
// motion when present), then order the transfer before the next EvaluateFeature pass.
inline void NgxVkRunner::recordUploadStagedFrame(VkCommandBuffer cmd, int slot, bool hasMv) {
  memoryBarrier(cmd, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT);
  memoryBarrier(cmd, VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
  copyBufferToImage(cmd, colorUp_[slot].buf, color_.image, width_, height_);
  if (hasMv)
    copyBufferToImage(cmd, motionUp_[slot].buf, motion_.image, motionWidth_, motionHeight_);
  memoryBarrier(cmd, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
}
