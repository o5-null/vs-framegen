#pragma once
// Private Vulkan device and CPU <-> GPU bridge for the mfg provider's Vulkan NGX channel.
//
// vs-fg has no Vulkan frame bridge: VapourSynth frames reach the session as CPU planes (RGBS
// float planes or planar YUV, as every other engine's CPU path), and the Vulkan OpenCL/CUDA
// interop paths belong to other engines. This runner therefore owns a small
// private VkInstance/VkPhysicalDevice/VkDevice (picked by adapter LUID so it matches the D3D12
// adapter the Ampere gate verified), keeps the engine's inputs and output in device-local images
// (RGBA16F colour/output, R32F depth = 0.5, RG16F motion = 0 or the caller's clip, 4-byte disable
// buffer), and moves frames through host-visible staging buffers. Header-only and inline: it is
// included by the session translation unit so no build file changes.
//
// The runner is the Vulkan channel's fg::HostSession engine: scheduling (prepare / submit /
// wait / unpack, same-pair prefetch and look-ahead next-pair prefetch) belongs to the shared
// HostScheduler in common/cpu_schedule.h. The runner only owns a ring of kHostSlots command
// buffers, fences and result buffers and records one slot's worth of work per hook.

#include <Windows.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "common/cpu_schedule.h"
#include "common/fg_types.h"
#include "common/yuv.h"
#include "engines/ngx/mfg/vk_dyn.h"
#include "engines/ngx/ngx_internal.h"
#include "engines/ngx/ngx_provider.h"

namespace vdlssg {

class NgxVkRunner {
 public:
  ~NgxVkRunner() { destroy(); }

  // Creates the Vulkan instance/device on the physical device whose LUID matches adapterLuid.
  bool init(const LUID& adapterLuid, uint32_t width, uint32_t height, uint32_t motionWidth,
            uint32_t motionHeight, std::string& error);

  NgxVulkanDevice vkDevice() const {
    NgxVulkanDevice d{};
    d.instance = instance_;
    d.physicalDevice = physical_;
    d.device = device_;
    d.gipa = api_.gipa;
    d.gdpa = api_.gdpa;
    return d;
  }
  VkCommandBuffer commandBuffer() const { return cmd_[0]; }
  bool initialized() const { return device_ != VK_NULL_HANDLE; }
  void setColorBuffersHDR(bool on) { rgb10_ = on; }

  // Records CreateFeature into the slot 0 command buffer, submits and waits.
  bool createFeature(NgxProvider& provider, uint32_t width, uint32_t height,
                     VkFormat backbufferFormat, NgxDlssgFeature& out, std::string& error);

  // --- fg::HostSession hooks: one slot's worth of work each, driven by HostScheduler ---
  //
  // Prepare a pair. The runner tracks which pair the colour/motion textures hold: a request for
  // that same pair does nothing, the adjacent pair reuses the textures as its previous frame
  // (reset pass without a prev upload), anything else uploads both frames. The reset pass is
  // submitted without waiting on the slot after `firstSlot` (the scheduler's next submitPass
  // slot), and the current frame is staged for `firstSlot`. `affinePrev`/`affineCur` are the
  // camera affines for the prev/cur frames (only read when camera >= 2).
  bool preparePair(NgxProvider& provider, NgxDlssgFeature& feature, const fg::PlaneView& prev,
                   const fg::PlaneView& cur, const fg::PlaneView* prevMv,
                   const fg::PlaneView* curMv, const fg::ColorFormat& format, uint32_t mvWidth,
                   uint32_t mvHeight, int camera, const float* affinePrev, const float* affineCur,
                   int firstSlot, uint64_t streamId, int64_t pairIndex, std::string& error);
  // Records and submits pair pass mfIndex on slot without waiting. The first pass of a pair
  // (recorded on the slot preparePair staged the current frame for) copies that frame into the
  // colour/motion textures first.
  bool submitPass(NgxProvider& provider, NgxDlssgFeature& feature, uint32_t mfCount,
                  uint32_t mfIndex, int slot, int camera, const float* affineCur,
                  std::string& error);
  // Look-ahead: prepares pair `pairIndex` (the next pair; its previous frame is the current pair's
  // current frame still in the textures) and submits its first in-between on slot without
  // waiting, using the look-ahead frame `hintCur`/`hintMv`.
  bool prefetchNextPair(NgxProvider& provider, NgxDlssgFeature& feature,
                        const fg::PlaneView& hintCur, const fg::PlaneView* hintMv,
                        const fg::ColorFormat& format, uint32_t mvWidth, uint32_t mvHeight,
                        int camera, const float* affineCur, const float* hintAffineCur,
                        uint32_t mfCount, uint64_t streamId, int64_t pairIndex, int slot,
                        std::string& error);
  // Waits slot's submission and reads its disable-interpolation flag.
  bool waitSlot(int slot, bool& suppressed, std::string& error);
  // Unpacks slot's finished result buffer into the caller's sink.
  void unpackSlot(const fg::PlaneSink& sink, const fg::ColorFormat& format, int slot);
  // Waits and drops every in-flight submission and forgets which pair the textures hold, so the
  // next preparePair() re-seeds from scratch. Called through HostScheduler::reset (shutdown,
  // resetHistory) and on scheduler errors.
  void drain();
  void destroy();

