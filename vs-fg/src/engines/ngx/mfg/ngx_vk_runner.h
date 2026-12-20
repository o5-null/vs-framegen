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
  VkCommandBuffer commandBuffer() const { return cmd_; }
  bool initialized() const { return device_ != VK_NULL_HANDLE; }
  void setColorBuffersHDR(bool on) { rgb10_ = on; }

  // Records CreateFeature into cmd_, submits and waits.
  bool createFeature(NgxProvider& provider, uint32_t width, uint32_t height,
                     VkFormat backbufferFormat, NgxDlssgFeature& out, std::string& error);

  // One generated frame. The runner tracks which pair the colour/motion textures hold: a request
  // for that same pair only runs the pair pass, the adjacent pair reuses the textures as its
  // previous frame (reset pass without a prev upload), anything else uploads both frames.
  // `affinePrev`/`affineCur` are the camera affines for the prev/cur frames (only read when
  // camera >= 2).
  //
  // Pipelining: the request is submitted without waiting, and before its result is unpacked on the
  // host the *next* request is speculated and submitted on the other result buffer (the next
  // in-between of the same pair, or the first in-between of pair `pairIndex + 1` using the
  // look-ahead frame `hintCur`/`hintMv`). A later call matching that speculation only waits its
  // fence; any mismatch discards it and re-seeds synchronously.
  bool generate(NgxProvider& provider, NgxDlssgFeature& feature, const fg::PlaneView& prev,
                const fg::PlaneView& cur, const fg::PlaneView* prevMv, const fg::PlaneView* curMv,
                const fg::ColorFormat& format, uint32_t mvWidth, uint32_t mvHeight, int camera,
                const float* affinePrev, const float* affineCur, uint32_t mfCount, uint32_t mfIndex,
                uint64_t streamId, int64_t pairIndex, const fg::PlaneView* hintCur,
                const fg::PlaneView* hintMv, const float* hintAffineCur, const fg::PlaneSink& out,
                fg::GenerateResult& result, uint64_t& frameId, std::string& error);

  // Drops any speculative request still in flight (waits its fence) and forgets which pair the
  // textures hold, so the next generate() re-seeds from scratch. Called from resetHistory() and
  // shutdown().
  void invalidate();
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

  // Number of alternating result buffers (readback + disable flag + upload staging). Two let the
  // host unpack one result while the GPU still writes the next speculative one.
  static constexpr int kBufs = 2;

  // A request recorded ahead of time, waiting for the matching generate() call.
  struct Pending {
    bool valid = false;
    int buf = 0;
    uint64_t streamId = 0;
    int64_t pairIndex = -1;
    uint32_t mfCount = 0;
    uint32_t mfIndex = 0;
    fg::ColorFormat format{};
    std::chrono::steady_clock::time_point submitTime{};
  };

  bool beginCommand(std::string& error);
  bool submitAsync(std::string& error);
  bool waitFence(std::string& error);
  bool submitAndWait(std::string& error);
  bool discardPending(std::string& error);
  void endDiscard();

  void transitionToGeneral(VkImage image);
  void memoryBarrier(VkAccessFlags srcAccess, VkAccessFlags dstAccess);
  void copyBufferToImage(VkBuffer buffer, VkImage image, uint32_t w, uint32_t h);
  void copyImageToBuffer(VkImage image, VkBuffer buffer, uint32_t w, uint32_t h);
  void copyBuffer(VkBuffer src, VkBuffer dst, VkDeviceSize size);

  void packColor(const fg::PlaneView& frame, const fg::ColorFormat& format, uint16_t* dst);
  void packMotion(const fg::PlaneView& mv, uint16_t* dst, uint32_t fieldW, uint32_t fieldH);
  void unpackColor(const fg::PlaneSink& sink, const fg::ColorFormat& format, int b);
  bool recordResetPass(NgxProvider& provider, NgxDlssgFeature& feature, int camera,
                       const float* affine, uint64_t& frameId, std::string& error);
  bool recordPairPass(NgxProvider& provider, NgxDlssgFeature& feature, int b, int camera,
                      const float* affine, uint32_t mfCount, uint32_t mfIndex, uint64_t& frameId,
                      std::string& error);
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
  VkCommandBuffer cmd_ = VK_NULL_HANDLE;
  VkFence fence_ = VK_NULL_HANDLE;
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
  BufferRes disableRead_[kBufs];
  BufferRes colorUp_[kBufs];
  BufferRes motionUp_[kBufs];
  BufferRes readBuf_[kBufs];
  void* colorUpPtr_[kBufs] = {};
  void* motionUpPtr_[kBufs] = {};
  void* readPtr_[kBufs] = {};
  void* disableReadPtr_[kBufs] = {};
  // Buffer index the next submission uses (submissions alternate).
  int nextBuf_ = 0;
  // True between a successful submitAsync() and its waitFence().
  bool inFlight_ = false;
  Pending pending_;
  // The pair currently stored in the colour/motion textures (a discarded speculation may have
  // moved it past the last returned request).
  bool texValid_ = false;
  uint64_t texStreamId_ = 0;
  int64_t texPairIndex_ = -1;
};


