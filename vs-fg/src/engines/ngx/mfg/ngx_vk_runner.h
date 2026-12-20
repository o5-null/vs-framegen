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

  // One generated frame. `samePair` reuses the current pair's colour/motion textures; otherwise
  // the previous frame (when not `nextPair`) is uploaded and a reset pass runs, then the current
  // frame is uploaded and the pair pass runs. `affinePrev`/`affineCur` are the camera affines for
  // the prev/cur frames (only read when camera >= 2).
  bool generate(NgxProvider& provider, NgxDlssgFeature& feature, const fg::PlaneView& prev,
                const fg::PlaneView& cur, const fg::PlaneView* prevMv, const fg::PlaneView* curMv,
                const fg::ColorFormat& format, uint32_t mvWidth, uint32_t mvHeight, int camera,
                const float* affinePrev, const float* affineCur, uint32_t mfCount, uint32_t mfIndex,
                bool samePair, bool nextPair, const fg::PlaneSink& out, fg::GenerateResult& result,
                uint64_t& frameId, std::string& error);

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

  bool beginCommand(std::string& error);
  bool submitAndWait(std::string& error);
  void endDiscard();

  void transitionToGeneral(VkImage image);
  void memoryBarrier(VkAccessFlags srcAccess, VkAccessFlags dstAccess);
  void copyBufferToImage(VkBuffer buffer, VkImage image, uint32_t w, uint32_t h);
  void copyImageToBuffer(VkImage image, VkBuffer buffer, uint32_t w, uint32_t h);
  void copyBuffer(VkBuffer src, VkBuffer dst, VkDeviceSize size);

  void packColor(const fg::PlaneView& frame, const fg::ColorFormat& format, uint16_t* dst);
  void packMotion(const fg::PlaneView& mv, uint16_t* dst, uint32_t fieldW, uint32_t fieldH);
  void unpackColor(const fg::PlaneSink& sink, const fg::ColorFormat& format);
  bool recordResetPass(NgxProvider& provider, NgxDlssgFeature& feature,
                       NVSDK_NGX_VK_DLSSG_Eval_Params& eval, int camera, const float* affine,
                       uint64_t& frameId, std::string& error);
  bool recordPairPass(NgxProvider& provider, NgxDlssgFeature& feature,
                      NVSDK_NGX_VK_DLSSG_Eval_Params& eval, int camera, const float* affine,
                      uint32_t mfCount, uint32_t mfIndex, uint64_t& frameId, std::string& error);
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
  BufferRes disableRead_;
  BufferRes colorUp_;
  BufferRes motionUp_;
  BufferRes readBuf_;
  void* colorUpPtr_ = nullptr;
  void* motionUpPtr_ = nullptr;
  void* readPtr_ = nullptr;
  void* disableReadPtr_ = nullptr;
};


#include "engines/ngx/mfg/ngx_vk_runner_device.h"

