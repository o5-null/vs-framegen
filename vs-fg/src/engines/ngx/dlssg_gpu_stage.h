// State shared by the two translation units of vdlssg's GPU-resident path.
//
// dlssg_gpu.cpp owns the device half: CUDA context, stream, timeline, the imported source planes and
// the kernels that convert between the clip's YUV layout and the engine's packed R10G10B10A2. The
// engine's own buffers are created by the session (ngx_session::prepareResident) and appear here only
// as imported pointers and row pitches.
//
// dlssg_gpu_filter.cpp owns the frame half: which frames a pair needs, the cut/duplicate decision, the
// held slots. The declarations below are the interface between the two and are used nowhere else.
#pragma once

#include "common/fg_scene.h"
#include "common/fg_types.h"
#include "engines/ngx/ngx_session.h"
#include "gpu/vsgpu_cu.h"

#include <cuda.h>

#include <cstdint>
#include <mutex>
#include <string>

namespace dlssg {
namespace gpu {

// One plane a kernel can address: the base of its allocation plus the plane's offset, and the row
// pitch and height the export implies (size = stride * height).
struct PlaneRef {
  CUdeviceptr base = 0;
  int pitch = 0;
  int height = 0;
};

// The planes of one exported frame, and what has to be released after the kernels are done.
// 导出平面在导入表里的键（块 id + 平面偏移 + 平面字节数），归还借用时用。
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

struct ImportedFrame {
  PlaneRef plane[3];
  int planes = 0;
  // 导入是「借用」（见 vsgpu_cu.h 的 Imports）：这条流的节点用完、排空之后必须按
  // release[] 归还，否则映射钉住 VS 的池块，下一帧同号 devPtr 会被重复释放。
  ImportKey release[3];
  int releases = 0;
  // 延迟归还期间持有帧引用，防止 VS 在 cuMemFree 之前把池块收回去（同 vfg_gpu.cpp）。
  const VSFrame* held = nullptr;
};

// The five buffers the session shares with CUDA, in the order ngx_session::ResidentBuffer names them.
enum ResidentSlot { kColor0 = 0, kColor1, kMotion0, kMotion1, kOutput, kResidentCount };

struct Stage {
  const VSAPI* vsapi = nullptr;
  VSCore* core = nullptr;
  const VSVULKANAPI* vk = nullptr;
  vdlssg::NgxSession* session = nullptr;

  vsgpu::Cu cu;
  CUcontext ctx = nullptr;
  CUstream stream = nullptr;
  VSGPUTimeline* timeline = nullptr;
  CUexternalSemaphore sem = nullptr;  // exported Vulkan timeline, publishes the planes we write
  uint64_t value = 0;
  // The session's D3D12 fence, imported: we signal the colour/motion buffers are written, and wait
  // before reading the result buffer the queue copied out. Null when the fence could not be shared.
  CUexternalSemaphore fenceSem = nullptr;
  uint64_t fenceValue = 0;  // last value we signalled on it
  CUdevice cuDevice = -1;   // only to release the retained primary context
  vsgpu::Imports imports;
  CUmodule module = nullptr;
  CUfunction yuvToRgb10 = nullptr;
  CUfunction rgb10ToYuv = nullptr;
  CUfunction motionPack = nullptr;
  CUfunction sceneMeasure = nullptr;
  VSGPUMemoryReservation* reservation = nullptr;
  int64_t reservedBytes = 0;
  CUdeviceptr measure = 0;  // VfgGpuMeasure

  // The session's buffers, imported once and written in place.
  CUexternalMemory residentMem[kResidentCount] = {};
  CUdeviceptr resident[kResidentCount] = {};
  int64_t residentBytes[kResidentCount] = {};
  uint32_t colorPitch = 0;   // bytes per row of the colour buffers (both slots)
  uint32_t motionPitch = 0;  // bytes per row of the motion buffers
  uint32_t outputPitch = 0;  // bytes per row of the result buffer

  int width = 0;
  int height = 0;
  int motionWidth = 0;   // the engine's motion texture, i.e. the shared buffer
  int motionHeight = 0;
  int fieldWidth = 0;    // the clip's own motion field, which packMotion resamples from
  int fieldHeight = 0;
  bool hasMotion = false;
  bool log = false;
  std::mutex lock;  // one pair at a time: the engine's textures are per session

