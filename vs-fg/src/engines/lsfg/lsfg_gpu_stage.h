// State shared by the two translation units of the GPU-resident LSFG path.
//
// The shared GPU-resident machinery (context/stream/timeline, plane imports, deferred release,
// output publication, the shared yuv/RGBA conversion kernels and the GPU scene measurement) lives
// in gpu/gpu_stage.h. This header adds what is specific to LSFG: the CUDA device matching the
// session's Vulkan device, the session's exported RGBA8 upload/readback buffers imported as linear
// CUDA memory, and the source-slot cache.
//
// lsfg_gpu.cpp owns the device half. lsfg_gpu_filter.cpp owns the frame half: which frames a pair
// needs, the cut/duplicate decision, the held frames.
#pragma once

#include "common/fg_scene.h"
#include "common/fg_types.h"
#include "engines/lsfg/lsfg_gpu.h"
#include "engines/lsfg/lsfg_session.h"
#include "gpu/gpu_stage.h"

#include <cuda.h>

#include <cstdint>
#include <mutex>
#include <string>

namespace lsfg {
namespace gpu {

using fg::gpu::bindContext;
using fg::gpu::copyFrame;
using fg::gpu::finishFrame;
using fg::gpu::finishImports;
using fg::gpu::importFrame;
using fg::gpu::importOutput;
using fg::gpu::ImportedFrame;
using fg::gpu::publishOutput;
using fg::gpu::StageBase;
using fg::gpu::sync;

struct Stage : StageBase {
  LsfgSession* session = nullptr;
  int cuDevice = -1;

  vsgpu::Kernels kernels;

  // The session's RGBA8 buffers, imported as linear CUDA memory:
  //   uploadPtr     = cur source frame (offset 0 of the upload allocation)
  //   uploadPrevPtr = prev source frame (offset frameBytes)
  //   readbackPtr   = the generated frame the Vulkan pipeline writes
  CUexternalMemory uploadExt = nullptr;
  CUdeviceptr uploadPtr = 0;
  CUdeviceptr uploadPrevPtr = 0;
  CUexternalMemory readbackExt = nullptr;
  CUdeviceptr readbackPtr = 0;
  VkDeviceSize frameBytes = 0;

  // 一拍二/三：同一重复组、同一位置只跑一次 main pass，组内重复的输出帧复用 readback 内容。
  int64_t resultPair = -1;
  int64_t resultPairB = -1;
  uint32_t resultPos = 0;
  uint32_t resultCount = 0;
  uint64_t resultStream = 0;
  fg::ColorFormat resultFormat;

  // 每张源面（0 = prev，1 = cur）当前装着哪个源帧的 RGBA8。
  struct SourceSlot {
    int64_t frame = -1;
    CUdeviceptr target = 0;
    fg::ColorFormat format;
    bool valid = false;
  };
  SourceSlot srcSlots[2];
};

// ---- device half (lsfg_gpu.cpp) ----

// yuv (as exported) -> the session's RGBA8 upload buffer, one call per frame of the pair.
bool toSourceSlot(Stage& stage, const ImportedFrame& frame, int slot, const fg::ColorFormat& format,
                  std::string& error);

// The session's RGBA8 readback buffer -> the new GPU frame's YUV planes.
bool fromDstSlot(Stage& stage, VSFrame* out, const fg::ColorFormat& format, std::string& error);

}  // namespace gpu
}  // namespace lsfg