 private:
  struct ImageRes {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
  };
  struct BufferRes {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
  };

  bool createDeviceResources(std::string& error);
  bool createImageResource(ImageRes& res, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage,
                           std::string& error);
  bool createBufferResource(BufferRes& res, VkDeviceSize size, VkBufferUsageFlags usage,
                            VkMemoryPropertyFlags props, std::string& error,
                            VkMemoryPropertyFlags preferred = 0);
  bool mapPersistent(BufferRes& res, VkDeviceSize size, void*& ptr, std::string& error);
  void destroyImageResource(ImageRes& res);
  void destroyBufferResource(BufferRes& res);

  // Ring of per-slot command buffers, fences, result buffers (readback + disable flag + upload
  // staging). kHostSlots lets the host unpack one result while the GPU still evaluates the next
  // submission on the other slot.
  static constexpr int kSlots = fg::kHostSlots;

  bool beginCommand(int slot, std::string& error);
  void endDiscard(int slot);
  bool submitSlot(int slot, std::string& error);
  // Waits slot's fence when a submission is in flight on it (beginSlot semantics: a slot may only
  // be recorded again once the GPU finished its previous submission).
  bool waitSlotFence(int slot, std::string& error);
  void failSlot(int slot, const char* stage, std::string& error);

  void transitionToGeneral(VkCommandBuffer cmd, VkImage image);
  void memoryBarrier(VkCommandBuffer cmd, VkAccessFlags srcAccess, VkAccessFlags dstAccess);
  void copyBufferToImage(VkCommandBuffer cmd, VkBuffer buffer, VkImage image, uint32_t w, uint32_t h);
  void copyImageToBuffer(VkCommandBuffer cmd, VkImage image, VkBuffer buffer, uint32_t w, uint32_t h);
  void copyBuffer(VkCommandBuffer cmd, VkBuffer src, VkBuffer dst, VkDeviceSize size);

  void packColor(const fg::PlaneView& frame, const fg::ColorFormat& format, uint16_t* dst);
  void packMotion(const fg::PlaneView& mv, uint16_t* dst, uint32_t fieldW, uint32_t fieldH);
  void unpackColor(const fg::PlaneSink& sink, const fg::ColorFormat& format, int b);
  bool recordResetPass(VkCommandBuffer cmd, NgxProvider& provider, NgxDlssgFeature& feature,
                       int camera, const float* affine, uint64_t& frameId, std::string& error);
  bool recordPairPass(VkCommandBuffer cmd, NgxProvider& provider, NgxDlssgFeature& feature, int b,
                      int camera, const float* affine, uint32_t mfCount, uint32_t mfIndex,
                      uint64_t& frameId, std::string& error);
  void buildOptions(NVSDK_NGX_DLSSG_Opt_Eval_Params& opt, bool reset, uint32_t mfCount,
                    uint32_t mfIndex, int camera, const float* affine);
  static NVSDK_NGX_Resource_VK imageViewResource(VkImageView view, VkImage image, VkFormat format,
                                                 uint32_t w, uint32_t h, bool readWrite);

  vkmfg::VkApi api_;
  VkInstance instance_ = VK_NULL_HANDLE;
  VkPhysicalDevice physical_ = VK_NULL_HANDLE;
  VkDevice device_ = VK_NULL_HANDLE;
  VkQueue queue_ = VK_NULL_HANDLE;
  VkCommandPool pool_ = VK_NULL_HANDLE;
  VkCommandBuffer cmd_[kSlots] = {};
  VkFence fence_[kSlots] = {};
  VkPhysicalDeviceMemoryProperties memProps_{};

  uint32_t width_ = 0;
  uint32_t height_ = 0;
  uint32_t motionWidth_ = 0;
  uint32_t motionHeight_ = 0;
  bool rgb10_ = false;