#include "engines/ngx/mfg/ngx_vk_runner_device.h"

inline bool NgxVkRunner::beginCommand(std::string& error) {
  api_.resetCommandBuffer(cmd_, 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (api_.beginCommandBuffer(cmd_, &bi) != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkBeginCommandBuffer failed";
    return false;
  }
  return true;
}

inline void NgxVkRunner::endDiscard() { (void)api_.endCommandBuffer(cmd_); }

// Ends cmd_ and submits it on fence_ without waiting; waitFence() collects it. The caller only
// submits when nothing is in flight (the previous fence was waited), so cmd_ and fence_ are free.
inline bool NgxVkRunner::submitAsync(std::string& error) {
  VkResult vr = api_.endCommandBuffer(cmd_);
  if (vr != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkEndCommandBuffer failed";
    return false;
  }
  api_.resetFences(device_, 1, &fence_);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd_;
  vr = api_.queueSubmit(queue_, 1, &si, fence_);
  if (vr != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkQueueSubmit failed (" + std::to_string(int(vr)) + ")";
    return false;
  }
  inFlight_ = true;
  return true;
}

inline bool NgxVkRunner::waitFence(std::string& error) {
  const VkResult vr = api_.waitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
  if (vr != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkWaitForFences failed (" + std::to_string(int(vr)) + ")";
    return false;
  }
  inFlight_ = false;
  return true;
}

inline bool NgxVkRunner::submitAndWait(std::string& error) {
  return submitAsync(error) && waitFence(error);
}

inline bool NgxVkRunner::discardPending(std::string& error) {
  if (!pending_.valid) return true;
  pending_.valid = false;
  return waitFence(error);
}

inline void NgxVkRunner::transitionToGeneral(VkImage image) {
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
  api_.cmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                          nullptr, 0, nullptr, 1, &b);
}

inline void NgxVkRunner::memoryBarrier(VkAccessFlags srcAccess, VkAccessFlags dstAccess) {
  VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  b.srcAccessMask = srcAccess;
  b.dstAccessMask = dstAccess;
  // Host accesses are only supported by VK_PIPELINE_STAGE_HOST_BIT, which ALL_COMMANDS does not
  // expand to; add it whenever either side touches host memory.
  const VkAccessFlags hostBits = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT;
  VkPipelineStageFlags stages = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
  if ((srcAccess & hostBits) || (dstAccess & hostBits)) stages |= VK_PIPELINE_STAGE_HOST_BIT;
  api_.cmdPipelineBarrier(cmd_, stages, stages, 0, 1, &b, 0, nullptr, 0, nullptr);
}

