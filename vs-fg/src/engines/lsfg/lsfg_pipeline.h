// lsfg_pipeline.h - LSFG 3.1 Vulkan compute pipeline (8-bit quality variant).
//
// Built from the SPIR-V shaders inside lsfg-vk.dll and our own global descriptor layout that
// matches the binding numbers baked into those shaders (see lsfg_pipeline.cpp for the table).
// One pre-pass per source pair fills the motion structure; one main pass per generated frame
// blends it at the requested timestamp. The CPU path submits passes asynchronously into a small
// ring of slots (own UBO, readback buffer, descriptor set, command buffer and fence) so the host
// can unpack one frame while the GPU evaluates the next.
#pragma once

#include "engines/lsfg/lsfg_vk.h"
#include "engines/lsfg/lsfg_yuv_convert.h"

#include <cstdint>
#include <string>
#include <vector>

namespace lsfg {

struct UniformBuffer {
  float timestamp;
  uint32_t iteration;  // source layer index of the current frame
  uint32_t transferFunction;
  uint32_t colorSpace;
  float resolutionInvScale;
  float uiThreshold;
};

struct Dim {
  uint32_t w, h;
};

// Pipeline-wide generator options, mirroring the lsfg-vk profile/global configuration:
//   flow              flow_scale (0.25..1.0): size of the motion field inside the frame
//   performance       performance_mode: the +24 shader set, mul=1 (half the intermediate layers)
//   halfPrecision     allow_fp16: the +48 half-precision shader set
//   colorSpace        lsfg-vk ColorSpace: 0 sRGB, 1 HDR10, 2 scRGB, 3 DCI-P3
//   transferFunction  lsfg-vk TransferFunction: 0 sRGB, 1 Linear, 2 HDR10-PQ, 3 HDR10-HLG,
//                     4 scRGB-nl, 5 DCI-P3
struct Options {
  float flow = 1.0f;
  bool performance = false;
  bool halfPrecision = false;
  uint32_t colorSpace = 0;
  uint32_t transferFunction = 0;
  // GPU-resident mode: the upload and readback buffers are device-local exportable allocations
  // shared with CUDA (no host mappings); the CUDA stage converts frames into and out of them.
  bool exportBuffers = false;
};

class Pipeline {
 public:
  // Ring slots of the CPU path; must match fg::kHostSlots (common/cpu_schedule.h).
  static constexpr int kSlots = 2;

  bool init(VkDeviceCtx* ctx, const std::wstring& dllPath, uint32_t width, uint32_t height,
            const Options& options, std::string& error);
  void shutdown();

  uint32_t width() const { return width_; }
  uint32_t height() const { return height_; }
  int slotCount() const { return slotCount_; }

  // Host-mapped staging buffers: the session packs frames into uploadPrev/uploadCur and reads the
  // generated frame back from readback(slot). Both are plain RGBA8, width*height*4 bytes.
  uint8_t* uploadPrev();
  uint8_t* uploadCur();
  // Frame slot `slot` (0 or 1) of the two-frame upload buffer (uploadCur is slot 0, uploadPrev slot 1).
  uint8_t* uploadSlot(int slot);
  // Which upload slot holds the pair's current frame in the next pre-pass (0 by default: cur at 0,
  // prev at 1). The session sets 1 when the previous pair's current frame already sits in slot 1 and
  // only the new current frame had to be packed (avoids re-packing `prev` every pair).
  void setUploadCurSlot(int slot) { uploadCurSlot_ = slot & 1; }
  const uint8_t* readback(int slot = 0) const;

  // CPU-path GPU YUV conversion (see lsfg_yuv_convert.h): when the session enables it the upload
  // slots hold packed 8-bit 4:2:0 YUV planes instead of RGBA8, the pre-pass converts them into
  // source_ on the GPU, and the main pass converts output_ into packed YUV in the readback buffer
  // (so readback() points at packed YUV, not RGBA8). Unavailable in GPU-resident mode.
  bool gpuYuvAvailable() const { return yuv_.valid(); }
  void setYuvConvert(bool uploadYuv, bool readbackYuv, const YuvConvertParams& params) {
    uploadYuv_ = uploadYuv;
    readbackYuv_ = readbackYuv;
    yuvParams_ = params;
  }
  // True when the session reused the previous frame's packed upload slot and its source layer
  // conversion from the previous pair: the pre-pass then converts only the current layer.
  void setYuvReusePrev(bool reuse) { yuvReusePrev_ = reuse; }

  // GPU-resident mode: the upload and readback buffers are exportable allocations instead of host
  // mappings. exportBufferHandles returns new Win32 NT handles the caller closes.
  bool exportBuffers() const { return opts_.exportBuffers; }
  VkDeviceSize frameBytes() const { return frameBytes_; }
  bool exportBufferHandles(uint64_t& uploadHandle, uint64_t& readbackHandle, std::string& error);