  ImageRes color_;
  ImageRes out_;
  ImageRes depth_;
  ImageRes motion_;
  BufferRes disable_;
  BufferRes disableRead_[kSlots];
  BufferRes colorUp_[kSlots];
  BufferRes motionUp_[kSlots];
  BufferRes readBuf_[kSlots];
  void* colorUpPtr_[kSlots] = {};
  void* motionUpPtr_[kSlots] = {};
  void* readPtr_[kSlots] = {};
  void* disableReadPtr_[kSlots] = {};
  // True between a successful submitSlot() and its waitSlotFence().
  bool inFlight_[kSlots] = {};
  // Slot whose first pair pass still has to copy the staged current frame into the textures
  // (set by preparePair, cleared when that pass is recorded; -1 when none). curHasMv_ says
  // whether the current frame's motion field was staged with it.
  int curSlot_ = -1;
  bool curHasMv_ = false;
  // The pair currently stored in the colour/motion textures (a prefetched or discarded pass may
  // have moved it past the last returned request).
  bool texValid_ = false;
  uint64_t texStreamId_ = 0;
  int64_t texPairIndex_ = -1;
  // Backbuffer frame id handed to every EvaluateFeature call (NGX correlation).
  uint64_t frameId = 0;
};


#include "engines/ngx/mfg/ngx_vk_runner_device.h"

inline bool NgxVkRunner::beginCommand(int slot, std::string& error) {
  if (slot < 0 || slot >= kSlots) {
    error = "vdlssg: vulkan channel: slot out of range";
    return false;
  }
  api_.resetCommandBuffer(cmd_[slot], 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (api_.beginCommandBuffer(cmd_[slot], &bi) != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkBeginCommandBuffer failed";
    return false;
  }
  return true;
}

inline void NgxVkRunner::endDiscard(int slot) { (void)api_.endCommandBuffer(cmd_[slot]); }

// Ends cmd_[slot] and submits it on fence_[slot] without waiting; waitSlotFence() collects it.
// The caller has waited the slot's previous submission (waitSlotFence) before recording.
inline bool NgxVkRunner::submitSlot(int slot, std::string& error) {
  VkResult vr = api_.endCommandBuffer(cmd_[slot]);
  if (vr != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkEndCommandBuffer failed";
    return false;
  }
  api_.resetFences(device_, 1, &fence_[slot]);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd_[slot];
  vr = api_.queueSubmit(queue_, 1, &si, fence_[slot]);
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
  if (!inFlight_[slot]) return true;
  const VkResult vr = api_.waitForFences(device_, 1, &fence_[slot], VK_TRUE, UINT64_MAX);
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
  endDiscard(slot);
  if (error.empty()) error = std::string("vdlssg: vulkan channel: ") + stage + " failed";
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

inline void NgxVkRunner::packColor(const fg::PlaneView& frame, const fg::ColorFormat& format,
                                   uint16_t* dst) {
  const __m128i alpha = _mm_set1_epi16(0x3C00);  // 1.0 in half
  const bool yuv = format.isYuv();
  const bool hdr = fg::transferIsHdr(format.transfer);
  const int transfer = format.transfer;
  // Colour-buffer convention, kept in step with the D3D12 path (ngx_color_io.cpp):
  //  - RGBA16F (default): linear light. yuv.h already decodes PQ/HLG; RGBS arrives still encoded and
  //    is decoded here with toLinear().
  //  - VDLSSG_HDR_RGB10 (rgb10_): DLSSG.ColorBuffersHDR is set and the buffer holds PQ/HLG code
  //    values (the HDR10 convention). RGBS is already code; yuv.h's linear output is re-encoded.
  const bool decodeRgb = hdr && !yuv && !rgb10_;
  const bool encodeYuv = hdr && yuv && rgb10_;
  const bool curve = decodeRgb || encodeYuv;
  const fg::YuvQuant quant = yuv ? fg::yuvQuant(format.bits, format.fullRange) : fg::YuvQuant{};
  const fg::YuvCoefficients co = yuv ? fg::yuvCoefficients(format.matrix) : fg::YuvCoefficients{};
  vkmfg::parallelRows(height_, [&](uint32_t y0, uint32_t y1) {
    // YUV rows are converted into float RGB first, so the packing loop below reads the same layout
    // for either input kind.
    std::vector<float> rgb(yuv ? size_t(width_) * 3 : 0);
    float* rowR = yuv ? rgb.data() : nullptr;
    float* rowG = yuv ? rgb.data() + width_ : nullptr;
    float* rowB = yuv ? rgb.data() + size_t(width_) * 2 : nullptr;
    for (uint32_t y = y0; y < y1; ++y) {
      const float* r;
      const float* g;
      const float* b;
      if (yuv) {
        yuvRowToRgb(frame, format, int(width_), int(height_), int(y), quant, co, rowR, rowG,
                          rowB);
        r = rowR;
        g = rowG;
        b = rowB;
      } else {
        r = reinterpret_cast<const float*>(frame.data[0] + ptrdiff_t(y) * frame.stride[0]);
        g = reinterpret_cast<const float*>(frame.data[1] + ptrdiff_t(y) * frame.stride[1]);
        b = reinterpret_cast<const float*>(frame.data[2] + ptrdiff_t(y) * frame.stride[2]);
      }
      uint16_t* d = dst + size_t(y) * width_ * 4;
      if (curve) {
        // HDR curve applied per channel; same scalar toLinear/fromLinear loop the D3D12 upload uses.
        const auto cv = [&](float v) {
          return decodeRgb ? fg::toLinear(transfer, v) : fg::fromLinear(transfer, v);
        };
        for (uint32_t x = 0; x < width_; ++x) {
          d[4 * x + 0] = vkmfg::floatToHalf(cv(r[x]));
          d[4 * x + 1] = vkmfg::floatToHalf(cv(g[x]));
          d[4 * x + 2] = vkmfg::floatToHalf(cv(b[x]));
          d[4 * x + 3] = 0x3C00u;  // alpha = 1.0
        }
        continue;
      }
      uint32_t x = 0;
      // 8 pixels at a time: F16C converts r/g/b to half, unpack/shuffle interleaves RGBA16F.
      for (; x + 8 <= width_; x += 8) {
        const __m128i hr = _mm256_cvtps_ph(_mm256_loadu_ps(r + x), 0);  // round to nearest even
        const __m128i hg = _mm256_cvtps_ph(_mm256_loadu_ps(g + x), 0);
        const __m128i hb = _mm256_cvtps_ph(_mm256_loadu_ps(b + x), 0);
        const __m128i rgLo = _mm_unpacklo_epi16(hr, hg);
        const __m128i rgHi = _mm_unpackhi_epi16(hr, hg);
        const __m128i baLo = _mm_unpacklo_epi16(hb, alpha);
        const __m128i baHi = _mm_unpackhi_epi16(hb, alpha);
        uint16_t* o = d + size_t(x) * 4;
        _mm_storeu_si128(reinterpret_cast<__m128i*>(o), _mm_unpacklo_epi32(rgLo, baLo));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(o + 8), _mm_unpackhi_epi32(rgLo, baLo));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(o + 16), _mm_unpacklo_epi32(rgHi, baHi));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(o + 24), _mm_unpackhi_epi32(rgHi, baHi));
      }
      for (; x < width_; ++x) {
        d[4 * x + 0] = vkmfg::floatToHalf(r[x]);
        d[4 * x + 1] = vkmfg::floatToHalf(g[x]);
        d[4 * x + 2] = vkmfg::floatToHalf(b[x]);
        d[4 * x + 3] = 0x3C00u;  // alpha = 1.0
      }
    }
  });
}

