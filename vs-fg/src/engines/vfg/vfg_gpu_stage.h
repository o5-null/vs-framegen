// State shared by the two translation units of the GPU-resident path.
//
// The shared GPU-resident machinery (context/stream/timeline, plane imports, deferred release,
// output publication) lives in gpu/gpu_stage.h. This header adds what is specific to VFG: the
// session's CUDA context, the packed RGBA source/output surfaces, the source-slot cache and the
// per-slot readiness events.
//
// vfg_gpu.cpp owns the device half. vfg_gpu_filter.cpp owns the frame half: which frames a pair
// needs, the cut/duplicate decision, the held frames. The declarations below are the interface
// between the two and are not used anywhere else.
#pragma once

#include "common/fg_scene.h"
#include "common/fg_types.h"
#include "engines/vfg/vfg_gpu.h"
#include "engines/vfg/vfg_session.h"
#include "gpu/gpu_stage.h"

#include <cuda.h>

#include <cstdint>
#include <mutex>
#include <string>

namespace vfg {
namespace gpu {

using fg::gpu::CuEvents;
using fg::gpu::cuEvents;
using fg::gpu::bindContext;
using fg::gpu::copyFrame;
using fg::gpu::finishFrame;
using fg::gpu::finishImports;
using fg::gpu::importFrame;
using fg::gpu::importOutput;
using fg::gpu::ImportedFrame;
using fg::gpu::ImportKey;
using fg::gpu::PlaneRef;
using fg::gpu::publishOutput;
using fg::gpu::StageBase;
using fg::gpu::sync;
using fg::gpu::updateReservation;

struct Stage : StageBase {
  VfgSession* session = nullptr;

  vsgpu::Kernels kernels;
  bool eightBit = false;

  // 一拍二/三：同一重复组只生成一次，组内各输出帧直接取 dst[j-1]。
  int cadenceG = -1;
  int cadenceK = 0;

  // 每张源面（0 = prev / 组头，1 = cur / 组尾）当前装着哪个源帧的 RGBA。
  // 一拍二/三的组里组内每个输出帧都要求同一对源帧，转换本来会重复 k*multi 次；
  // 记住「这张槽是哪一帧」就能只转一次。键里带上槽基址和像素格式：lane 重建后基址
  // 会变，色彩编码（范围 / 矩阵 / 子采样）也能在流中途变化，那时旧内容不能当作该帧的结果。
  struct SourceSlot {
    int64_t frame = -1;
    CUdeviceptr target = 0;
    fg::ColorFormat format;
    bool valid = false;
  };
  SourceSlot srcSlots[2];

  // 源面就绪事件（每槽一个）：toSourceSlot 的转换内核排进 stage.stream 后立刻 record；session 的
  // lane 流在每个 run 之前等它，用来取代滤镜每帧的主机整体排空（sync）。事件只在真的转换（缓存
  // 未命中）时重记，命中时上一次记录仍然指向产出当前槽内容的那次转换；提交串行，所以重记永远发生在
  // 上一次等待已经发出之后，不会覆盖"未被消费"的记录。
  CUevent srcReady[2] = {};
  bool srcReadyKnown[2] = {};
};

// ---- device half (vfg_gpu.cpp) ----

// fg::measureScene's kernel: same grid, same bins, same gates, so a cut and a duplicate pair are
// decided exactly like the CPU path decides them.
bool measurePair(Stage& stage, const ImportedFrame& a, const ImportedFrame& b,
                 const fg::ColorFormat& format, fg::SceneMeasure& out, std::string& error);

// yuv (as exported) -> the VFG packed RGBA source surfaces, one call per frame of the pair.
bool toSourceSlot(Stage& stage, const ImportedFrame& frame, int slot, const fg::ColorFormat& format,
                  std::string& error);

// The generated surface -> the new GPU frame's YUV planes.
bool fromDstSlot(Stage& stage, VSFrame* out, int slot, const fg::ColorFormat& format,
                 std::string& error);

}  // namespace gpu
}  // namespace vfg