inline void NgxVkRunner::copyBufferToImage(VkBuffer buffer, VkImage image, uint32_t w, uint32_t h) {
  VkBufferImageCopy region{};
  region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  region.imageSubresource.mipLevel = 0;
  region.imageSubresource.baseArrayLayer = 0;
  region.imageSubresource.layerCount = 1;
  region.imageExtent = {w, h, 1};
  api_.cmdCopyBufferToImage(cmd_, buffer, image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
}

inline void NgxVkRunner::copyImageToBuffer(VkImage image, VkBuffer buffer, uint32_t w, uint32_t h) {
  VkBufferImageCopy region{};
  region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  region.imageSubresource.mipLevel = 0;
  region.imageSubresource.baseArrayLayer = 0;
  region.imageSubresource.layerCount = 1;
  region.imageExtent = {w, h, 1};
  api_.cmdCopyImageToBuffer(cmd_, image, VK_IMAGE_LAYOUT_GENERAL, buffer, 1, &region);
}

inline void NgxVkRunner::copyBuffer(VkBuffer src, VkBuffer dst, VkDeviceSize size) {
  VkBufferCopy region{};
  region.size = size;
  api_.cmdCopyBuffer(cmd_, src, dst, 1, &region);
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
  if (!beginCommand(error)) return false;
  if (!provider.createFeatureVulkan(cmd_, width, height, backbufferFormat, out, error)) {
    endDiscard();
    return false;
  }
  return submitAndWait(error);
}

// The resource views EvaluateFeature reads stay on the stack for the synchronous recording call.
inline bool NgxVkRunner::recordResetPass(NgxProvider& provider, NgxDlssgFeature& feature, int camera,
                                         const float* affine, uint64_t& frameId,
                                         std::string& error) {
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
  api_.cmdFillBuffer(cmd_, disable_.buf, 0, 4, 0u);
  memoryBarrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
  NVSDK_NGX_DLSSG_Opt_Eval_Params opt{};
  buildOptions(opt, true, 1, 1, camera, affine);
  feature.params->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, frameId++);
  const NVSDK_NGX_Result r = provider.evaluateVulkan(cmd_, feature, eval, opt);
  if (NVSDK_NGX_FAILED(r)) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "0x%08x", unsigned(r));
    error = std::string("vdlssg: provider mfg: Vulkan EvaluateFeature (reset) failed (NGX ") + buf + ")";
    return false;
  }
  return true;
}

inline bool NgxVkRunner::recordPairPass(NgxProvider& provider, NgxDlssgFeature& feature, int b,
                                        int camera, const float* affine, uint32_t mfCount,
                                        uint32_t mfIndex, uint64_t& frameId, std::string& error) {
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
  api_.cmdFillBuffer(cmd_, disable_.buf, 0, 4, 0u);
  memoryBarrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
  NVSDK_NGX_DLSSG_Opt_Eval_Params opt{};
  buildOptions(opt, false, mfCount, mfIndex, camera, affine);
  feature.params->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, frameId++);
  const NVSDK_NGX_Result r = provider.evaluateVulkan(cmd_, feature, eval, opt);
  if (NVSDK_NGX_FAILED(r)) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "0x%08x", unsigned(r));
    error = std::string("vdlssg: provider mfg: Vulkan EvaluateFeature failed (NGX ") + buf + ")";
    return false;
  }
  memoryBarrier(VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
  copyImageToBuffer(out_.image, readBuf_[b].buf, width_, height_);
  copyBuffer(disable_.buf, disableRead_[b].buf, 4);
  memoryBarrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
  return true;
}

inline void NgxVkRunner::invalidate() {
  if (inFlight_ && device_ && fence_ != VK_NULL_HANDLE) {
    (void)api_.waitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
    inFlight_ = false;
  }
  pending_.valid = false;
  texValid_ = false;
  texStreamId_ = 0;
  texPairIndex_ = -1;
}

