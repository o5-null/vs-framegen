// Shared GPU-resident stage layer.
//
// Every engine that keeps frames on the device between CUDA and VapourSynth's Vulkan GPU frames
// needs the same machinery: a per-filter CUDA context/stream/timeline, a table of borrowed plane
// imports, deferred release of those imports once the kernels finish, a timeline-published output
// frame, and D2D copies for held slots. This layer owns that half; each engine adds only its own
// buffers, kernels and interpolation steps in its own Stage subclass.
#pragma once

#include "common/fg_scene.h"
#include "common/fg_types.h"
#include "gpu/vsgpu_cu.h"

#include <Windows.h>
#include <cuda.h>

#include <cstdint>
#include <mutex>
#include <string>

namespace fg {
namespace gpu {

// One plane a kernel can address: the base of its allocation plus the plane's offset, and the row
// pitch and height the export implies (size = stride * height).
struct PlaneRef {
  CUdeviceptr base = 0;
  int pitch = 0;
  int height = 0;
};

// 导出平面在导入表里的键（块 id + 平面偏移 + 平面字节数）。
struct ImportKey {
  uint64_t memoryId = 0;
  uint64_t offset = 0;
  uint64_t size = 0;
  bool operator==(const ImportKey& o) const {
    return memoryId == o.memoryId && offset == o.offset && size == o.size;
  }
};

inline ImportKey borrowKey(const VSVulkanExportedMemory& e) {
  return ImportKey{e.memoryId, uint64_t(e.offset), uint64_t(e.size)};
}

// The planes of one exported frame, and what has to be released after the kernels are done.
// 导入是「借用」（见 vsgpu_cu.h 的 Imports）：这条流的节点用完、排空之后必须按 release[]
// 归还，否则映射钉住 VS 的池块，下一帧同号 devPtr 会被重复释放。
struct ImportedFrame {
  PlaneRef plane[3];
  int planes = 0;
  ImportKey release[3];
  int releases = 0;
  // 归还被推迟到内核完成（见 finishImports），所以借用期间要持一份帧引用，让 VS 在 cuMemFree
  // 之前收不回池块。
  const VSFrame* held = nullptr;
};

// cuEvent 系列只在延迟归还和源面就绪事件里用到。共用层 vsgpu::Cu 被多个插件共用，为了这一处
// 去拓宽它等于把风险摊到别的插件，所以在本地按需取一次（stage.cu.lib 就是 nvcuda.dll 的模块句柄）。
struct CuEvents {
  CUresult(CUDAAPI* create)(CUevent*, unsigned) = nullptr;
  CUresult(CUDAAPI* record)(CUevent, CUstream) = nullptr;
  CUresult(CUDAAPI* query)(CUevent) = nullptr;
  CUresult(CUDAAPI* synchronize)(CUevent) = nullptr;
  CUresult(CUDAAPI* destroy)(CUevent) = nullptr;
  CUresult(CUDAAPI* waitEvent)(CUstream, CUevent, unsigned) = nullptr;
  bool ok() const { return create && record && query && synchronize && destroy; }
};

const CuEvents& cuEvents(HMODULE lib);

// 延迟归还（见 finishImports）。每帧 streamSynchronize + 拆映射曾占去 4K 帧墙钟的 ~1.5 ms。
// 发布走外部时间线信号量，消费方读数前会等这条流，所以主机不必等内核跑完——只要保证映射活得
// 比内核久：在内核之后记一个事件，查询到已完成再 releaseOne；槽满时才同步最老的一笔。
struct PendingRelease {
  CUevent event = nullptr;  // 首次入队时创建，之后复用（销毁在 destroyStage）
  ImportKey key[3];
  int count = 0;
  const VSFrame* held = nullptr;  // 归还时一起放掉的帧引用
};

// Fields every GPU-resident stage shares. Engine stages derive from this and add their own buffers,
// kernels and session pointers.
struct StageBase {
  const VSAPI* vsapi = nullptr;
  VSCore* core = nullptr;
  const VSVULKANAPI* vk = nullptr;

  vsgpu::Cu cu;
  CUcontext ctx = nullptr;
  CUstream stream = nullptr;
  VSGPUTimeline* timeline = nullptr;
  CUexternalSemaphore sem = nullptr;  // exported Vulkan timeline, publishes the planes we write
  uint64_t value = 0;
  vsgpu::Imports imports;
  VSGPUMemoryReservation* reservation = nullptr;
  int64_t reservedBytes = 0;
  CUdeviceptr measure = 0;  // VfgGpuMeasure

