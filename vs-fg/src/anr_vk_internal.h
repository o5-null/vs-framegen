// Internal declarations shared by anr_vk_session.cpp and vk_device.cpp.
//
// The session, the NGX parameter map and the provider loader stay private to anr_vk_session.cpp;
// this header carries the half <-> float conversion and the Vulkan resource helpers that moved to
// vk_device.cpp. Default arguments live here, not on the definitions.
#pragma once

#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace anrvk {

// --- half <-> float ---
float halfToFloat(uint16_t h);
uint16_t floatToHalf(float f);

// Split a row range across hardware threads. Packing/unpacking is pure CPU work and was the
// dominant per-pair cost for high multipliers (one slot at a time otherwise).
template <class Fn>
void parallelRows(uint32_t rows, Fn&& fn) {
  static const uint32_t hw = [] {
    const unsigned n = std::thread::hardware_concurrency();
    return std::max(1u, std::min(n == 0 ? 1u : n, 16u));
  }();
  const uint32_t threads = std::min(hw, std::max(1u, rows));
  if (threads <= 1) {
    fn(0u, rows);
    return;
  }
  const uint32_t chunk = (rows + threads - 1) / threads;
  std::vector<std::thread> pool;
  pool.reserve(threads - 1);
  for (uint32_t i = 1; i < threads; ++i) {
    const uint32_t b = i * chunk;
    const uint32_t e = std::min(rows, b + chunk);
    if (b < e) pool.emplace_back([&fn, b, e] { fn(b, e); });
  }
  fn(0u, std::min(rows, chunk));
  for (auto& t : pool) t.join();
}

// --- Vulkan resource helpers ---
uint32_t findMemoryType(VkPhysicalDevice phys, uint32_t typeBits, VkMemoryPropertyFlags want,
                        VkMemoryPropertyFlags prefer = 0);
bool createImage(VkDevice dev, VkPhysicalDevice phys, uint32_t w, uint32_t h, VkFormat fmt,
                 VkImageUsageFlags usage, VkImage& img, VkDeviceMemory& mem, std::string& error);
VkImageView createView(VkDevice dev, VkImage img, VkFormat fmt);
bool createBuffer(VkDevice dev, VkPhysicalDevice phys, VkDeviceSize size, VkBufferUsageFlags usage,
                  VkMemoryPropertyFlags props, VkBuffer& buf, VkDeviceMemory& mem, std::string& error,
                  VkMemoryPropertyFlags prefer = 0);
void transitionToGeneral(VkCommandBuffer c, VkImage img);
void memoryBarrier(VkCommandBuffer c, VkAccessFlags src, VkAccessFlags dst);
void copyBufferToImage(VkCommandBuffer c, VkBuffer buf, VkImage img, uint32_t w, uint32_t h);
void copyImageToBuffer(VkCommandBuffer c, VkImage img, VkBuffer buf, VkDeviceSize offset, uint32_t w,
                       uint32_t h);

}  // namespace anrvk