inline bool NgxVkRunner::generate(NgxProvider& provider, NgxDlssgFeature& feature,
                                  const fg::PlaneView& prev, const fg::PlaneView& cur,
                                  const fg::PlaneView* prevMv, const fg::PlaneView* curMv,
                                  const fg::ColorFormat& format, uint32_t mvWidth, uint32_t mvHeight,
                                  int camera, const float* affinePrev, const float* affineCur,
                                  uint32_t mfCount, uint32_t mfIndex, uint64_t streamId,
                                  int64_t pairIndex, const fg::PlaneView* hintCur,
                                  const fg::PlaneView* hintMv, const float* hintAffineCur,
                                  const fg::PlaneSink& out, fg::GenerateResult& result,
                                  uint64_t& frameId, std::string& error) {
  const auto wall0 = std::chrono::steady_clock::now();
  const auto msSince = [](std::chrono::steady_clock::time_point since) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - since).count();
  };
  result = fg::GenerateResult{};
  if (!device_) {
    error = "vdlssg: vulkan channel: the runner is not initialised";
    return false;
  }

  // A previous call may have recorded this request ahead of time. It only matches when stream,
  // pair, slot and colour format all agree; anything else (cut, hold, out-of-order slot) discards
  // it and falls back to the synchronous path.
  const bool matched = pending_.valid && pending_.streamId == streamId &&
                       pending_.pairIndex == pairIndex && pending_.mfCount == mfCount &&
                       pending_.mfIndex == mfIndex && pending_.format.matches(format);
  if (pending_.valid && !matched) {
    if (!discardPending(error)) {
      invalidate();
      return false;
    }
  }

  // Which pair the colour/motion textures hold is the runner's own record: a discarded
  // speculation may have re-seeded them for a pair that was never requested.
  const bool sameStream = texValid_ && texStreamId_ == streamId;
  const bool samePair = sameStream && pairIndex == texPairIndex_;
  const bool nextPair = sameStream && pairIndex == texPairIndex_ + 1;

  // The request that follows this one: the next in-between of the same pair (no look-ahead
  // needed), or the first in-between of pairIndex + 1 (needs the look-ahead frame, and for
  // camera >= 2 its fitted affine). VDLSSG_VK_NOSPEC=1 disables speculation (synchronous path
  // only), for A/B verification.
  const bool allowSpec = std::getenv("VDLSSG_VK_NOSPEC") == nullptr;
  const bool specSamePair = allowSpec && mfIndex < mfCount;
  const bool specNextPair = allowSpec && !specSamePair && hintCur != nullptr &&
                            (camera < 2 || (hintMv != nullptr && hintAffineCur != nullptr));

  double uploadMs = 0.0;
  double evaluateMs = 0.0;
  int b = nextBuf_;
  std::chrono::steady_clock::time_point submitTime;
  bool hintPacked = false;

  // Pack the look-ahead current frame into the staging buffer of the other result buffer.
  const auto packHint = [&]() {
    const auto up0 = std::chrono::steady_clock::now();
    const int sb = 1 - b;
    packColor(*hintCur, format, static_cast<uint16_t*>(colorUpPtr_[sb]));
    if (hintMv) packMotion(*hintMv, static_cast<uint16_t*>(motionUpPtr_[sb]), mvWidth, mvHeight);
    uploadMs += msSince(up0);
    hintPacked = true;
  };

  if (matched) {
    b = pending_.buf;
    submitTime = pending_.submitTime;
    // The in-flight submission used staging[b]; staging[1 - b] is free, so the look-ahead frame
    // can be packed while this request's GPU evaluation finishes.
    if (specNextPair) packHint();
    if (!waitFence(error)) {
      invalidate();
      return false;
    }
    pending_.valid = false;
    // Time since the speculative submit (the previous call's end): includes the previous
    // request's unpack, so it is an upper bound of this request's GPU evaluation, not pure
    // inference time. wall_ms in the frame log is the real per-frame cost.
    evaluateMs = msSince(submitTime);
  } else {
    // Synchronous path: pack, record and submit this request on buffer b.
    if (samePair) {
      if (!beginCommand(error)) {
        invalidate();
        return false;
      }
      if (!recordPairPass(provider, feature, b, camera, affineCur, mfCount, mfIndex, frameId, error)) {
        endDiscard();
        invalidate();
        return false;
      }
    } else {
      const auto up0 = std::chrono::steady_clock::now();
      if (nextPair) {
        // Adjacent pair: the textures still hold the previous pair's current frame (this pair's
        // prev); only the current frame is packed.
        packColor(cur, format, static_cast<uint16_t*>(colorUpPtr_[b]));
        if (curMv) packMotion(*curMv, static_cast<uint16_t*>(motionUpPtr_[b]), mvWidth, mvHeight);
      } else {
        // New pair: pack both frames, prev into staging[1 - b] and cur into staging[b].
        packColor(prev, format, static_cast<uint16_t*>(colorUpPtr_[1 - b]));
        if (prevMv) packMotion(*prevMv, static_cast<uint16_t*>(motionUpPtr_[1 - b]), mvWidth, mvHeight);
        packColor(cur, format, static_cast<uint16_t*>(colorUpPtr_[b]));
        if (curMv) packMotion(*curMv, static_cast<uint16_t*>(motionUpPtr_[b]), mvWidth, mvHeight);
      }
      uploadMs = msSince(up0);
      if (!beginCommand(error)) {
        invalidate();
        return false;
      }
      if (!nextPair) {
        memoryBarrier(VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        copyBufferToImage(colorUp_[1 - b].buf, color_.image, width_, height_);
        if (prevMv) copyBufferToImage(motionUp_[1 - b].buf, motion_.image, motionWidth_, motionHeight_);
        memoryBarrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
      } else {
        // Order the previous pair pass's writes before the reset pass reads the textures.
        memoryBarrier(VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
      }
      if (!recordResetPass(provider, feature, camera, affinePrev, frameId, error)) {
        endDiscard();
        invalidate();
        return false;
      }
      // The pair pass overwrites the colour/motion textures with the current frame: wait for the
      // reset pass's reads of them, then copy the staged current frame in.
      memoryBarrier(VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
      memoryBarrier(VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
      copyBufferToImage(colorUp_[b].buf, color_.image, width_, height_);
      if (curMv) copyBufferToImage(motionUp_[b].buf, motion_.image, motionWidth_, motionHeight_);
      memoryBarrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
      if (!recordPairPass(provider, feature, b, camera, affineCur, mfCount, mfIndex, frameId, error)) {
        endDiscard();
        invalidate();
        return false;
      }
    }
    if (!submitAsync(error)) {
      invalidate();
      return false;
    }
    submitTime = std::chrono::steady_clock::now();
    texValid_ = true;
    texStreamId_ = streamId;
    texPairIndex_ = pairIndex;
    nextBuf_ = 1 - b;
    // While this request's GPU evaluation runs, pack the look-ahead frame when staging[1 - b] is
    // not part of the submission just made (it is only used for the prev upload of a new pair).
    if (specNextPair && (samePair || nextPair)) packHint();
    if (!waitFence(error)) {
      invalidate();
      return false;
    }
    evaluateMs = msSince(submitTime);
  }

  // The GPU is idle and this request's result sits in readBuf_[b] / disableRead_[b]. Record and
  // submit the next request on the other buffer before unpacking, so the host-side unpack overlaps
  // its GPU evaluation.
  const int ob = 1 - b;
  if (specNextPair && !hintPacked) packHint();
  if (specSamePair) {
    // Same pair, next in-between: the textures already hold this pair.
    if (!beginCommand(error)) {
      invalidate();
      return false;
    }
    if (!recordPairPass(provider, feature, ob, camera, affineCur, mfCount, mfIndex + 1, frameId, error)) {
      endDiscard();
      invalidate();
      return false;
    }
    if (!submitAsync(error)) {
      invalidate();
      return false;
    }
    pending_ = Pending{};
    pending_.valid = true;
    pending_.buf = ob;
    pending_.streamId = streamId;
    pending_.pairIndex = pairIndex;
    pending_.mfCount = mfCount;
    pending_.mfIndex = mfIndex + 1;
    pending_.format = format;
    pending_.submitTime = std::chrono::steady_clock::now();
    nextBuf_ = b;
  } else if (specNextPair) {
    // Next pair's first in-between: reset pass on the textures (holding this pair's cur, which is
    // the next pair's prev), upload the look-ahead current frame, pair pass.
    if (!beginCommand(error)) {
      invalidate();
      return false;
    }
    memoryBarrier(VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    if (!recordResetPass(provider, feature, camera, affineCur, frameId, error)) {
      endDiscard();
      invalidate();
      return false;
    }
    memoryBarrier(VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    memoryBarrier(VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    copyBufferToImage(colorUp_[ob].buf, color_.image, width_, height_);
    if (hintMv) copyBufferToImage(motionUp_[ob].buf, motion_.image, motionWidth_, motionHeight_);
    memoryBarrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    const float* nextAffine = camera >= 2 ? hintAffineCur : affineCur;
    if (!recordPairPass(provider, feature, ob, camera, nextAffine, mfCount, 1, frameId, error)) {
      endDiscard();
      invalidate();
      return false;
    }
    if (!submitAsync(error)) {
      invalidate();
      return false;
    }
    pending_ = Pending{};
    pending_.valid = true;
    pending_.buf = ob;
    pending_.streamId = streamId;
    pending_.pairIndex = pairIndex + 1;
    pending_.mfCount = mfCount;
    pending_.mfIndex = 1;
    pending_.format = format;
    pending_.submitTime = std::chrono::steady_clock::now();
    texValid_ = true;
    texStreamId_ = streamId;
    texPairIndex_ = pairIndex + 1;
    nextBuf_ = b;
  }

  const uint32_t disable = disableReadPtr_[b]
                               ? *reinterpret_cast<const volatile uint32_t*>(disableReadPtr_[b])
                               : 0u;
  result.suppressed = (disable != 0) && mfCount <= 1;
  const auto rb0 = std::chrono::steady_clock::now();
  if (!result.suppressed) unpackColor(out, format, b);
  result.readbackMs = msSince(rb0);
  result.uploadMs = uploadMs;
  result.evaluateMs = evaluateMs;
  result.wallMs = msSince(wall0);
  result.valid = true;
  return true;
}

}  // namespace vdlssg
