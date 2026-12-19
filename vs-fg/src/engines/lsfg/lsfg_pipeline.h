// lsfg_pipeline.h - LSFG 3.1 Vulkan compute pipeline (8-bit quality variant).
//
// Built from the SPIR-V shaders inside lsfg-vk.dll and our own global descriptor layout that
// matches the binding numbers baked into those shaders (see lsfg_pipeline.cpp for the table).
// One pre-pass per source pair fills the motion structure; one main pass per generated frame
// blends it at the requested timestamp.
#pragma once

#include "engines/lsfg/lsfg_vk.h"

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
  bool init(VkDeviceCtx* ctx, const std::wstring& dllPath, uint32_t width, uint32_t height,
            const Options& options, std::string& error);
  void shutdown();

  uint32_t width() const { return width_; }
  uint32_t height() const { return height_; }

  // Host-mapped staging buffers: the session packs frames into uploadPrev/uploadCur and reads the
  // generated frame back from readback(). Both are plain RGBA8, width*height*4 bytes.
  uint8_t* uploadPrev();
  uint8_t* uploadCur();
  const uint8_t* readback() const;

  // GPU-resident mode: the upload and readback buffers are exportable allocations instead of host
  // mappings. exportBufferHandles returns new Win32 NT handles the caller closes.
  bool exportBuffers() const { return opts_.exportBuffers; }
  VkDeviceSize frameBytes() const { return frameBytes_; }
  bool exportBufferHandles(uint64_t& uploadHandle, uint64_t& readbackHandle, std::string& error);

  // Uploads the two packed source frames and runs the pre-pass (iteration = source index).
  bool runPrePass(uint32_t iteration, std::string& error);
  // Runs the main pass for timestamp = index/(total+1) and copies the result to the readback map.
  bool runMain(float timestamp, std::string& error);

 private:
  struct Img {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0, layers = 1;
    VkFormat format = VK_FORMAT_UNDEFINED;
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
  VkDescriptorSet descSet_ = VK_NULL_HANDLE;
  VkPipeline pipes_[26] = {};
  VkShaderModule shaderMods_[26] = {};

  VkBuffer uboBuf_ = VK_NULL_HANDLE;
  VkDeviceMemory uboMem_ = VK_NULL_HANDLE;
  UniformBuffer* ubo_ = nullptr;
  VkBuffer uploadBuf_ = VK_NULL_HANDLE;
  VkDeviceMemory uploadMem_ = VK_NULL_HANDLE;
  uint8_t* upload_ = nullptr;
  VkBuffer readbackBuf_ = VK_NULL_HANDLE;
  VkDeviceMemory readbackMem_ = VK_NULL_HANDLE;
  uint8_t* readback_ = nullptr;

  VkCommandPool pool_ = VK_NULL_HANDLE;
  VkCommandBuffer cmdPre_ = VK_NULL_HANDLE;
  VkCommandBuffer cmdMain_ = VK_NULL_HANDLE;
  VkFence fence_ = VK_NULL_HANDLE;

  Img* makeImage(uint32_t w, uint32_t h, VkFormat format, uint32_t layers, VkImageUsageFlags usage,
                 std::string& error);
  bool createResources(std::string& error);
  bool createDescriptors(std::string& error);
  bool createPipelines(const std::wstring& dllPath, std::string& error);
  bool transitionAll(std::string& error);

  void recordUploadAndPrePass(VkCommandBuffer cmd, uint32_t iteration);
  void recordMainPass(VkCommandBuffer cmd);
  bool submitAndWait(VkCommandBuffer cmd, std::string& error);
  void writeUbo(uint32_t iteration, float timestamp);
  void dispatchPass(VkCommandBuffer cmd, int shader, uint32_t gx, uint32_t gy, uint32_t special,
                    uint32_t sub);
};

}  // namespace lsfg
