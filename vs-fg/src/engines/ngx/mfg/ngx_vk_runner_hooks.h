#pragma once
// Scheduler hooks for NgxVkRunner (split out of ngx_vk_runner.h). Included by ngx_vk_runner.h
// inside namespace vdlssg after the class declaration.

inline void NgxVkRunner::drain() {
  if (!device_) {
    curSlot_ = -1;
    curHasMv_ = false;
    texValid_ = false;
    texStreamId_ = 0;
    texPairIndex_ = -1;
    return;
  }
  for (int i = 0; i < kSlots; ++i) {
    std::string waitError;
    if (!waitSlotFence(i, waitError)) {
      FGLOG_W("vdlssg", "vulkan channel: drain wait failed slot=%d error=%s", i,
              waitError.c_str());
    }
  }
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
  // previous pair's last pass (or its reset pass), which must finish before the reset pass reads
  // the textures and before resetSlot's staging buffer is overwritten with the previous frame.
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
  if (!recordResetPass(cmd_[resetSlot], provider, feature, camera, affinePrev, error)) {
    failSlot(resetSlot, "EvaluateFeature (reset)", error);
    return false;
  }
  if (!submitSlot(resetSlot, error)) return false;

  // The current frame is staged for firstSlot: wait that slot's previous submission before
  // overwriting its staging buffers (submitPass copies it into the textures after the reset
  // pass's reads of them).
  if (!waitSlotFence(firstSlot, error)) return false;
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
    recordUploadStagedFrame(cmd_[slot], slot, curHasMv_);
    curSlot_ = -1;
  }
  if (!recordPairPass(cmd_[slot], provider, feature, slot, camera, affineCur, mfCount, mfIndex,
                      error)) {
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
  if (!recordResetPass(cmd_[slot], provider, feature, camera, affineCur, error)) {
    failSlot(slot, "EvaluateFeature (reset)", error);
    return false;
  }
  recordUploadStagedFrame(cmd_[slot], slot, hintMv != nullptr);
  const float* nextAffine = camera >= 2 ? hintAffineCur : affineCur;
  if (!recordPairPass(cmd_[slot], provider, feature, slot, camera, nextAffine, mfCount, 1, error)) {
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
