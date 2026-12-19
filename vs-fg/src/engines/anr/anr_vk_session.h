// Apex Neural Rendering (ANR) frame generation session, Vulkan backend.
//
// The D3D12 session (anr_session.cpp) drives the pack through the D3D12 provider exports and then
// copies every interpolated frame back to the host slot by slot -> a D3D12 texture, a copy into a
// readback buffer, a Map, and finally an unpack into three float planes. That whole bridge is the
// dominant cost of a pair at high multi ratios.
//
// This session drives the same pack through the Vulkan provider exports instead
// (NVSDK_NGX_VULKAN_*). It owns a Vulkan device, uploads the pair into our own VkImages, runs the
// N evaluates for one pair inside a single command buffer and a single submit (the official shape),
// then copies every output image into one host-visible staging buffer with a single map. Budget is
// still one host readback per pair - it just moved from N per-slot Maps to one.
//
// v1 keeps writing CPU frames (fg::PlaneSink), so it needs no VapourSynth Vulkan API: the plugin
// still declares CPU output and fg_filter reads the planes it produces. A later pass can hand the
// staging copy to VapourSynth as a GPU frame without touching the generator side.
//
// Only RGB 16F is supported (the ANR pack always runs on an RGBA16F backbuffer); YUV formats are
// rejected. 2x and Nx share one path: count evaluates, one submit, one readback.

#pragma once

#include "common/fg_types.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace anrvk {

using fg::ColorFormat;
using fg::Config;
using fg::GenerateResult;
using fg::PlaneSink;
using fg::PlaneView;

class AnrVkSession {
 public:
  // One session per process: the ANR pack keeps a device, a program cache and a process wide
  // parameter surface, so a second filter of the same shape shares the session.
  static AnrVkSession* acquire(const Config& config, std::string& error);
  static void release(AnrVkSession* session, bool keep = true);

  bool generate(const PlaneView& prev, const PlaneView& cur, const PlaneView* prevMv,
                const PlaneView* curMv, uint64_t streamId, int64_t pairIndex,
                uint32_t multiFrameCount, uint32_t multiFrameIndex, const ColorFormat& format,
                const PlaneSink& out, GenerateResult& result, std::string& error);

  uint64_t newStream();
  void resetHistory();
  uint32_t width() const;
  uint32_t height() const;

  ~AnrVkSession();

  // The Vulkan backend has no D3D12 objects. fg_filter/fg_create never call these on the ANR
  // path; they exist so the shared Session alias stays source compatible if a caller asks.
  void* device() const;
  void* queue() const;

 private:
  AnrVkSession();
  AnrVkSession(const AnrVkSession&) = delete;
  AnrVkSession& operator=(const AnrVkSession&) = delete;

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace anrvk
