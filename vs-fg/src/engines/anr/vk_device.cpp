// Vulkan resource helpers and the half <-> float conversion, split out of anr_vk_session.cpp.
//
// Moved verbatim from that file's anonymous namespace: allocations, image/buffer copies and the
// barriers the session records around them. The session keeps the NGX side.

#include "engines/anr/anr_vk_internal.h"

#include <vulkan/vulkan.h>

#include <cstring>

namespace anrvk {

// --- half <-> float ---------------------------------------------------------------------------

float halfToFloat(uint16_t h) {
  const uint32_t sign = (h >> 15) & 1u;
  const uint32_t exp = (h >> 10) & 0x1f;
  const uint32_t mant = h & 0x3ff;
  uint32_t bits;
  if (exp == 0) {
    bits = (mant == 0) ? (sign << 31) : ((sign << 31) | (((127 - 15 + 1) << 23) + (mant << 13)));
  } else if (exp == 0x1f) {
    bits = (sign << 31) | (0xffu << 23) | (mant << 13);
  } else {
    bits = (sign << 31) | ((exp + (127 - 15)) << 23) | (mant << 13);
  }
  float f;
  std::memcpy(&f, &bits, sizeof(f));
  return f;
}

uint16_t floatToHalf(float f) {
  uint32_t x;
  std::memcpy(&x, &f, sizeof(x));
  const uint32_t sign = (x >> 16) & 0x8000;
  int32_t exp = static_cast<int32_t>((x >> 23) & 0xff) - 127 + 15;
  uint32_t mant = x & 0x7fffff;
  if (exp <= 0) return static_cast<uint16_t>(sign);
  if (exp >= 0x1f) return static_cast<uint16_t>(sign | 0x7c00);
  return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

// --- Vulkan resource helpers ------------------------------------------------------------------

uint32_t findMemoryType(VkPhysicalDevice phys, uint32_t typeBits, VkMemoryPropertyFlags want,
                        VkMemoryPropertyFlags prefer) {
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(phys, &mp);
  uint32_t fallback = UINT32_MAX;
  for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
    const VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
    if ((typeBits & (1u << i)) && (f & want) == want) {
      if ((f & prefer) == prefer) return i;
      if (fallback == UINT32_MAX) fallback = i;
    }
  }
  return fallback == UINT32_MAX ? 0 : fallback;
}

bool createImage(VkDevice dev, VkPhysicalDevice phys, uint32_t w, uint32_t h, VkFormat fmt,
                 VkImageUsageFlags usage, VkImage& img, VkDeviceMemory& mem, std::string& error) {
  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = VK_IMAGE_TYPE_2D;
  ci.format = fmt;
  ci.extent = {w, h, 1};
  ci.mipLevels = 1;
  ci.arrayLayers = 1;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  ci.usage = usage;
  ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (vkCreateImage(dev, &ci, nullptr, &img) != VK_SUCCESS) {
    error = "vanrvk: vkCreateImage failed";
    return false;
  }
  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(dev, img, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = findMemoryType(phys, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (vkAllocateMemory(dev, &ai, nullptr, &mem) != VK_SUCCESS ||
      vkBindImageMemory(dev, img, mem, 0) != VK_SUCCESS) {
    error = "vanrvk: image memory allocation failed";
    return false;
  }
  return true;
}

VkImageView createView(VkDevice dev, VkImage img, VkFormat fmt) {
  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = img;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = fmt;
  vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkImageView view = VK_NULL_HANDLE;
  vkCreateImageView(dev, &vi, nullptr, &view);
  return view;
}

bool createBuffer(VkDevice dev, VkPhysicalDevice phys, VkDeviceSize size, VkBufferUsageFlags usage,
                  VkMemoryPropertyFlags props, VkBuffer& buf, VkDeviceMemory& mem, std::string& error,
                  VkMemoryPropertyFlags prefer) {
  VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bi.size = size;
  bi.usage = usage;
  bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (vkCreateBuffer(dev, &bi, nullptr, &buf) != VK_SUCCESS) {
    error = "vanrvk: vkCreateBuffer failed";
    return false;
  }
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(dev, buf, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = findMemoryType(phys, req.memoryTypeBits, props, prefer);
  if (vkAllocateMemory(dev, &ai, nullptr, &mem) != VK_SUCCESS ||
      vkBindBufferMemory(dev, buf, mem, 0) != VK_SUCCESS) {
    error = "vanrvk: buffer memory allocation failed";
    return false;
  }
  return true;
}

void transitionToGeneral(VkCommandBuffer c, VkImage img) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  b.srcAccessMask = 0;
  b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
  vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                       nullptr, 0, nullptr, 1, &b);
}

void memoryBarrier(VkCommandBuffer c, VkAccessFlags src, VkAccessFlags dst) {
  VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  b.srcAccessMask = src;
  b.dstAccessMask = dst;
  vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b,
                       0, nullptr, 0, nullptr);
}

void copyBufferToImage(VkCommandBuffer c, VkBuffer buf, VkImage img, uint32_t w, uint32_t h) {
  VkBufferImageCopy r{};
  r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  r.imageExtent = {w, h, 1};
  vkCmdCopyBufferToImage(c, buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
}

void copyImageToBuffer(VkCommandBuffer c, VkImage img, VkBuffer buf, VkDeviceSize offset, uint32_t w,
                       uint32_t h) {
  VkBufferImageCopy r{};
  r.bufferOffset = offset;
  r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  r.imageExtent = {w, h, 1};
  vkCmdCopyImageToBuffer(c, img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &r);
}

}  // namespace anrvk