  int width = 0;
  int height = 0;
  bool log = false;
  std::mutex lock;  // one pair at a time: the engine's surfaces are per session

  static constexpr int kPendingReleases = 6;  // 2 帧的量（源 A、源 B、输出各一笔）
  PendingRelease pending[kPendingReleases];
  int pendingHead = 0;   // 最老的一笔
  int pendingCount = 0;
  int pendingWaits = 0;  // 槽满而真正阻塞的次数（诊断：稳定播放时应长期为 0）
};

// Binds the stage's context to this thread; VapourSynth worker threads are not fixed.
bool bindContext(StageBase& stage, std::string& error);

// Stream synchronisation, so the host can look at what a kernel wrote (the measure) or so the
// session's queue can start after the conversions into the shared buffers.
bool sync(StageBase& stage, std::string& error);

// Re-declares the bytes this stage's imports hold with the core (Windows charges a shared allocation
// a second time for every device that opens it).
void updateReservation(StageBase& stage, std::string& error);

// 归还一帧的导入借用（与 importFrame/importOutput 成对）。事件 API 不可用时退回同步归还。
void finishImports(StageBase& stage, ImportedFrame& frame);

// Records that this filter is done reading `frame`'s planes, at the given timeline value.
void finishFrame(StageBase& stage, const VSFrame* frame, const ImportedFrame& imported,
                 uint64_t value);

// Exports and imports every plane of `frame`; host-waits its producers so the memory is visible
// outside the device's own domain. YUV frames only (the resident path has no RGBS branch).
bool importFrame(StageBase& stage, const VSFrame* frame, ImportedFrame& out, std::string& error);

// Generic plane import shared by importFrame and engine-specific fields (motion): imports up to
// `maxPlanes` planes, requires at least that many, and uses `labels` in error messages.
bool importPlanes(StageBase& stage, const VSFrame* frame, int maxPlanes, const char* waitLabel,
                  const char* shapeError, const char* exportLabel, ImportedFrame& out,
                  std::string& error);

// Exports the planes of a frame this filter owns, for the kernels that write them.
bool importOutput(StageBase& stage, VSFrame* out, ImportedFrame& planes, std::string& error);

// Device-to-device copy of a frame's planes into a new frame's, for the held slots.
bool copyFrame(StageBase& stage, const ImportedFrame& frame, VSFrame* out, std::string& error);

// Signals a value on the stage's stream and publishes it on every plane of `out`.
bool publishOutput(StageBase& stage, VSFrame* out, std::string& error);

// ---- shared kernels (engines/vfg/yuv_kernels.cu -> vsgpu_kernels.cubin) ----------------------

// YUV planes -> packed RGBA surface at `target` (RGBA8 when eightBit, else R10G10B10A2).
bool convertYuvToRgba(StageBase& stage, CUfunction kernel, const ImportedFrame& frame,
                      const fg::ColorFormat& format, CUdeviceptr target, bool eightBit,
                      std::string& error);

// Packed RGBA surface at `source` -> the planes of an imported output frame (rgba_to_yuv).
bool convertRgbaToYuv(StageBase& stage, CUfunction kernel, CUdeviceptr source,
                      const ImportedFrame& planes, const fg::ColorFormat& format, bool eightBit,
                      std::string& error);

// Scene cut/duplicate measurement of a YUV pair on the GPU (scene_measure + small readback).
bool measurePair(StageBase& stage, CUfunction sceneMeasure, const ImportedFrame& a,
                 const ImportedFrame& b, const fg::ColorFormat& format, fg::SceneMeasure& out,
                 std::string& error);

// ---- lifetime helpers -------------------------------------------------------------------------
// Creation helpers shared by engine createStage implementations.
bool createTimelineSemaphore(StageBase& stage, std::string& error);
bool createMeasureBuffer(StageBase& stage, std::string& error);
bool reserveStageMemory(StageBase& stage, std::string& error);

// Teardown, split so engines can release their own objects between the two:
// beginDestroy binds the context, drains the stream and completes the pending releases;
// destroyStageBase clears the imports, releases the reservation, and destroys the common CUDA/Vulkan
// objects. Neither deletes the stage.
void beginDestroy(StageBase& stage);
void destroyStageBase(StageBase& stage);

}  // namespace gpu
}  // namespace fg