inline bool NgxVkRunner::beginCommand(std::string& error) {
  api_.resetFences(device_, 1, &fence_);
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

inline bool NgxVkRunner::submitAndWait(std::string& error) {
  VkResult vr = api_.endCommandBuffer(cmd_);
  if (vr != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkEndCommandBuffer failed";
    return false;
  }
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd_;
  vr = api_.queueSubmit(queue_, 1, &si, fence_);
  if (vr != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkQueueSubmit failed (" + std::to_string(int(vr)) + ")";
    return false;
  }
  vr = api_.waitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
  if (vr != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkWaitForFences failed (" + std::to_string(int(vr)) + ")";
    return false;
  }
  return true;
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

inline void NgxVkRunner::unpackColor(const fg::PlaneSink& sink, const fg::ColorFormat& format) {
  const auto* src = static_cast<const uint16_t*>(readPtr_);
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

inline bool NgxVkRunner::recordResetPass(NgxProvider& provider, NgxDlssgFeature& feature,
                                         NVSDK_NGX_VK_DLSSG_Eval_Params& eval, int camera,
                                         const float* affine, uint64_t& frameId, std::string& error) {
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

inline bool NgxVkRunner::recordPairPass(NgxProvider& provider, NgxDlssgFeature& feature,
                                        NVSDK_NGX_VK_DLSSG_Eval_Params& eval, int camera,
                                        const float* affine, uint32_t mfCount, uint32_t mfIndex,
                                        uint64_t& frameId, std::string& error) {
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
  copyImageToBuffer(out_.image, readBuf_.buf, width_, height_);
  copyBuffer(disable_.buf, disableRead_.buf, 4);
  memoryBarrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
  return true;
}

inline bool NgxVkRunner::generate(NgxProvider& provider, NgxDlssgFeature& feature,
                                  const fg::PlaneView& prev, const fg::PlaneView& cur,
                                  const fg::PlaneView* prevMv, const fg::PlaneView* curMv,
                                  const fg::ColorFormat& format, uint32_t mvWidth, uint32_t mvHeight,
                                  int camera, const float* affinePrev, const float* affineCur,
                                  uint32_t mfCount, uint32_t mfIndex, bool samePair, bool nextPair,
                                  const fg::PlaneSink& out, fg::GenerateResult& result,
                                  uint64_t& frameId, std::string& error) {
  const auto wall0 = std::chrono::steady_clock::now();
  result = fg::GenerateResult{};
  if (!device_) {
    error = "vdlssg: vulkan channel: the runner is not initialised";
    return false;
  }
  // Stack descriptors stay valid for the synchronous EvaluateFeature calls inside this function.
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

  double uploadMs = 0.0;
  double evaluateMs = 0.0;
  if (!samePair) {
    const auto up0 = std::chrono::steady_clock::now();
    if (!nextPair) {
      // New pair, not adjacent to the cached one: upload prev and run a reset pass on it.
      packColor(prev, format, static_cast<uint16_t*>(colorUpPtr_));
      if (prevMv) packMotion(*prevMv, static_cast<uint16_t*>(motionUpPtr_), mvWidth, mvHeight);
      if (!beginCommand(error)) return false;
      memoryBarrier(VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
      copyBufferToImage(colorUp_.buf, color_.image, width_, height_);
      if (prevMv) copyBufferToImage(motionUp_.buf, motion_.image, motionWidth_, motionHeight_);
      memoryBarrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
      const bool ok = recordResetPass(provider, feature, eval, camera, affinePrev, frameId, error);
      if (!ok) {
        endDiscard();
        return false;
      }
      if (!submitAndWait(error)) return false;
    } else {
      // Adjacent pair: the textures still hold the previous pair's current frame, which is this
      // pair's prev; run the reset pass on them without an upload.
      if (!beginCommand(error)) return false;
      const bool ok = recordResetPass(provider, feature, eval, camera, affinePrev, frameId, error);
      if (!ok) {
        endDiscard();
        return false;
      }
      if (!submitAndWait(error)) return false;
    }
    uploadMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - up0).count();
    // Current frame upload + pair evaluate + readback copy in one submission.
    const auto ev0 = std::chrono::steady_clock::now();
    packColor(cur, format, static_cast<uint16_t*>(colorUpPtr_));
    if (curMv) packMotion(*curMv, static_cast<uint16_t*>(motionUpPtr_), mvWidth, mvHeight);
    if (!beginCommand(error)) return false;
    memoryBarrier(VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    copyBufferToImage(colorUp_.buf, color_.image, width_, height_);
    if (curMv) copyBufferToImage(motionUp_.buf, motion_.image, motionWidth_, motionHeight_);
    memoryBarrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    if (!recordPairPass(provider, feature, eval, camera, affineCur, mfCount, mfIndex, frameId, error)) {
      endDiscard();
      return false;
    }
    if (!submitAndWait(error)) return false;
    evaluateMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ev0).count();
  } else {
    // Same pair as the cached one: the textures hold this pair's current frame already.
    const auto ev0 = std::chrono::steady_clock::now();
    if (!beginCommand(error)) return false;
    if (!recordPairPass(provider, feature, eval, camera, affineCur, mfCount, mfIndex, frameId, error)) {
      endDiscard();
      return false;
    }
    if (!submitAndWait(error)) return false;
    evaluateMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ev0).count();
  }

  const uint32_t disable = disableReadPtr_ ? *reinterpret_cast<const volatile uint32_t*>(disableReadPtr_) : 0u;
  result.suppressed = (disable != 0) && mfCount <= 1;
  const auto rb0 = std::chrono::steady_clock::now();
  if (!result.suppressed) unpackColor(out, format);
  result.readbackMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - rb0).count();
  result.uploadMs = uploadMs;
  result.evaluateMs = evaluateMs;
  result.wallMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wall0).count();
  result.valid = true;
  return true;
}

}  // namespace vdlssg