  /* 延迟归还（见 dlssg_gpu.cpp 的 finishImports）。每帧三次 streamSynchronize + 拆映射
   * 曾占去 4K 帧墙钟的 ~1.5 ms（导入 0.7 + 释放 0.7；VG 的 GPU 路径已用同样的事件化延迟归还）。
   * 发布走外部时间线信号量，消费方读数前会等这条流，所以主机不必等内核跑完——只要保证映射
   * 活得比内核久：在内核之后记一个事件，查询到已完成再 releaseOne。 */
  struct PendingRelease {
    CUevent event = nullptr;  // 首次入队时创建，之后复用（销毁在 destroyStage）
    ImportKey key[3];
    int count = 0;
    const VSFrame* held = nullptr;  // 归还时一起放掉的帧引用
  };
  static constexpr int kPendingReleases = 6;  // 2 帧的量（源 A、源 B、输出各一笔）
  PendingRelease pending[kPendingReleases];
  int pendingHead = 0;   // 最老的一笔
  int pendingCount = 0;
  int pendingWaits = 0;  // 槽满而真正阻塞的次数（诊断：稳定播放时应长期为 0）
};

// ---- device half (dlssg_gpu.cpp) ----

// Exports and imports every plane of `frame`; host-waits its producers so the memory is visible
// outside the device's own domain. YUV frames only (the resident path has no RGBS branch).
bool importFrame(Stage& stage, const VSFrame* frame, ImportedFrame& out, std::string& error);

// Same for a motion field, which has two float32 planes and no YUV layout to check.
bool importField(Stage& stage, const VSFrame* frame, ImportedFrame& out, std::string& error);

// Records that this filter is done reading `frame`'s planes, at the given timeline value.
void finishFrame(Stage& stage, const VSFrame* frame, const ImportedFrame& imported, uint64_t value);

// 归还该帧的导入借用（排空流后 cuMemFree + cuDestroyExternalMemory）。每个出口都要调用。
void finishImports(Stage& stage, ImportedFrame& frame);

// fg::measureScene's kernel: same grid, bins and gates, so a cut and a duplicate pair are decided
// exactly like the CPU path decides them.
bool measurePair(Stage& stage, const ImportedFrame& a, const ImportedFrame& b,
                 const fg::ColorFormat& format, fg::SceneMeasure& out, std::string& error);

// yuv (as exported) -> the shared R10G10B10A2 buffer the engine reads as this frame's colour.
bool toColorBuffer(Stage& stage, const ImportedFrame& frame, int slot, const fg::ColorFormat& format,
                   std::string& error);

// Two float32 motion planes -> the shared R16G16_FLOAT buffer, nearest-neighbour to the field size.
bool packMotion(Stage& stage, const ImportedFrame& field, int slot, std::string& error);

// The engine's result buffer -> the new GPU frame's YUV planes.
bool fromOutputBuffer(Stage& stage, VSFrame* out, const fg::ColorFormat& format,
                      std::string& error);

// Exports the planes of a frame this filter owns, for the kernels that write them.
bool importOutput(Stage& stage, VSFrame* out, ImportedFrame& planes, std::string& error);

// Device-to-device copy of a frame's planes into a new frame's, for the held slots.
bool copyFrame(Stage& stage, const ImportedFrame& frame, VSFrame* out, std::string& error);

// Signals a value on the stage's stream and publishes it on every plane of `out`.
bool publishOutput(Stage& stage, VSFrame* out, std::string& error);

// Waits on the session's D3D12 fence for a value the queue signalled after copying a result out.
bool waitFence(Stage& stage, uint64_t value, std::string& error);

// Signals the session's fence with the value the queue should wait for before reading buffers.
bool signalFence(Stage& stage, std::string& error);

// Binds the stage's context to this thread; VapourSynth worker threads are not fixed.
bool bindContext(Stage& stage, std::string& error);

// Stream synchronisation, so the host can look at what a kernel wrote (the measure) or so the
// session's queue can start after the conversions into the shared buffers.
bool sync(Stage& stage, std::string& error);

// Re-declares the bytes this stage's imports hold with the core.
void updateReservation(Stage& stage, std::string& error);

}  // namespace gpu
}  // namespace dlssg
