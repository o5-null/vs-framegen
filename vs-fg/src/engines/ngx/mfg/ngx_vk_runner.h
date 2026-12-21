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
//
// The implementation is split by responsibility into header-only files included at the bottom of
// this file: ngx_vk_runner_device.h (device setup and resources), ngx_vk_runner_cmds.h (command
// recording/submission helpers), ngx_vk_runner_io.h (CPU <-> GPU frame packing), ngx_vk_runner_eval.h
// (EvaluateFeature recording) and ngx_vk_runner_hooks.h (scheduler hooks).

#include <Windows.h>
#include <immintrin.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "common/color_pack.h"
#include "common/cpu_schedule.h"
#include "common/fg_log.h"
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
  // submitted on the slot after `firstSlot` (the scheduler's next submitPass slot), and the
  // current frame is staged for `firstSlot` after that slot's previous submission finished.
  // `affinePrev`/`affineCur` are the camera affines for the prev/cur frames (only read when
  // camera >= 2).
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
    // True while the memory is mapped; persistent staging buffers are unmapped before the
    // buffer/memory is destroyed.
    bool mapped = false;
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
  // Upper bound for a single fence wait so a hung GPU cannot block the host forever.
  static constexpr uint64_t kFenceTimeoutNs = 5000000000ull;

  bool beginCommand(int slot, std::string& error);
  bool endDiscard(int slot);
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
  // Orders the previous pass's accesses before the staged copy and uploads the staged colour
  // (and motion, when hasMv) from slot's staging buffers into the textures.
  void recordUploadStagedFrame(VkCommandBuffer cmd, int slot, bool hasMv);

  void packColor(const fg::PlaneView& frame, const fg::ColorFormat& format, uint16_t* dst);
  void packMotion(const fg::PlaneView& mv, uint16_t* dst, uint32_t fieldW, uint32_t fieldH);
  void unpackColor(const fg::PlaneSink& sink, const fg::ColorFormat& format, int b);
  // Fills the persistent NVSDK_NGX_Resource_VK descriptors used by EvaluateFeature.
  void initResourceDescriptors();
  bool recordEvaluate(VkCommandBuffer cmd, NgxProvider& provider, NgxDlssgFeature& feature,
                      bool reset, uint32_t mfCount, uint32_t mfIndex, int camera,
                      const float* affine, std::string& error);
  bool recordResetPass(VkCommandBuffer cmd, NgxProvider& provider, NgxDlssgFeature& feature,
                       int camera, const float* affine, std::string& error);
  bool recordPairPass(VkCommandBuffer cmd, NgxProvider& provider, NgxDlssgFeature& feature, int b,
                      int camera, const float* affine, uint32_t mfCount, uint32_t mfIndex,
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
  VkCommandBuffer cmd_[kSlots] = {};
  VkFence fence_[kSlots] = {};
  VkPhysicalDeviceMemoryProperties memProps_{};

  uint32_t width_ = 0;
  uint32_t height_ = 0;
  uint32_t motionWidth_ = 0;
  uint32_t motionHeight_ = 0;
  bool rgb10_ = false;
  // Sticky flag set on VK_ERROR_DEVICE_LOST; later submissions and waits are refused.
  bool deviceLost_ = false;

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
  // Persistent resource descriptors for EvaluateFeature: the provider may keep pointers to them
  // until the GPU finishes the command buffer, so they must not live on the recording call's
  // stack.
  NVSDK_NGX_Resource_VK resColor_{};
  NVSDK_NGX_Resource_VK resDepth_{};
  NVSDK_NGX_Resource_VK resMv_{};
  NVSDK_NGX_Resource_VK resOut_{};
  NVSDK_NGX_Resource_VK resDis_{};
  // Backbuffer frame id handed to every EvaluateFeature call (NGX correlation).
  uint64_t frameId = 0;
};

#include "engines/ngx/mfg/ngx_vk_runner_device.h"
#include "engines/ngx/mfg/ngx_vk_runner_cmds.h"
#include "engines/ngx/mfg/ngx_vk_runner_io.h"
#include "engines/ngx/mfg/ngx_vk_runner_eval.h"
#include "engines/ngx/mfg/ngx_vk_runner_hooks.h"

}  // namespace vdlssg