inline void NgxVkRunner::packMotion(const fg::PlaneView& mv, uint16_t* dst, uint32_t fieldW,
                                    uint32_t fieldH) {
  if (fieldW == 0) fieldW = motionWidth_;
  if (fieldH == 0) fieldH = motionHeight_;
  vkmfg::parallelRows(motionHeight_, [&](uint32_t y0, uint32_t y1) {
    for (uint32_t y = y0; y < y1; ++y) {
      const uint32_t sy = (std::min)(fieldH - 1, uint32_t(uint64_t(y) * fieldH / motionHeight_));
      const float* u = reinterpret_cast<const float*>(mv.data[0] + ptrdiff_t(sy) * mv.stride[0]);
      const float* v = reinterpret_cast<const float*>(mv.data[1] + ptrdiff_t(sy) * mv.stride[1]);
      uint16_t* d = dst + size_t(y) * motionWidth_ * 2;
      for (uint32_t x = 0; x < motionWidth_; ++x) {
        const uint32_t sx = (std::min)(fieldW - 1, uint32_t(uint64_t(x) * fieldW / motionWidth_));
        d[2 * x + 0] = vkmfg::floatToHalf(u[sx]);
        d[2 * x + 1] = vkmfg::floatToHalf(v[sx]);
      }
    }
  });
}

