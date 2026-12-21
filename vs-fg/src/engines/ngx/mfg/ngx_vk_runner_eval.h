#pragma once
// EvaluateFeature recording for NgxVkRunner (split out of ngx_vk_runner.h). Included by
// ngx_vk_runner.h inside namespace vdlssg after the class declaration.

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

// Fills the persistent resource descriptors handed to EvaluateFeature. They live on the runner
// (not on the recording call's stack) because the provider may keep pointers to them until the
// GPU finishes the command buffer.
inline void NgxVkRunner::initResourceDescriptors() {
  resColor_ = imageViewResource(color_.view, color_.image, VK_FORMAT_R16G16B16A16_SFLOAT, width_,
                                height_, false);
  resDepth_ =
      imageViewResource(depth_.view, depth_.image, VK_FORMAT_R32_SFLOAT, width_, height_, false);
  resMv_ = imageViewResource(motion_.view, motion_.image, VK_FORMAT_R16G16_SFLOAT, motionWidth_,
                             motionHeight_, false);
  resOut_ =
      imageViewResource(out_.view, out_.image, VK_FORMAT_R16G16B16A16_SFLOAT, width_, height_, true);
  resDis_ = NVSDK_NGX_Resource_VK{};
  resDis_.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_BUFFER;
  resDis_.ReadWrite = true;
  resDis_.Resource.BufferInfo.Buffer = disable_.buf;
  resDis_.Resource.BufferInfo.SizeInBytes = 4;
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
  if (rgb10_) opt.colorBuffersHDR = true;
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
    if (!endDiscard(0) && error.empty()) {
      error = "vdlssg: vulkan channel: vkEndCommandBuffer failed";
    }
    return false;
  }
  return submitSlot(0, error) && waitSlotFence(0, error);
}

// Records one EvaluateFeature call into cmd: clears the disable flag, builds the options for the
// pass and hands the persistent resource descriptors to the provider.
inline bool NgxVkRunner::recordEvaluate(VkCommandBuffer cmd, NgxProvider& provider,
                                        NgxDlssgFeature& feature, bool reset, uint32_t mfCount,
                                        uint32_t mfIndex, int camera, const float* affine,
                                        std::string& error) {
  NVSDK_NGX_VK_DLSSG_Eval_Params eval{};
  eval.pBackbuffer = &resColor_;
  eval.pHudless = &resColor_;
  eval.pDepth = &resDepth_;
  eval.pMVecs = &resMv_;
  eval.pOutputInterpFrame = &resOut_;
  eval.pOutputDisableInterpolation = &resDis_;
  api_.cmdFillBuffer(cmd, disable_.buf, 0, 4, 0u);
  memoryBarrier(cmd, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
  NVSDK_NGX_DLSSG_Opt_Eval_Params opt{};
  buildOptions(opt, reset, mfCount, mfIndex, camera, affine);
  feature.params->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, frameId++);
  const NVSDK_NGX_Result r = provider.evaluateVulkan(cmd, feature, eval, opt);
  if (NVSDK_NGX_FAILED(r)) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "0x%08x", unsigned(r));
    error = std::string("vdlssg: provider mfg: Vulkan EvaluateFeature") +
            (reset ? " (reset)" : "") + " failed (NGX " + buf + ")";
    return false;
  }
  return true;
}

inline bool NgxVkRunner::recordResetPass(VkCommandBuffer cmd, NgxProvider& provider,
                                         NgxDlssgFeature& feature, int camera, const float* affine,
                                         std::string& error) {
  return recordEvaluate(cmd, provider, feature, true, 1, 1, camera, affine, error);
}

inline bool NgxVkRunner::recordPairPass(VkCommandBuffer cmd, NgxProvider& provider,
                                        NgxDlssgFeature& feature, int b, int camera,
                                        const float* affine, uint32_t mfCount, uint32_t mfIndex,
                                        std::string& error) {
  if (!recordEvaluate(cmd, provider, feature, false, mfCount, mfIndex, camera, affine, error)) {
    return false;
  }
  memoryBarrier(cmd, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
  copyImageToBuffer(cmd, out_.image, readBuf_[b].buf, width_, height_);
  copyBuffer(cmd, disable_.buf, disableRead_[b].buf, 4);
  memoryBarrier(cmd, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
  return true;
}
