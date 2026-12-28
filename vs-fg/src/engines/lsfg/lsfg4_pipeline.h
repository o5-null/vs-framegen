// lsfg4_pipeline.h - LSFG 4.0 Vulkan compute pipeline (quality / SDR / RGBA8 variant).
//
// Port of MAKO's Lsfg40Graph (GPL-3.0-or-later): the 32 DXBC shaders (401..432 of Lossless.dll,
// translated to SPIR-V by lsfg4_shaders) are dispatched as one graph per source pair (pre-pass:
// pyramid, features, UI detection, bidirectional motion/refinement/blending, occlusion) and one
// synthesis pass (404) per generated frame. Every pass owns its descriptor set in one shared
// 24-binding layout: b0 UBO, b16..17 samplers, b32..44 sampled images, b48..55 storage images.
//
// The public surface mirrors lsfg::Pipeline so the session can host either engine behind the same
// scheduler: host-mapped upload/readback, asynchronous pre-pass + per-slot main passes.
#pragma once

#include "engines/lsfg/lsfg4_shaders.h"
#include "engines/lsfg/lsfg_vk.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace lsfg {

// Image extent; namespace-level so the anonymous-namespace geometry helpers in lsfg4_pipeline.cpp
// share the same type as Lsfg4Pipeline::Dim.
struct Lsfg4Dim {
  uint32_t w = 0, h = 0;
};

struct Lsfg4Options {
  float flow = 1.0f;
  // Selects the linear HDR model constants (advancedColorKind=2, hdrSupport=1). The CPU RGBA8
  // path currently always runs the SDR model.
  bool hdr = false;
};

class Lsfg4Pipeline {
 public:
  // Ring slots of the CPU path; must match fg::kHostSlots (common/cpu_schedule.h).
  static constexpr int kSlots = 2;

  bool init(VkDeviceCtx* ctx, const Lsfg4ShaderSet& shaders, uint32_t width, uint32_t height,
            const Lsfg4Options& options, std::string& error);
  void shutdown();

  uint32_t width() const { return width_; }
  uint32_t height() const { return height_; }
  int slotCount() const { return kSlots; }
  uint32_t levelCount() const { return levels_; }
  uint32_t passCount() const { return passCount_; }

  // Host-mapped staging: uploadCur()/uploadPrev() hold plain RGBA8 (cur at 0, prev at frameBytes),
  // readback(slot) returns the generated RGBA8 frame once waitSlot(slot) succeeded.
  uint8_t* uploadPrev();
  uint8_t* uploadCur();
  // Frame slot `slot` (0 or 1) of the two-frame upload buffer (uploadCur is slot 0, uploadPrev slot 1).
  uint8_t* uploadSlot(int slot);
  // Which upload slot holds the pair's current frame in the next pre-pass (see lsfg::Pipeline).
  void setUploadCurSlot(int slot) { uploadCurSlot_ = slot & 1; }
  // Skip copying the previous frame in the next pre-pass (its image still holds it from the
  // previous pair's pre-pass); the session sets this when the previous frame was reused.
  void setYuvReusePrev(bool reuse) { yuvReusePrev_ = reuse; }
  const uint8_t* readback(int slot = 0) const;
  VkDeviceSize frameBytes() const { return frameBytes_; }

  bool runPrePass(uint32_t iteration, std::string& error);
  bool submitPrePass(uint32_t iteration, std::string& error);
  // Wait for the pending pre-pass (if any) to finish; the upload buffer is free afterwards.
  bool waitPrePass(std::string& error);
  // Launches the synthesis pass (404) of the pair identified by `iteration` (parity) into `slot`.
  bool runMain(uint32_t iteration, float timestamp, int slot, std::string& error);
  bool waitSlot(int slot, std::string& error);
  void waitIdle();