inline void NgxVkRunner::unpackColor(const fg::PlaneSink& sink, const fg::ColorFormat& format,
                                     int b) {
  const auto* src = static_cast<const uint16_t*>(readPtr_[b]);
  const size_t rowWords = size_t(width_) * 4;
  if (format.isYuv()) {
    // Fused RGBA16F -> planar YUV with the same arithmetic as the D3D12 readback
    // (ngx_color_io.cpp ReadbackColorImpl): luma per pixel, chroma as a box average of each
    // subW x subH block. Linear light only goes back through the transfer curve when the buffer
    // holds linear light (not the VDLSSG_HDR_RGB10 code-value convention).
    const fg::YuvQuant quant = fg::yuvQuant(format.bits, format.fullRange);
    const fg::YuvCoefficients co = fg::yuvCoefficients(format.matrix);
    const bool hdr = fg::transferIsHdr(format.transfer) && !rgb10_;
    const int transfer = format.transfer;
    const auto enc = [&](float v) { return hdr ? fg::fromLinear(transfer, v) : v; };
    const int subW = format.subW, subH = format.subH;
    const int chromaWidth = int((width_ + uint32_t(subW) - 1) / uint32_t(subW));
    const int chromaHeight = int((height_ + uint32_t(subH) - 1) / uint32_t(subH));
    const int bytes = format.bytesPerSample();
    vkmfg::parallelRows(uint32_t(chromaHeight), [&](uint32_t c0, uint32_t c1) {
      for (uint32_t cy = c0; cy < c1; ++cy) {
        const uint32_t y0 = cy * uint32_t(subH);
        const uint32_t rows = (y0 + uint32_t(subH) <= height_) ? uint32_t(subH) : height_ - y0;
        for (int cx = 0; cx < chromaWidth; ++cx) {
          const uint32_t x0 = uint32_t(cx) * uint32_t(subW);
          const uint32_t cols = (x0 + uint32_t(subW) <= width_) ? uint32_t(subW) : width_ - x0;
          float sr = 0.0f, sg = 0.0f, sb = 0.0f;
          for (uint32_t dy = 0; dy < rows; ++dy) {
            const uint32_t y = y0 + dy;
            const uint16_t* s = src + size_t(y) * rowWords + size_t(x0) * 4;
            for (uint32_t dx = 0; dx < cols; ++dx) {
              // One 64-bit load = one pixel's RGBA halves; F16C converts all four in one step.
              const __m128 f =
                  _mm_cvtph_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(s + dx * 4)));
              alignas(16) float p[4];
              _mm_store_ps(p, f);
              const float r = enc(p[0]), g = enc(p[1]), b = enc(p[2]);
              const float Y = co.kr * r + co.kg * g + co.kb * b;
              fg::yuvStoreSample(sink.data[0], sink.stride[0], int(x0 + dx), int(y), bytes,
                                 fg::yuvWriteClamp(quant.lumaOutOffset + Y * quant.lumaOutScale,
                                                   quant.maxValue));
              sr += r;
              sg += g;
              sb += b;
            }
          }
          const float inv = 1.0f / float(rows * cols);
          const float R = sr * inv, G = sg * inv, B = sb * inv;
          const float Y = co.kr * R + co.kg * G + co.kb * B;
          const float cb = (B - Y) / (2.0f * (1.0f - co.kb));
          const float cr = (R - Y) / (2.0f * (1.0f - co.kr));
          fg::yuvStoreSample(sink.data[1], sink.stride[1], cx, int(cy), bytes,
                             fg::yuvWriteClamp(quant.chromaOutOffset + cb * quant.chromaOutScale,
                                               quant.maxValue));
          fg::yuvStoreSample(sink.data[2], sink.stride[2], cx, int(cy), bytes,
                             fg::yuvWriteClamp(quant.chromaOutOffset + cr * quant.chromaOutScale,
                                               quant.maxValue));
        }
      }
    });
    return;
  }
  // RGBS float planes; the transfer curve is put back when the buffer holds linear light.
  const bool hdr = fg::transferIsHdr(format.transfer) && !rgb10_;
  const int transfer = format.transfer;
  // Byte masks that pick the R/G/B halves of the two pixels packed in one 16-byte load.
  const __m128i maskR = _mm_setr_epi8(0, 1, 8, 9, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
  const __m128i maskG = _mm_setr_epi8(2, 3, 10, 11, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
  const __m128i maskB = _mm_setr_epi8(4, 5, 12, 13, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
  vkmfg::parallelRows(height_, [&](uint32_t y0, uint32_t y1) {
    for (uint32_t y = y0; y < y1; ++y) {
      const uint16_t* s = src + size_t(y) * rowWords;
      float* r = reinterpret_cast<float*>(sink.data[0] + ptrdiff_t(y) * sink.stride[0]);
      float* g = reinterpret_cast<float*>(sink.data[1] + ptrdiff_t(y) * sink.stride[1]);
      float* b = reinterpret_cast<float*>(sink.data[2] + ptrdiff_t(y) * sink.stride[2]);
      uint32_t x = 0;
      // 8 pixels at a time: deinterleave the RGBA16F halves and convert with F16C.
      for (; x + 8 <= width_; x += 8) {
        const uint16_t* q = s + size_t(x) * 4;
        const __m128i p0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q));
        const __m128i p1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 8));
        const __m128i p2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 16));
        const __m128i p3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 24));
        const auto gather = [&](const __m128i mask) {
          const __m128i lo =
              _mm_unpacklo_epi32(_mm_shuffle_epi8(p0, mask), _mm_shuffle_epi8(p1, mask));
          const __m128i hi =
              _mm_unpacklo_epi32(_mm_shuffle_epi8(p2, mask), _mm_shuffle_epi8(p3, mask));
          return _mm_unpacklo_epi64(lo, hi);
        };
        _mm256_storeu_ps(r + x, _mm256_cvtph_ps(gather(maskR)));
        _mm256_storeu_ps(g + x, _mm256_cvtph_ps(gather(maskG)));
        _mm256_storeu_ps(b + x, _mm256_cvtph_ps(gather(maskB)));
      }
      for (; x < width_; ++x) {
        r[x] = vkmfg::halfToFloat(s[4 * x + 0]);
        g[x] = vkmfg::halfToFloat(s[4 * x + 1]);
        b[x] = vkmfg::halfToFloat(s[4 * x + 2]);
      }
      if (hdr) {
        for (uint32_t x2 = 0; x2 < width_; ++x2) {
          r[x2] = fg::fromLinear(transfer, r[x2]);
          g[x2] = fg::fromLinear(transfer, g[x2]);
          b[x2] = fg::fromLinear(transfer, b[x2]);
        }
      }
    }
  });
}

inline NVSDK_NGX_Resource_VK NgxVkRunner::imageViewResource(VkImageView view, VkImage image,
                                                            VkFormat format, uint32_t w, uint32_t h,
                                                            bool readWrite) {
  NVSDK_NGX_Resource_VK res{};
  res.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
  res.ReadWrite = readWrite;
  res.Resource.ImageViewInfo.ImageView = view;
  res.Resource.ImageViewInfo.Image = image;
  res.Resource.ImageViewInfo.SubresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  res.Resource.ImageViewInfo.SubresourceRange.baseMipLevel = 0;
  res.Resource.ImageViewInfo.SubresourceRange.levelCount = 1;
  res.Resource.ImageViewInfo.SubresourceRange.baseArrayLayer = 0;
  res.Resource.ImageViewInfo.SubresourceRange.layerCount = 1;
  res.Resource.ImageViewInfo.Format = format;
  res.Resource.ImageViewInfo.Width = w;
  res.Resource.ImageViewInfo.Height = h;
  return res;
}

