// State shared by the two translation units of the GPU-resident path.
//
// vfg_gpu.cpp owns the device half: CUDA context, stream, timeline, the imported source planes, the
// measure kernel, the two conversions into and out of the VFG surfaces. vfg_gpu_filter.cpp owns the
// frame half: which frames a pair needs, the cut/duplicate decision, the held frames. The declarations
// below are the interface between them and are not used anywhere else.
#pragma once

#include "fg_scene.h"
#include "fg_types.h"
#include "vfg_gpu.h"
#include "vfg_session.h"
#include "vsgpu_cu.h"

#include <cuda.h>

#include <cstdint>
#include <mutex>
#include <string>

namespace vfg {
namespace gpu {

// One plane a kernel can address: the base of its allocation plus the plane's offset (a handle covers
// the whole allocation; planes live at e.offset inside it), and the row pitch and height the export
// implies. The pitch is derived the way the export defines it: size = stride * height.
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

// The three planes of one exported frame, and what has to be released after the kernels are done.
// 导入是「借用」：这条流的节点用完、排空之后必须按 release[] 的键归还（见 finishImports），
// 否则映射一直钉住 VS 的池块，且下一帧撞上同号 devPtr 会重复释放。
struct ImportedFrame {
  PlaneRef plane[3];
  int planes = 0;
  ImportKey release[3];
  int releases = 0;
};

struct Stage {
  const VSAPI* vsapi = nullptr;
  VSCore* core = nullptr;
  const VSVULKANAPI* vk = nullptr;
  VfgSession* session = nullptr;

  vsgpu::Cu cu;
  CUcontext ctx = nullptr;
  CUstream stream = nullptr;
  VSGPUTimeline* timeline = nullptr;
  CUexternalSemaphore sem = nullptr;  // 导出后的时间线信号量，用来发布本滤镜写出的平面
  uint64_t value = 0;
  vsgpu::Imports imports;
  vsgpu::Kernels kernels;
  VSGPUMemoryReservation* reservation = nullptr;
  int64_t reservedBytes = 0;
  CUdeviceptr measure = 0;  // VfgGpuMeasure

  int width = 0;
  int height = 0;
  bool eightBit = false;
  bool log = false;
  std::mutex lock;  // 会话只有两张源面和八个输出面，同一时刻只能有一对在用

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
};

// ---- device half (vfg_gpu.cpp) ----

// Exports and imports every plane of `frame`, and host-waits the frame's producers so the memory is
// visible outside the device's own domain (the part a producer-pair wait does not give).
bool importFrame(Stage& stage, const VSFrame* frame, ImportedFrame& out, std::string& error);

// 归还该帧的导入借用（排空流后 cuMemFree + cuDestroyExternalMemory）。每个出口都要调用。
void finishImports(Stage& stage, ImportedFrame& frame);

// Records that this filter is done reading `frame`'s planes, on the given timeline value, and lets
// the imports go once the cache is full. Called after the value's signal is already in flight.
void finishFrame(Stage& stage, const VSFrame* frame, const ImportedFrame& imported, uint64_t value);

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

// Device-to-device copy of a frame's planes into a new frame's, for the held slots (a cut, a
// duplicate pair, the tail): the source frame was handed to the foreign side, so its planes cannot be
// shared into an output frame.
bool copyFrame(Stage& stage, const ImportedFrame& frame, VSFrame* out, std::string& error);

// Exports the planes of a frame this filter owns, for the kernels that write them.
bool importOutput(Stage& stage, VSFrame* out, ImportedFrame& planes, std::string& error);

// Signals a value on the stage's stream and publishes it on every plane of `out`, so the core may
// take the planes back and start reading them. Must be called once per returned frame.
bool publishOutput(Stage& stage, VSFrame* out, std::string& error);

// Binds the stage's context to this thread. VapourSynth worker threads are not fixed, and the VFG
// session pushes and pops its own context around a device evaluation.
bool bindContext(Stage& stage, std::string& error);

// Stream synchronisation, so the host can look at what a kernel wrote (the measure) or the session's
// own stream can start after the conversions into its surfaces.
bool sync(Stage& stage, std::string& error);

// Re-declares the bytes this stage's imports hold with the core (Windows charges a shared allocation
// a second time for every device that opens it).
void updateReservation(Stage& stage, std::string& error);

}  // namespace gpu
}  // namespace vfg