 private:
  using Dim = Lsfg4Dim;
  struct Img {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
  };
  struct Pass {
    int stage = 0;  // index 0..31 into pipes_
    uint32_t gx = 1, gy = 1;
    VkDescriptorSet set = VK_NULL_HANDLE;
  };
  struct Slot {
    VkBuffer readbackBuf = VK_NULL_HANDLE;
    VkDeviceMemory readbackMem = VK_NULL_HANDLE;
    uint8_t* readback = nullptr;
    VkCommandBuffer cmdMain = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool pending = false;
  };

  VkDeviceCtx* c_ = nullptr;
  uint32_t width_ = 0, height_ = 0;
  Dim flow_ = {};
  float flowScale_ = 1.0f;
  bool hdr_ = false;
  uint32_t levels_ = 1, refined_ = 1, synth_ = 1;
  uint32_t passCount_ = 0;
  VkDeviceSize frameBytes_ = 0;

  std::vector<std::unique_ptr<Img>> owned_;
  Img* frameCopies_[2] = {};
  std::vector<Img*> pyramid_;
  std::vector<Img*> features_;        // [parity][level][4]
  std::vector<Img*> globalFeatures_;  // [parity][2]
  std::vector<std::vector<Img*>> scratch_;         // [level][6 or 8]
  std::vector<std::vector<Img*>> scratchB_;        // [level][8], levels 1+
  std::vector<std::vector<Img*>> featureScratch_;  // [level][8]
  std::vector<Img*> motionA_, motionB_, refinedA_, refinedB_;
  std::vector<Img*> blendA0_, blendA1_, blendB0_, blendB1_;
  Img* tail0_ = nullptr;
  Img* tail1_ = nullptr;
  Img* uiMask_ = nullptr;
  Img* uiHistory_ = nullptr;
  Img* zero_ = nullptr;
  Img* sink_ = nullptr;
  Img* sinkB_ = nullptr;
  Img* sourceImages_[2] = {};
  Img* destImages_[kSlots] = {};

  VkSampler samplers_[2] = {};  // 0 border black, 1 edge clamp
  VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
  VkPipelineLayout pipeLayout_ = VK_NULL_HANDLE;
  VkDescriptorPool descPool_ = VK_NULL_HANDLE;
  VkPipeline pipes_[kLsfg4StageCount] = {};

  std::vector<Pass> prepass_[2];
  std::vector<Pass> outputs_[2];

  VkBuffer uboBuf_ = VK_NULL_HANDLE;
  VkDeviceMemory uboMem_ = VK_NULL_HANDLE;
  uint8_t* uboMap_ = nullptr;
  VkBuffer uploadBuf_ = VK_NULL_HANDLE;
  VkDeviceMemory uploadMem_ = VK_NULL_HANDLE;
  uint8_t* upload_ = nullptr;
  int uploadCurSlot_ = 0;
  bool yuvReusePrev_ = false;

  Slot slots_[kSlots];
  VkCommandBuffer cmdPre_ = VK_NULL_HANDLE;
  VkFence fencePre_ = NULL;
  bool prePending_ = false;
  VkCommandPool pool_ = VK_NULL_HANDLE;

  Img* makeImage(uint32_t w, uint32_t h, VkFormat format, VkImageUsageFlags usage,
                 std::string& error);
  Img* feature(size_t p, uint32_t l, size_t k);
  Img* at(const std::vector<Img*>& images, uint32_t level);
  bool createResources(std::string& error);
  bool createDescriptors(std::string& error);
  bool buildPipelines(const Lsfg4ShaderSet& shaders, std::string& error);
  bool buildPasses(std::string& error);
  bool addPass(std::vector<Pass>& list, int stage, const std::vector<Img*>& sampled,
               const std::vector<Img*>& storage, VkDeviceSize uboOffset, Dim groups,
               std::string& error);
  bool transitionAll(std::string& error);

  void recordPrePass(VkCommandBuffer cmd, uint32_t iteration);
  void recordMainPass(VkCommandBuffer cmd, int parity, int slot);
  bool submitPrePassLocked(uint32_t iteration, std::string& error);
  bool waitFence(VkFence fence, std::string& error);
  void computeBarrier(VkCommandBuffer cmd);
  void writeUbo(uint32_t index, float timestamp);
};

}  // namespace lsfg