inline void NgxVkRunner::buildOptions(NVSDK_NGX_DLSSG_Opt_Eval_Params& opt, bool reset,
                                      uint32_t mfCount, uint32_t mfIndex, int camera,
                                      const float* affine) {
  static const float kIdentity[6] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
  buildEvalOptions(opt, width_, height_, reset, camera, affine ? affine : kIdentity);
  opt.mvecsSubrectSize = {motionWidth_, motionHeight_};
  opt.backbufferSubrectSize = {width_, height_};
  opt.multiFrameCount = mfCount;
  opt.multiFrameIndex = mfIndex;
  if (rgb10_ || std::getenv("VDLSSG_HDR_RGB10") != nullptr) opt.colorBuffersHDR = true;
}

inline bool NgxVkRunner::createFeature(NgxProvider& provider, uint32_t width, uint32_t height,
                                       VkFormat backbufferFormat, NgxDlssgFeature& out,
                                       std::string& error) {
  out = NgxDlssgFeature{};
  if (!device_) {
    error = "vdlssg: vulkan channel: the runner is not initialised";
    return false;
  }
  if (width != width_ || height != height_) {
    error = "vdlssg: vulkan channel: feature size does not match the runner's resources";
    return false;
  }
  if (!waitSlotFence(0, error)) return false;
  if (!beginCommand(0, error)) return false;
  if (!provider.createFeatureVulkan(cmd_[0], width, height, backbufferFormat, out, error)) {
    endDiscard(0);
    return false;
  }
  return submitSlot(0, error) && waitSlotFence(0, error);
}

// The resource views EvaluateFeature reads stay on the stack for the recording call.
inline bool NgxVkRunner::recordResetPass(VkCommandBuffer cmd, NgxProvider& provider,
                                         NgxDlssgFeature& feature, int camera, const float* affine,
                                         uint64_t& frameId, std::string& error) {
  NVSDK_NGX_Resource_VK resColor =
      imageViewResource(color_.view, color_.image, VK_FORMAT_R16G16B16A16_SFLOAT, width_, height_, false);
  NVSDK_NGX_Resource_VK resDepth =
      imageViewResource(depth_.view, depth_.image, VK_FORMAT_R32_SFLOAT, width_, height_, false);
  NVSDK_NGX_Resource_VK resMv = imageViewResource(motion_.view, motion_.image, VK_FORMAT_R16G16_SFLOAT,
                                                  motionWidth_, motionHeight_, false);
  NVSDK_NGX_Resource_VK resOut =
      imageViewResource(out_.view, out_.image, VK_FORMAT_R16G16B16A16_SFLOAT, width_, height_, true);
  NVSDK_NGX_Resource_VK resDis{};
  resDis.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_BUFFER;
  resDis.ReadWrite = true;
  resDis.Resource.BufferInfo.Buffer = disable_.buf;
  resDis.Resource.BufferInfo.SizeInBytes = 4;
  NVSDK_NGX_VK_DLSSG_Eval_Params eval{};
  eval.pBackbuffer = &resColor;
  eval.pHudless = &resColor;
  eval.pDepth = &resDepth;
  eval.pMVecs = &resMv;
  eval.pOutputInterpFrame = &resOut;
  eval.pOutputDisableInterpolation = &resDis;
  api_.cmdFillBuffer(cmd, disable_.buf, 0, 4, 0u);
  memoryBarrier(cmd, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
  NVSDK_NGX_DLSSG_Opt_Eval_Params opt{};
  buildOptions(opt, true, 1, 1, camera, affine);
  feature.params->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, frameId++);
  const NVSDK_NGX_Result r = provider.evaluateVulkan(cmd, feature, eval, opt);
  if (NVSDK_NGX_FAILED(r)) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "0x%08x", unsigned(r));
    error = std::string("vdlssg: provider mfg: Vulkan EvaluateFeature (reset) failed (NGX ") + buf + ")";
    return false;
  }
  return true;
}