  // Synchronous pre-pass (priming and the GPU-resident path): submits and waits.
  bool runPrePass(uint32_t iteration, std::string& error);
  // Asynchronous pre-pass for the CPU path: submits the upload + pre-pass without waiting; the
  // main pass submitted afterwards on the same queue is ordered after it.
  bool submitPrePass(uint32_t iteration, std::string& error);
  // Wait for the pending pre-pass (if any) to finish; the upload buffer is free afterwards.
  bool waitPrePass(std::string& error);
  // Records and submits the main pass for timestamp = index/(total+1) into slot, without waiting.
  bool runMain(uint32_t iteration, float timestamp, int slot, std::string& error);
  // Waits for the slot's main pass and makes its readback buffer visible to the host.
  bool waitSlot(int slot, std::string& error);
  // Waits for every in-flight pre-pass/main pass (teardown, error recovery).
  void waitIdle();

 private:
  struct Img {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0, layers = 1;
    VkFormat format = VK_FORMAT_UNDEFINED;
  };

  // One ring slot: everything the host overwrites while another slot's pass is in flight.
  struct Slot {
    VkBuffer uboBuf = VK_NULL_HANDLE;
    VkDeviceMemory uboMem = VK_NULL_HANDLE;
    UniformBuffer* ubo = nullptr;
    VkDescriptorSet descSet = VK_NULL_HANDLE;
    VkBuffer readbackBuf = VK_NULL_HANDLE;
    VkDeviceMemory readbackMem = VK_NULL_HANDLE;
    uint8_t* readback = nullptr;
    VkCommandBuffer cmdMain = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool pending = false;
  };

  VkDeviceCtx* c_ = nullptr;
  uint32_t width_ = 0, height_ = 0;
  float flow_ = 1.0f;
  Options opts_;
  // Layer multiplier of the aggregate shaders: 2 for the quality set, 1 for the performance set.
  // alpha0/1 hold mul layers, alpha2 2*mul, alpha3 writes 4*mul total (4 or 2 per source frame),
  // gamma/delta flipflops 2*mul (after the fixed 3-layer gamma0/delta0), epsilon mul.
  uint32_t mul_ = 2;
  VkDeviceSize frameBytes_ = 0;

  std::vector<Img*> images_;  // owns every Img
  Img* source_ = nullptr;
  Img* output_ = nullptr;
  Img* mip_[7] = {};
  Img* betaMip_[6] = {};
  Img* alphaFf0_[7] = {};
  Img* alphaFf1_[7] = {};
  Img* alphaFf2_[7] = {};
  Img* alphaRes_[7] = {};
  Img* betaFf_[4] = {};
  Img* gammaFf_[7][4] = {};
  Img* gammaRes_[7] = {};
  Img* deltaFf_[3][4] = {};
  Img* deltaRes_[3] = {};
  Img* epsFf_[3][4] = {};
  Img* epsRes_[3] = {};
  Dim e1_[7] = {};
  Dim e2_[7] = {};
  uint32_t flowW_ = 0, flowH_ = 0;

  VkSampler samplers_[3] = {};
  VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
  VkPipelineLayout pipeLayout_ = VK_NULL_HANDLE;
  VkDescriptorPool descPool_ = VK_NULL_HANDLE;
  VkPipeline pipes_[26] = {};
  VkShaderModule shaderMods_[26] = {};

  // CPU-path ring: slotCount_ main slots (1 in GPU-resident mode) plus one pre-pass UBO/descriptor
  // set so an in-flight pre-pass never shares its UBO with the main pass recorded after it.
  int slotCount_ = kSlots;
  Slot slots_[kSlots];
  VkBuffer uboPreBuf_ = VK_NULL_HANDLE;
  VkDeviceMemory uboPreMem_ = VK_NULL_HANDLE;
  UniformBuffer* uboPre_ = nullptr;
  VkDescriptorSet descPre_ = VK_NULL_HANDLE;
  VkCommandBuffer cmdPre_ = VK_NULL_HANDLE;
  VkFence fencePre_ = VK_NULL_HANDLE;
  bool prePending_ = false;

  VkBuffer uploadBuf_ = VK_NULL_HANDLE;
  VkDeviceMemory uploadMem_ = VK_NULL_HANDLE;
  uint8_t* upload_ = nullptr;
  int uploadCurSlot_ = 0;

  // GPU YUV conversion (CPU path only; invalid in GPU-resident mode).
  YuvConvert yuv_;
  bool uploadYuv_ = false;
  bool readbackYuv_ = false;
  bool yuvReusePrev_ = false;
  YuvConvertParams yuvParams_;

  VkCommandPool pool_ = VK_NULL_HANDLE;

  Img* makeImage(uint32_t w, uint32_t h, VkFormat format, uint32_t layers, VkImageUsageFlags usage,
                 std::string& error);
  bool createResources(std::string& error);
  bool createDescriptors(std::string& error);
  bool createPipelines(const std::wstring& dllPath, std::string& error);
  bool transitionAll(std::string& error);

  void recordUploadAndPrePass(VkCommandBuffer cmd, uint32_t iteration);
  void recordMainPass(VkCommandBuffer cmd, int slot);
  bool submitPrePassLocked(uint32_t iteration, std::string& error);
  bool waitFence(VkFence fence, std::string& error);
  void writeUbo(UniformBuffer* ubo, uint32_t iteration, float timestamp);
  void flushUbo(VkDeviceMemory mem);
  void dispatchPass(VkCommandBuffer cmd, int shader, uint32_t gx, uint32_t gy, uint32_t special,
                    uint32_t sub);
};

}  // namespace lsfg
