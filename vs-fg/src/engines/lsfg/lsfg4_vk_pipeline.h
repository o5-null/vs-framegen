// lsfg4_vk_pipeline.h - official LSFG 4.0 Vulkan compute pipeline (lsfg-vk.dll SPIR-V shaders).
//
// Runs the lsfg-vk 4.0 graph (lsfg4_vk_signature): one pre-pass per source pair computes the
// pyramid, alpha/beta, gamma/delta/epsilon chains and the prepare pass; one main pass per
// generated frame runs the generate shader at the requested timestamp. Like lsfg::Pipeline the
// CPU path uses two ring slots (own UBO, descriptor set, readback buffer, command buffer, fence)
// so the host can unpack one frame while the GPU evaluates the next.
//
// The public surface mirrors lsfg::Pipeline / lsfg::Lsfg4Pipeline so LsfgSession can host any
// engine behind the same host scheduler.
#pragma once

#include "engines/lsfg/lsfg4_vk_shaders.h"
#include "engines/lsfg/lsfg4_vk_signature.h"
#include "engines/lsfg/lsfg_pipeline.h"
#include "engines/lsfg/lsfg_vk.h"
#include "engines/lsfg/lsfg_yuv_convert.h"

#include <cstdint>
#include <string>
#include <vector>

namespace lsfg {

class Lsfg4VkPipeline {
 public:
  // Ring slots of the CPU path; must match fg::kHostSlots (common/cpu_schedule.h).
  static constexpr int kSlots = 2;

  bool init(VkDeviceCtx* ctx, const Lsfg4VkShaderSet& shaders, uint32_t width, uint32_t height,
            const Options& options, std::string& error);
  void shutdown();

  uint32_t width() const { return width_; }
  uint32_t height() const { return height_; }
  int slotCount() const { return slotCount_; }
  uint32_t shaderCount() const { return uint32_t(pipes_.size()); }
  uint32_t passCount() const { return uint32_t(sig_ ? sig_->passes.size() : 0); }
  // Iteration count the shaders evaluate (alpha SkipTrailing / gamma-delta SkipLeading), mirroring
  // lsfg-vk's calculateMaxIters.
  uint32_t iterationLimit() const { return iters_; }

  uint8_t* uploadPrev();
  uint8_t* uploadCur();
  // Frame slot `slot` (0 or 1) of the two-frame upload buffer (uploadCur is slot 0, uploadPrev slot 1).
  uint8_t* uploadSlot(int slot);
  // Which upload slot holds the pair's current frame in the next pre-pass (see lsfg::Pipeline).
  void setUploadCurSlot(int slot) { uploadCurSlot_ = slot & 1; }
  const uint8_t* readback(int slot = 0) const;

  // CPU-path GPU YUV conversion (see lsfg::Pipeline / lsfg_yuv_convert.h).
  bool gpuYuvAvailable() const { return yuv_.valid(); }
  void setYuvConvert(bool uploadYuv, bool readbackYuv, const YuvConvertParams& params) {
    uploadYuv_ = uploadYuv;
    readbackYuv_ = readbackYuv;
    yuvParams_ = params;
  }
  // True when the session reused the previous frame's packed upload slot and its source layer
  // conversion from the previous pair: the pre-pass then converts only the current layer.
  void setYuvReusePrev(bool reuse) { yuvReusePrev_ = reuse; }
  VkDeviceSize frameBytes() const { return frameBytes_; }
  // GPU-resident mode: export the upload/readback allocations as Win32 handles for CUDA import
  // (mirrors lsfg::Pipeline::exportBufferHandles).
  bool exportBufferHandles(uint64_t& uploadHandle, uint64_t& readbackHandle, std::string& error);

  bool runPrePass(uint32_t iteration, std::string& error);
  bool submitPrePass(uint32_t iteration, std::string& error);
  // Wait for the pending pre-pass (if any) to finish; the upload buffer is free afterwards.
  bool waitPrePass(std::string& error);
  bool runMain(uint32_t iteration, float timestamp, int slot, std::string& error);
  bool waitSlot(int slot, std::string& error);
  void waitIdle();

 private:
  struct SubImage {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint32_t layers = 1;
  };
  struct Img {
    const Lsfg4VkImageSig* sig = nullptr;
    std::vector<SubImage> subimages;
  };
  struct SubIteration {
    uint32_t index = 0;  // per-shader iteration counter (subiteration push constant)
    Lsfg4VkDim dispatch;
    uint32_t flags = 0;
    bool skip = false;
  };
  struct SubStage {
    uint32_t shader = 0;
    std::vector<SubIteration> iterations;
  };
  struct Stage {
    std::vector<SubStage> subStages;
    std::vector<uint32_t> sampledImages;
    std::vector<uint32_t> storageImages;
  };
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
  uint32_t width_ = 0, height_ = 0, flowW_ = 0, flowH_ = 0;
  float flow_ = 1.0f;
  Options opts_;
  uint32_t iters_ = 10;
  int slotCount_ = kSlots;
  VkDeviceSize frameBytes_ = 0;
  const Lsfg4VkSignature* sig_ = nullptr;
  std::vector<Img> images_;  // indexed like Lsfg4VkSignature::images
  uint32_t inputImage_ = 0;
  uint32_t outputImage_ = 0;
  std::vector<Stage> stages_;
  size_t splitStage_ = 0;

  VkSampler samplers_[3] = {};
  VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
  VkPipelineLayout pipeLayout_ = VK_NULL_HANDLE;
  VkDescriptorPool descPool_ = VK_NULL_HANDLE;
  std::vector<VkShaderModule> shaderMods_;
  std::vector<VkPipeline> pipes_;  // indexed like Lsfg4VkSignature::shaders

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
  VkCommandPool pool_ = VK_NULL_HANDLE;

  // GPU YUV conversion (CPU path only; invalid in GPU-resident mode).
  YuvConvert yuv_;
  bool uploadYuv_ = false;
  bool readbackYuv_ = false;
  bool yuvReusePrev_ = false;
  YuvConvertParams yuvParams_;

  bool createResources(std::string& error);
  bool createDescriptors(std::string& error);
  bool createPipelines(const Lsfg4VkShaderSet& shaders, std::string& error);
  bool buildStages(std::string& error);
  bool transitionAll(std::string& error);

  void recordStages(VkCommandBuffer cmd, size_t beginStage, size_t endStage,
                    VkDescriptorSet set);
  void recordUploadAndPrePass(VkCommandBuffer cmd, uint32_t iteration);
  void recordMainPass(VkCommandBuffer cmd, int slot);
  bool submitPrePassLocked(uint32_t iteration, std::string& error);
  bool waitFence(VkFence fence, std::string& error);
  void writeUbo(UniformBuffer* ubo, uint32_t iteration, float timestamp);
  void flushUbo(VkDeviceMemory mem);
};

}  // namespace lsfg