inline bool NgxVkRunner::recordPairPass(VkCommandBuffer cmd, NgxProvider& provider,
                                        NgxDlssgFeature& feature, int b, int camera,
                                        const float* affine, uint32_t mfCount, uint32_t mfIndex,
                                        uint64_t& frameId, std::string& error) {
  NVSDK_NGX_Resource_VK resColor =
      imageViewResource(color_.view, color_.image, VK_FORMAT_R16G16B16A16_SFLOAT, width_, height_, false);
  NVSDK_NGX_Resource_VK resDepth =
      imageViewResource(depth_.view, depth_.image, VK_FORMAT_R32_SFLOAT, width_, height_, false);
  NVSDK_NGX_Resource_VK resMv = imageViewResource(motion_.view, motion_.image, VK_FORMAT_R16G16_SFLOAT,
                                                  motionWidth_, motionHeight_, false);
  NVSDK_NGX_Resource_VK resOut =
      imageViewResource(out_.view, out_.image, VK_FORMAT_R16G16B16A16_SFLOAT, width_, height_, true);
  NVSDK_NGX_Resource_VK resDis{};
  resDis.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_BUFFER;
  resDis.ReadWrite = true;
  resDis.Resource.BufferInfo.Buffer = disable_.buf;
  resDis.Resource.BufferInfo.SizeInBytes = 4;
  NVSDK_NGX_VK_DLSSG_Eval_Params eval{};
  eval.pBackbuffer = &resColor;
  eval.pHudless = &resColor;
  eval.pDepth = &resDepth;
  eval.pMVecs = &resMv;
  eval.pOutputInterpFrame = &resOut;
  eval.pOutputDisableInterpolation = &resDis;
  api_.cmdFillBuffer(cmd, disable_.buf, 0, 4, 0u);
  memoryBarrier(cmd, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
  NVSDK_NGX_DLSSG_Opt_Eval_Params opt{};
  buildOptions(opt, false, mfCount, mfIndex, camera, affine);
  feature.params->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, frameId++);
  const NVSDK_NGX_Result r = provider.evaluateVulkan(cmd, feature, eval, opt);
  if (NVSDK_NGX_FAILED(r)) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "0x%08x", unsigned(r));
    error = std::string("vdlssg: provider mfg: Vulkan EvaluateFeature failed (NGX ") + buf + ")";
    return false;
  }
  memoryBarrier(cmd, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
  copyImageToBuffer(cmd, out_.image, readBuf_[b].buf, width_, height_);
  copyBuffer(cmd, disable_.buf, disableRead_[b].buf, 4);
  memoryBarrier(cmd, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
  return true;
}


inline void NgxVkRunner::drain() {
  if (!device_) {
    curSlot_ = -1;
    curHasMv_ = false;
    texValid_ = false;
    texStreamId_ = 0;
    texPairIndex_ = -1;
    return;
  }
  std::string ignored;
  for (int i = 0; i < kSlots; ++i) (void)waitSlotFence(i, ignored);
  for (int i = 0; i < kSlots; ++i) inFlight_[i] = false;
  curSlot_ = -1;
  curHasMv_ = false;
  texValid_ = false;
  texStreamId_ = 0;
  texPairIndex_ = -1;
}

// First hook of a pair, called by the shared HostScheduler before its first pass (or while it
// prefetches). firstSlot is the slot the scheduler's next submitPass will record on: the reset pass
// goes on the other slot, and the current frame is staged for firstSlot.
inline bool NgxVkRunner::preparePair(NgxProvider& provider, NgxDlssgFeature& feature,
                                     const fg::PlaneView& prev, const fg::PlaneView& cur,
                                     const fg::PlaneView* prevMv, const fg::PlaneView* curMv,
                                     const fg::ColorFormat& format, uint32_t mvWidth,
                                     uint32_t mvHeight, int camera, const float* affinePrev,
                                     const float* affineCur, int firstSlot, uint64_t streamId,
                                     int64_t pairIndex, std::string& error) {
  curSlot_ = -1;
  if (!device_) {
    error = "vdlssg: vulkan channel: the runner is not initialised";
    return false;
  }
  if (firstSlot < 0 || firstSlot >= kSlots) {
    error = "vdlssg: vulkan channel: slot out of range";
    return false;
  }
  // Which pair the colour/motion textures hold is the runner's own record: a prefetched or
  // discarded pass may have moved them past the last returned request.
  const bool sameStream = texValid_ && texStreamId_ == streamId;
  const bool samePair = sameStream && pairIndex == texPairIndex_;
  const bool nextPair = sameStream && pairIndex == texPairIndex_ + 1;
  if (samePair) return true;

  // The reset pass goes on the slot after firstSlot: with the two-slot ring that slot holds the
  // previous pair's last pass (or its reset pass), which must finish before the textures are read
  // and the staging buffer is overwritten.
  const int resetSlot = (firstSlot + 1) % kSlots;
  if (!waitSlotFence(resetSlot, error)) return false;
  if (!nextPair) {
    packColor(prev, format, static_cast<uint16_t*>(colorUpPtr_[resetSlot]));
    if (prevMv) packMotion(*prevMv, static_cast<uint16_t*>(motionUpPtr_[resetSlot]), mvWidth, mvHeight);
  }
  if (!beginCommand(resetSlot, error)) return false;
  if (!nextPair) {
    memoryBarrier(cmd_[resetSlot], VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    copyBufferToImage(cmd_[resetSlot], colorUp_[resetSlot].buf, color_.image, width_, height_);
    if (prevMv)
      copyBufferToImage(cmd_[resetSlot], motionUp_[resetSlot].buf, motion_.image, motionWidth_,
                        motionHeight_);
    memoryBarrier(cmd_[resetSlot], VK_ACCESS_TRANSFER_WRITE_BIT,
                  VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
  } else {
    // Order the previous pair pass's writes before the reset pass reads the textures.
    memoryBarrier(cmd_[resetSlot], VK_ACCESS_MEMORY_WRITE_BIT,
                  VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
  }
  if (!recordResetPass(cmd_[resetSlot], provider, feature, camera, affinePrev, frameId, error)) {
    failSlot(resetSlot, "EvaluateFeature (reset)", error);
    return false;
  }
  if (!submitSlot(resetSlot, error)) return false;

  // The current frame is staged for firstSlot: submitPass copies it into the textures after the
  // reset pass's reads of them.
  packColor(cur, format, static_cast<uint16_t*>(colorUpPtr_[firstSlot]));
  if (curMv) packMotion(*curMv, static_cast<uint16_t*>(motionUpPtr_[firstSlot]), mvWidth, mvHeight);
  curSlot_ = firstSlot;
  curHasMv_ = curMv != nullptr;
  texValid_ = true;
  texStreamId_ = streamId;
  texPairIndex_ = pairIndex;
  return true;
}

// One in-between pass of a pair, called by the scheduler's submit step. The slot is the one the
// scheduler picked for this pass; its previous submission must have finished.
inline bool NgxVkRunner::submitPass(NgxProvider& provider, NgxDlssgFeature& feature,
                                    uint32_t mfCount, uint32_t mfIndex, int slot, int camera,
                                    const float* affineCur, std::string& error) {
  if (!device_) {
    error = "vdlssg: vulkan channel: the runner is not initialised";
    return false;
  }
  if (slot < 0 || slot >= kSlots) {
    error = "vdlssg: vulkan channel: slot out of range";
    return false;
  }
  if (!waitSlotFence(slot, error)) return false;
  if (!beginCommand(slot, error)) return false;
  if (curSlot_ == slot) {
    // First pass of the pair whose current frame was staged for this slot: order the reset pass's
    // reads of the textures before the copy, then copy the staged frame in.
    memoryBarrier(cmd_[slot], VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                  VK_ACCESS_TRANSFER_WRITE_BIT);
    memoryBarrier(cmd_[slot], VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    copyBufferToImage(cmd_[slot], colorUp_[slot].buf, color_.image, width_, height_);
    if (curHasMv_)
      copyBufferToImage(cmd_[slot], motionUp_[slot].buf, motion_.image, motionWidth_, motionHeight_);
    memoryBarrier(cmd_[slot], VK_ACCESS_TRANSFER_WRITE_BIT,
                  VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    curSlot_ = -1;
  }
  if (!recordPairPass(cmd_[slot], provider, feature, slot, camera, affineCur, mfCount, mfIndex,
                      frameId, error)) {
    failSlot(slot, "EvaluateFeature", error);
    return false;
  }
  return submitSlot(slot, error);
}

// Look-ahead pass of the pair after the request being completed: the scheduler calls it with the
// next pair's first in-between and slot = the slot after the request's own slot. The slot may
// still hold this pair's reset pass; waiting it frees the staging buffer and leaves the textures
// holding this pair's cur, which is the next pair's prev.
inline bool NgxVkRunner::prefetchNextPair(NgxProvider& provider, NgxDlssgFeature& feature,
                                          const fg::PlaneView& hintCur, const fg::PlaneView* hintMv,
                                          const fg::ColorFormat& format, uint32_t mvWidth,
                                          uint32_t mvHeight, int camera, const float* affineCur,
                                          const float* hintAffineCur, uint32_t mfCount,
                                          uint64_t streamId, int64_t pairIndex, int slot,
                                          std::string& error) {
  if (!device_) {
    error = "vdlssg: vulkan channel: the runner is not initialised";
    return false;
  }
  if (slot < 0 || slot >= kSlots) {
    error = "vdlssg: vulkan channel: slot out of range";
    return false;
  }
  if (!waitSlotFence(slot, error)) return false;
  packColor(hintCur, format, static_cast<uint16_t*>(colorUpPtr_[slot]));
  if (hintMv) packMotion(*hintMv, static_cast<uint16_t*>(motionUpPtr_[slot]), mvWidth, mvHeight);
  if (!beginCommand(slot, error)) return false;
  // Order the current pair pass's writes to the textures before the reset pass reads them.
  memoryBarrier(cmd_[slot], VK_ACCESS_MEMORY_WRITE_BIT,
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
  if (!recordResetPass(cmd_[slot], provider, feature, camera, affineCur, frameId, error)) {
    failSlot(slot, "EvaluateFeature (reset)", error);
    return false;
  }
  memoryBarrier(cmd_[slot], VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT);
  memoryBarrier(cmd_[slot], VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
  copyBufferToImage(cmd_[slot], colorUp_[slot].buf, color_.image, width_, height_);
  if (hintMv)
    copyBufferToImage(cmd_[slot], motionUp_[slot].buf, motion_.image, motionWidth_, motionHeight_);
  memoryBarrier(cmd_[slot], VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
  const float* nextAffine = camera >= 2 ? hintAffineCur : affineCur;
  if (!recordPairPass(cmd_[slot], provider, feature, slot, camera, nextAffine, mfCount, 1, frameId,
                      error)) {
    failSlot(slot, "EvaluateFeature", error);
    return false;
  }
  if (!submitSlot(slot, error)) return false;
  texValid_ = true;
  texStreamId_ = streamId;
  texPairIndex_ = pairIndex;
  curSlot_ = -1;
  return true;
}

inline bool NgxVkRunner::waitSlot(int slot, bool& suppressed, std::string& error) {
  suppressed = false;
  if (!waitSlotFence(slot, error)) return false;
  const uint32_t disable = disableReadPtr_[slot]
                               ? *reinterpret_cast<const volatile uint32_t*>(disableReadPtr_[slot])
                               : 0u;
  suppressed = disable != 0;
  return true;
}

inline void NgxVkRunner::unpackSlot(const fg::PlaneSink& sink, const fg::ColorFormat& format,
                                    int slot) {
  unpackColor(sink, format, slot);
}

}  // namespace vdlssg
