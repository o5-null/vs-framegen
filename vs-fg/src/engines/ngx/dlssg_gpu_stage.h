// State shared by the two translation units of vdlssg's GPU-resident path.
//
// The shared GPU-resident machinery (context/stream/timeline, plane imports, deferred release,
// output publication) lives in gpu/gpu_stage.h. This header adds what is specific to the NGX/D3D12
// engine: the five session buffers imported once, the pack/convert kernels, and the D3D12 fence the
// session's queue signals after copying a result out.
//
// dlssg_gpu.cpp owns the device half. dlssg_gpu_filter.cpp owns the frame half: which frames a pair
// needs, the cut/duplicate decision, the held slots. The declarations below are the interface
// between the two and are used nowhere else.
#pragma once

#include "common/fg_scene.h"
#include "common/fg_types.h"
#include "engines/ngx/ngx_session.h"
#include "gpu/gpu_stage.h"

#include <cuda.h>

#include <cstdint>
#include <mutex>
#include <string>

namespace dlssg {
namespace gpu {

using fg::gpu::bindContext;
using fg::gpu::copyFrame;
using fg::gpu::finishFrame;
using fg::gpu::finishImports;
using fg::gpu::importFrame;
using fg::gpu::importOutput;
using fg::gpu::importPlanes;
using fg::gpu::ImportedFrame;
using fg::gpu::ImportKey;
using fg::gpu::PlaneRef;
using fg::gpu::publishOutput;
using fg::gpu::StageBase;
using fg::gpu::sync;
using fg::gpu::updateReservation;

// The five buffers the session shares with CUDA, in the order ngx_session::ResidentBuffer names them.
enum ResidentSlot { kColor0 = 0, kColor1, kMotion0, kMotion1, kOutput, kResidentCount };

struct Stage : StageBase {
  vdlssg::NgxSession* session = nullptr;

  // The session's D3D12 fence, imported: we signal the colour/motion buffers are written, and wait
  // before reading the result buffer the queue copied out. Null when the fence could not be shared.
  CUexternalSemaphore fenceSem = nullptr;
  uint64_t fenceValue = 0;  // last value nextFenceValue allocated on it (CUDA or queue signals it)
  CUdevice cuDevice = -1;   // only to release the retained primary context
  CUmodule module = nullptr;
  CUfunction yuvToRgb10 = nullptr;
  CUfunction rgb10ToYuv = nullptr;
  CUfunction motionPack = nullptr;
  CUfunction sceneMeasure = nullptr;

  // The session's buffers, imported once and written in place.
  CUexternalMemory residentMem[kResidentCount] = {};
  CUdeviceptr resident[kResidentCount] = {};
  int64_t residentBytes[kResidentCount] = {};
  uint32_t colorPitch = 0;   // bytes per row of the colour buffers (both slots)
  uint32_t motionPitch = 0;  // bytes per row of the motion buffers
  uint32_t outputPitch = 0;  // bytes per row of the result buffer

  int motionWidth = 0;   // the engine's motion texture, i.e. the shared buffer
  int motionHeight = 0;
  int fieldWidth = 0;    // the clip's own motion field, which packMotion resamples from
  int fieldHeight = 0;
  bool hasMotion = false;

  // Batch continuity of the NGX provider across frame requests (XeMfg and the DLSS-G runtimes).
  // The provider pairs a new batch's current frame with the previous batch's current frame, so a
  // request that continues the previous pair (next multiFrameIndex of the same pair, or index 1 of
  // the pair whose prev is the last batch's cur) needs neither a seed pass nor a full re-batch. A
  // hold, a cut or an out-of-order request clears this state and the next pair seeds again.
  bool chainValid = false;
  int64_t chainPairA = -1;  // source index of the pair's prev frame
  int64_t chainPairB = -1;  // source index of the pair's cur frame
  uint32_t chainPos = 0;    // multiFrameIndex the provider has produced up to
  uint32_t chainCount = 0;  // multiFrameCount of that batch

  // Per-pair device measurement cache. Every slot of a pair measures the same two source frames,
  // so the measurement is taken once per pair and reused across its slots (the CPU path's
  // SceneMeasureCache does the same). Keyed by the pair and the colour format it was taken under.
  bool measureValid = false;
  int64_t measurePairA = -1;
  int64_t measurePairB = -1;
  fg::ColorFormat measureFormat;
  fg::SceneMeasure measure;

  // Async pass2 (XeMfg without suppression reporting): the D3D12 evaluation is submitted without a
  // host wait and the ring slots alternate so one pass records while the previous one runs on the
  // GPU. readDoneFence is the CUDA fence value signalled after the readback kernel of the previous
  // frame; the next continuation's queue waits for it before reusing the shared output buffer.
  uint64_t readDoneFence = 0;
  uint32_t pass2Toggle = 0;
};

// ---- device half (dlssg_gpu.cpp) ----

// Same as importFrame for a motion field, which has two float32 planes and no YUV layout to check.
bool importField(Stage& stage, const VSFrame* frame, ImportedFrame& out, std::string& error);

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

// Allocates the next strictly increasing value on the session's fence. Both APIs signal on this
// one fence, so every value the filter hands out (CUDA signals and the queue's copy-out signals)
// must come from here instead of being derived from a pass's own counter.
uint64_t nextFenceValue(Stage& stage);

// Waits on the session's D3D12 fence for a value the queue signalled after copying a result out.
bool waitFence(Stage& stage, uint64_t value, std::string& error);

// Signals the session's fence with `value` (from nextFenceValue); the queue waits for it before
// reading the buffers. No-op without a shared fence.
bool signalFence(Stage& stage, uint64_t value, std::string& error);

}  // namespace gpu
}  // namespace dlssg
