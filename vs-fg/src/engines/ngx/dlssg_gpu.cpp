// The device half of vdlssg's GPU-resident path.
//
// The DLSS-G session owns a D3D12 device; the clip's frames live on a Vulkan device; CUDA is the
// only API that can hold both at once, so this file is the bridge: the session creates five
// D3D12 buffers (two colour, two motion, one result) on shared heaps, CUDA opens them as external
// memory, and the kernels convert between the clip's YUV planes and the packed layouts the engine
// reads and writes.
//
// Only the engine's textures are copied: the shared buffers are written in place by the kernels,
// and the D3D12 queue copies them into the session's textures (see ngx_session::residentRun).

#include "engines/ngx/dlssg_gpu.h"
#include "common/fg_log.h"

#include "engines/ngx/dlssg_gpu_stage.h"

#include "common/fg_filter.h"
#include "gpu/vfg_measure.h"
#include "common/yuv.h"

#include <Windows.h>
#include <d3d12.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <utility>

namespace dlssg {
namespace gpu {

namespace {

constexpr int kStep = 4;       // source pixels between two samples, like fg::measureScene
constexpr int kBins = 9;
constexpr double kPi = 3.14159265358979323846;
constexpr double kMinMag = 0.02;
constexpr double kMinCoverage = 0.05;

int subShift(int subsample) { return subsample >= 2 ? 1 : 0; }

std::string cudaError(const vsgpu::Cu& cu, CUresult rc) { return cu.err(rc); }

// ---- 延迟归还（本文件私有） --------------------------------------------------------------
//
// 同 vfg_gpu.cpp：内核之后记一个事件，等事件完成再 cuMemFree；槽满时才同步最老的一笔。
// 发布走外部时间线信号量，消费方读数前会等这条流，所以主机不必等本帧内核跑完。
struct CuEvents {
  CUresult(CUDAAPI* create)(CUevent*, unsigned) = nullptr;
  CUresult(CUDAAPI* record)(CUevent, CUstream) = nullptr;
  CUresult(CUDAAPI* query)(CUevent) = nullptr;
  CUresult(CUDAAPI* synchronize)(CUevent) = nullptr;
  CUresult(CUDAAPI* destroy)(CUevent) = nullptr;
  bool ok() const { return create && record && query && synchronize && destroy; }
};

const CuEvents& cuEvents(HMODULE lib) {
  static const CuEvents table = [lib]() {
    CuEvents t;
    if (!lib) return t;
    auto get = [lib](const char* name) {
      return reinterpret_cast<void*>(GetProcAddress(lib, name));
    };
    t.create = reinterpret_cast<decltype(t.create)>(get("cuEventCreate"));
    t.record = reinterpret_cast<decltype(t.record)>(get("cuEventRecord"));
    t.query = reinterpret_cast<decltype(t.query)>(get("cuEventQuery"));
    t.synchronize = reinterpret_cast<decltype(t.synchronize)>(get("cuEventSynchronize"));
    t.destroy = reinterpret_cast<decltype(t.destroy)>(get("cuEventDestroy_v2"));
    if (!t.destroy) t.destroy = reinterpret_cast<decltype(t.destroy)>(get("cuEventDestroy"));
    return t;
  }();
  return table;
}

void releasePending(Stage& stage) {
  Stage::PendingRelease& p = stage.pending[stage.pendingHead];
  for (int i = 0; i < p.count; ++i) {
    const ImportKey& k = p.key[i];
    stage.imports.releaseOne(stage.cu, k.memoryId, k.offset, k.size);
  }
  p.count = 0;
  if (p.held) {
    if (stage.vsapi && stage.vsapi->freeFrame) stage.vsapi->freeFrame(p.held);
    p.held = nullptr;
  }
  stage.pendingHead = (stage.pendingHead + 1) % Stage::kPendingReleases;
  --stage.pendingCount;
}

void drainCompleted(Stage& stage) {
  const CuEvents& ev = cuEvents(stage.cu.lib);
  if (!ev.ok()) return;
  while (stage.pendingCount > 0) {
    Stage::PendingRelease& p = stage.pending[stage.pendingHead];
    if (!p.event) break;
    const CUresult rc = ev.query(p.event);
    if (rc == CUDA_SUCCESS) {
      releasePending(stage);
      continue;
    }
    if (rc == CUDA_ERROR_NOT_READY) return;
    if (ev.synchronize(p.event) != CUDA_SUCCESS) return;
    releasePending(stage);
  }
}

bool deferRelease(Stage& stage, const ImportKey* keys, int count, const VSFrame* held) {
  const CuEvents& ev = cuEvents(stage.cu.lib);
  if (!ev.ok()) return false;
  drainCompleted(stage);
  if (stage.pendingCount == Stage::kPendingReleases) {
    Stage::PendingRelease& oldest = stage.pending[stage.pendingHead];
    if (!oldest.event || ev.synchronize(oldest.event) != CUDA_SUCCESS) return false;
    ++stage.pendingWaits;
    releasePending(stage);
  }
  const int index = (stage.pendingHead + stage.pendingCount) % Stage::kPendingReleases;
  Stage::PendingRelease& slot = stage.pending[index];
  if (!slot.event && ev.create(&slot.event, CU_EVENT_DISABLE_TIMING) != CUDA_SUCCESS) {
    slot.event = nullptr;
    return false;
  }
  if (ev.record(slot.event, stage.stream) != CUDA_SUCCESS) return false;
  const int n = count < 3 ? count : 3;
  for (int i = 0; i < n; ++i) slot.key[i] = keys[i];
  slot.count = n;
  slot.held = held;
  ++stage.pendingCount;
  return true;
}

void drainAllPending(Stage& stage) {
  while (stage.pendingCount > 0) releasePending(stage);
}

void destroyPendingEvents(Stage& stage) {
  const CuEvents& ev = cuEvents(stage.cu.lib);
  if (!ev.ok() || !ev.destroy) return;
  for (int i = 0; i < Stage::kPendingReleases; ++i) {
    if (stage.pending[i].event) ev.destroy(stage.pending[i].event);
    stage.pending[i].event = nullptr;
  }
}

}  // namespace

bool bindContext(Stage& stage, std::string& error) {
  if (stage.cu.ctxSetCurrent(stage.ctx) != CUDA_SUCCESS) {
    error = "cuCtxSetCurrent failed";
    return false;
  }
  return true;
}

bool sync(Stage& stage, std::string& error) {
  if (stage.cu.streamSynchronize(stage.stream) != CUDA_SUCCESS) {
    error = "cuStreamSynchronize failed";
    return false;
  }
  return true;
}

void updateReservation(Stage& stage, std::string& error) {
  (void)error;
#if VS_GPU_IMPORT_CHARGED_AGAIN
  const int64_t bytes = stage.imports.totalBytes();
  if (bytes == stage.reservedBytes) return;
  if (!stage.reservation) return;
  stage.vk->updateGPUMemoryReservation(stage.reservation, bytes);
  stage.reservedBytes = bytes;
#else
  (void)stage;
#endif
}

bool signalFence(Stage& stage, std::string& error) {
  if (!stage.fenceSem) return true;
  ++stage.fenceValue;
  CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS sp{};
  sp.params.fence.value = stage.fenceValue;
  sp.flags = 0;
  CUexternalSemaphore list[1] = {stage.fenceSem};
  const CUresult rc = stage.cu.signalExternalSemaphoresAsync(list, &sp, 1, stage.stream);
  if (rc != CUDA_SUCCESS) {
    error = "cuSignalExternalSemaphoresAsync(D3D12 fence): " + cudaError(stage.cu, rc);
    return false;
  }
  return true;
}

bool waitFence(Stage& stage, uint64_t value, std::string& error) {
  if (!stage.fenceSem || value == 0) return true;
  CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS wp{};
  wp.params.fence.value = value;
  wp.flags = 0;
  CUexternalSemaphore list[1] = {stage.fenceSem};
  const CUresult rc = stage.cu.waitExternalSemaphoresAsync(list, &wp, 1, stage.stream);
  if (rc != CUDA_SUCCESS) {
    error = "cuWaitExternalSemaphoresAsync(D3D12 fence): " + cudaError(stage.cu, rc);
    return false;
  }
  return true;
}

// ---- can the device path run this clip -------------------------------------------------------

// The bridge's own limits, which the hardware checks cannot see: the colour kernels read planar YUV
// and write display-referred RGB, so an HDR transfer or super resolution has no path here, and a
// fitted camera needs the motion field on the host, which a resident clip never provides.
static bool devicePathBlocker(const fg::Config& config, std::string& error) {
  if (config.srWidth != 0) {
    error = "the GPU-resident path does not run with super resolution (sr); drop sr, or resident=1";
    return false;
  }
  if (config.camera >= 2) {
    error = "the GPU-resident path does not run with camera=2 or 3 (the field never reaches the "
            "host, so the affine fit cannot run); use camera=0 or 1, or resident=1";
    return false;
  }
  if (config.format.transfer == 16 || config.format.transfer == 18 || config.format.dolbyVision) {
    error = "the GPU-resident path does not run on HDR transfers (PQ/HLG): its kernels write "
            "display-referred RGB; use resident=1";
    return false;
  }
  return true;
}

bool canUse(const VSAPI* vsapi, VSCore* core, VSNode* node, const fg::Config& config,
            int resident, std::string& error, bool& gpuInput) {
  const fg::ColorFormat& format = config.format;
  gpuInput = false;
  const int api = vsapi->getAPIVersion();
  const bool apiOk = api >= VS_MAKE_VERSION(4, 3);
  if (apiOk) gpuInput = vsapi->getNodeResidency(node) == nrGPU;

  bool exportable = false;
  if (apiOk && gpuInput) {
    const VSVULKANAPI* vk = vsapi->getVulkanAPI();
    if (vk) {
      VSVulkanCoreInfo info{};
      char msg[512] = {};
      if (!vk->getVulkanCoreInfo(core, &info, msg, sizeof msg)) {
        exportable = info.exportHandleType != 0 && info.semaphoreExportHandleType != 0;
      }
    }
  }

  const bool yuv = format.space == fg::ColorSpace::Yuv;
  if (resident == 1) {
    if (gpuInput) {
      error =
          "resident=1 asks for the CPU path, but this clip's frames are GPU resident (the clip was "
          "built on a GPU output): their planes cannot be read from the host, so no CPU path "
          "exists. Drop resident, or put std.GPUDownload() after this filter";
      return false;
    }
    return false;
  }
  if (resident == 2) {
    if (!apiOk) {
      error = "resident=2 needs VapourSynth API 4.3 (Vulkan GPU frames), and this core reports " +
              std::to_string(api >> 16) + "." + std::to_string(api & 0xffff);
      return false;
    }
    if (!gpuInput) {
      error =
          "resident=2 needs a GPU resident clip: put std.SetFrameProp(clip, \"_Matrix\", "
          "int=1) after a GPU-producing filter, or feed it a clip that already returns GPU frames";
      return false;
    }
    if (!yuv) {
      error = "resident=2 keeps frames on the device, which only the planar YUV path does; RGBS "
              "input still needs the CPU path (drop resident)";
      return false;
    }
    if (!exportable) {
      error = "resident=2 needs a Vulkan device that can export memory and timeline semaphores to "
              "CUDA, and this one cannot";
      return false;
    }
    if (!devicePathBlocker(config, error)) return false;
    return true;
  }

  // resident=0, auto: follow the clip. A GPU clip has to take the GPU path; it is not a preference.
  if (gpuInput && !yuv) {
    error = "this clip's frames are GPU resident but not planar YUV, and RGBS only has a CPU path; "
            "put std.GPUDownload() after FrameGen, or convert before it";
    return false;
  }
  if (gpuInput && !exportable) {
    error = "this clip's frames are GPU resident, and the Vulkan device cannot export memory or "
            "timeline semaphores to CUDA, so the interpolation cannot read them; add "
            "std.GPUDownload() after FrameGen";
    return false;
  }
  if (gpuInput && exportable && yuv && !devicePathBlocker(config, error)) return false;
  return gpuInput && exportable && yuv;
}

// ---- stage lifetime ---------------------------------------------------------------------------

Stage* createStage(FilterData* data, VSCore* core, std::string& error) {
  if (!data->session) {
    error = "no frame generator session";
    return nullptr;
  }
  auto stage = std::make_unique<Stage>();
  stage->vsapi = data->vsapi;
  stage->core = core;
  stage->vk = data->vsapi->getVulkanAPI();
  // FilterData::session 的类型由当前 build 的 profile 决定（FG_SESSION_CLASS）。
  stage->session = static_cast<vdlssg::NgxSession*>(data->session);
  stage->width = data->vi.width;
  stage->height = data->vi.height;
  stage->fieldWidth = data->mvWidth;
  stage->fieldHeight = data->mvHeight;
  stage->hasMotion = data->mvNode != nullptr;
  stage->log = data->log;
  if (!stage->vk) {
    error = "the core has no Vulkan API";
    return nullptr;
  }
  if (!stage->cu.load()) {
    error = "nvcuda.dll is not loadable";
    return nullptr;
  }
  if (stage->cu.init(0) != CUDA_SUCCESS) {
    error = "cuInit failed";
    return nullptr;
  }

  // The clip's planes live on the Vulkan device, so the CUDA context has to be that device's. The
  // DLSS-G session is D3D12 only and holds no CUDA context, so the primary one is retained here.
  VSVulkanCoreInfo info{};
  {
    char msg[512] = {};
    if (stage->vk->getVulkanCoreInfo(core, &info, msg, sizeof msg)) {
      error = std::string("getVulkanCoreInfo: ") + (msg[0] ? msg : "failed");
      return nullptr;
    }
  }
  int count = 0;
  if (stage->cu.deviceGetCount(&count) != CUDA_SUCCESS || count <= 0) {
    error = "no CUDA device";
    return nullptr;
  }
  // The session's shared buffers live on its D3D12 adapter, so the CUDA device has to be that one;
  // only then can the clip's Vulkan device be checked against it. Two cards in one machine make
  // "the CUDA device" ambiguous, and the wrong pick shows up as CUDA_ERROR_INVALID_VALUE on import.
  const LUID luid = stage->session->device()->GetAdapterLuid();
  CUdevice chosen = -1;
  for (int i = 0; i < count; ++i) {
    CUdevice dev = 0;
    char bytes[8] = {};
    unsigned nodeMask = 0;
    if (stage->cu.deviceGet(&dev, i) != CUDA_SUCCESS) continue;
    if (stage->cu.deviceGetLuid(bytes, &nodeMask, dev) != CUDA_SUCCESS) continue;
    // The node mask names the MIG instance inside the card; on a whole device it is 1. The LUID
    // alone decides which card, which is all the import needs.
    if (nodeMask == 0) continue;
    if (std::memcmp(bytes, &luid, sizeof(LUID)) == 0) {
      chosen = dev;
      break;
    }
  }
  if (chosen < 0) {
    if (getenv("DLSSG_RESIDENT_DEBUG")) {
      FGLOG_I("vdlssg", "resident LUID: high=%08lx low=%08lx", (unsigned long)luid.HighPart,
              (unsigned long)luid.LowPart);
      for (int i = 0; i < count; ++i) {
        CUdevice dev = 0;
        char bytes[8] = {};
        unsigned nodeMask = 0;
        if (stage->cu.deviceGet(&dev, i) != CUDA_SUCCESS) continue;
        if (stage->cu.deviceGetLuid(bytes, &nodeMask, dev) != CUDA_SUCCESS) continue;
        unsigned long long v = 0;
        std::memcpy(&v, bytes, 8);
        FGLOG_I("vdlssg", "cuda device: index=%d luid=%016llx node=%u", i, v, nodeMask);
      }
    }
    error = "no CUDA device is behind the frame generator's D3D12 adapter; the resident path needs "
            "CUDA on that card";
    return nullptr;
  }
  // The clip is imported through Vulkan, so its device has to be the same card. A mismatch here is
  // a gpu= pointing at the other GPU, or a clip built on it.
  CUuuid uuid{};
  if (stage->cu.deviceGetUuid(&uuid, chosen) != CUDA_SUCCESS ||
      std::memcmp(uuid.bytes, info.deviceUUID, 16) != 0) {
    error = "the clip's Vulkan device and the frame generator's D3D12 device are different GPUs; "
            "set gpu= to the CUDA index of the frame generator's card, or build the clip on that "
            "card";
    return nullptr;
  }
  if (stage->cu.primaryCtxRetain(&stage->ctx, chosen) != CUDA_SUCCESS || !stage->ctx) {
    error = "cuDevicePrimaryCtxRetain failed";
    return nullptr;
  }
  stage->cuDevice = chosen;
  if (!bindContext(*stage, error)) return nullptr;

  // Everything above only borrowed what the session already owns. From here on the stage owns CUDA
  // objects, so every failure goes through destroyStage: a unique_ptr alone would leak them.
  auto fail = [&](std::string message) -> Stage* {
    error = std::move(message);
    destroyStage(stage.release(), core);
    return nullptr;
  };

  if (stage->cu.streamCreate(&stage->stream, CU_STREAM_NON_BLOCKING) != CUDA_SUCCESS)
    return fail("cuStreamCreate failed");

  char msg[512] = {};
  stage->timeline = stage->vk->createGPUTimeline(core, msg, sizeof msg);
  if (!stage->timeline) return fail(msg[0] ? msg : "createGPUTimeline failed");
  VSVulkanExportedSemaphore exp{};
  if (stage->vk->exportGPUSemaphore(core, stage->vk->getGPUTimelineSemaphore(stage->timeline), &exp,
                                    msg, sizeof msg))
    return fail(msg[0] ? msg : "exportGPUSemaphore(timeline) failed");
  CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC shd{};
  shd.type = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_WIN32;
  shd.handle.win32.handle = reinterpret_cast<void*>(exp.handle);
  CUresult rc = stage->cu.importExternalSemaphore(&stage->sem, &shd);
  CloseHandle(reinterpret_cast<HANDLE>(exp.handle));
  if (rc != CUDA_SUCCESS) return fail("import timeline semaphore: " + cudaError(stage->cu, rc));

  // The session's shared buffers: created now (they exist as long as the session does) and opened
  // once here, not per frame.
  vdlssg::NgxSession::ResidentLayout layout{};
  if (!stage->session->prepareResident(layout, error)) return fail(error);
  stage->colorPitch = layout.pitch[kColor0];
  stage->motionPitch = layout.pitch[kMotion0];
  stage->outputPitch = layout.pitch[kOutput];
  for (int i = 0; i < kResidentCount; ++i) {
    if (!layout.buffers[i] || layout.bytes[i] == 0)
      return fail("the session's resident buffer " + std::to_string(i) + " is empty");
    CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd{};
    hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE;
    hd.handle.win32.handle = layout.buffers[i];
    hd.size = layout.bytes[i];  // a D3D12 resource handle needs the allocation size here
    hd.flags = CUDA_EXTERNAL_MEMORY_DEDICATED;  // the resource owns the whole allocation
    rc = stage->cu.importExternalMemory(&stage->residentMem[i], &hd);
    if (rc != CUDA_SUCCESS) return fail("import resident buffer: " + cudaError(stage->cu, rc));
    CUDA_EXTERNAL_MEMORY_BUFFER_DESC bd{};
    bd.offset = 0;
    bd.size = layout.bytes[i];
    rc = stage->cu.externalMemoryGetMappedBuffer(&stage->resident[i], stage->residentMem[i], &bd);
    if (rc != CUDA_SUCCESS)
      return fail("map resident buffer: " + cudaError(stage->cu, rc) +
                  " (the import succeeded, so this driver cannot map a D3D12 allocation for "
                  "CUDA; the GPU-resident path needs a driver with working CUDA/D3D interop)");
    stage->residentBytes[i] = int64_t(layout.bytes[i]);
  }
  if (layout.fence) {
    CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC fhd{};
    fhd.type = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE;
    fhd.handle.win32.handle = layout.fence;
    rc = stage->cu.importExternalSemaphore(&stage->fenceSem, &fhd);
    if (rc != CUDA_SUCCESS) {
      // Not fatal: a stage without the fence host-synchronises before every pass, which is slower
      // but still correct. The order between CUDA and the queue then comes from the CPU waits.
      stage->fenceSem = nullptr;
      if (stage->log)
        stage->vsapi->logMessage(mtWarning,
                                 "dlssg: the session's fence is not shareable with CUDA; the "
                                 "resident path falls back to host synchronisation",
                                 core);
    }
  }

  const std::wstring cubin = fgModuleDirectory() + L"\\dlssg_kernels.cubin";
  if (stage->cu.moduleLoad(&stage->module, vsgpu::toUtf8(cubin).c_str()) != CUDA_SUCCESS)
    return fail("cuModuleLoad(dlssg_kernels.cubin) failed");
  struct {
    const char* name;
    CUfunction* fn;
  } kernels[] = {{"yuv_to_rgb10", &stage->yuvToRgb10},
                 {"rgb10_to_yuv", &stage->rgb10ToYuv},
                 {"motion_pack", &stage->motionPack},
                 {"scene_measure", &stage->sceneMeasure}};
  for (const auto& k : kernels) {
    if (stage->cu.moduleGetFunction(k.fn, stage->module, k.name) != CUDA_SUCCESS)
      return fail(std::string("dlssg_kernels.cubin has no ") + k.name + " kernel");
  }
  if (stage->cu.memAlloc(&stage->measure, sizeof(VfgGpuMeasure)) != CUDA_SUCCESS)
    return fail("cuMemAlloc(measure) failed");
  stage->reservation = stage->vk->reserveGPUMemory(core, 0, msg, sizeof msg);
  if (!stage->reservation) return fail(msg[0] ? msg : "reserveGPUMemory failed");
  return stage.release();
}

void destroyStage(Stage* stage, VSCore* core) {
  (void)core;
  if (!stage) return;
  if (stage->ctx) stage->cu.ctxSetCurrent(stage->ctx);
  // 同 vfg_gpu.cpp：imports.clear() 里的 cuMemFree 要求映射上没有在飞访问，先排空这条流。
  if (stage->stream) stage->cu.streamSynchronize(stage->stream);
  // 延迟归还的映射还在队里等事件；流已经排空，所以每一笔都已完成。必须先还再 clear：
  // clear 会把整个导入表拆掉，之后再按旧键 releaseOne 就是在动已释放的映射。
  drainAllPending(*stage);
  destroyPendingEvents(*stage);
  if (stage->fenceSem) stage->cu.destroyExternalSemaphore(stage->fenceSem);
  for (int i = 0; i < kResidentCount; ++i) {
    // 同 Imports::clear：cuExternalMemoryGetMappedBuffer 的返回指针必须自己 cuMemFree，
    // 否则这块外部内存被上下文钉住，宿主 vkFreeMemory 之后显存也不回来。
    if (stage->resident[i] && stage->cu.memFree) stage->cu.memFree(stage->resident[i]);
    stage->resident[i] = 0;
    if (stage->residentMem[i]) stage->cu.destroyExternalMemory(stage->residentMem[i]);
  }
  stage->imports.clear(stage->cu);
  if (stage->reservation) {
    stage->vk->updateGPUMemoryReservation(stage->reservation, 0);
    stage->vk->releaseGPUMemoryReservation(stage->reservation);
  }
  if (stage->sem) stage->cu.destroyExternalSemaphore(stage->sem);
  if (stage->stream) stage->cu.streamDestroy(stage->stream);
  if (stage->timeline) stage->vk->freeGPUTimeline(stage->timeline);
  if (stage->measure) stage->cu.memFree(stage->measure);
  if (stage->cuDevice >= 0) stage->cu.primaryCtxRelease(stage->cuDevice);
  delete stage;
}

// ---- importing the clip's frames --------------------------------------------------------------

/* 记一笔导入借用（与 get 成对；同一块分配多个平面只记一次）。 */
void addBorrow(ImportedFrame& f, const VSVulkanExportedMemory& e) {
  const ImportKey key = borrowKey(e);
  for (int i = 0; i < f.releases; ++i)
    if (f.release[i] == key) return;
  if (f.releases < 3) f.release[f.releases++] = key;
}

/* 归还一帧的全部导入借用：先排空这条流（cuMemFree 要求映射上没有在飞访问），再逐个拆映射。
 * 2026-12-12 之前这里按「只 memoryId」去拆，键对不上 → 条目残留 → 下一帧同一 devPtr 被
 * 再 free 一次（[vvfg] DOUBLE FREE ...），随后读已失效映射、滤镜被禁用。 */
/* 归还一帧的导入借用：把借用挂到「当前流末尾」的事件上，事件完成后再 cuMemFree（见
 * deferRelease）。帧已经通过时间线信号量发布，消费方读数前会等这条流，所以延后归还不会让
 * 谁读到半成品，只让「内核跑完」不再挡在主机返回路径上。事件 API 不可用时退回同步归还。 */
void finishImports(Stage& stage, ImportedFrame& f) {
  const VSFrame* held = f.held;
  f.held = nullptr;
  if (!f.releases) {
    if (held) stage.vsapi->freeFrame(held);
    return;
  }
  if (stage.stream && stage.ctx && stage.cu.ctxSetCurrent(stage.ctx) == CUDA_SUCCESS &&
      deferRelease(stage, f.release, f.releases, held)) {
    f.releases = 0;
    return;
  }
  if (stage.stream) stage.cu.streamSynchronize(stage.stream);
  for (int i = 0; i < f.releases; ++i) {
    const ImportKey& k = f.release[i];
    stage.imports.releaseOne(stage.cu, k.memoryId, k.offset, k.size);
  }
  f.releases = 0;
  if (held) stage.vsapi->freeFrame(held);
}

bool importFrame(Stage& stage, const VSFrame* frame, ImportedFrame& out, std::string& error) {
  out = ImportedFrame{};
  if (!bindContext(stage, error)) return false;
  char msg[512] = {};
  // Host wait on the frame's producers: a producer-pair wait alone does not make the writes visible
  // outside the device's own domain, which a cross-API read needs.
  if (stage.vk->waitGPUFrame(frame, msg, sizeof msg)) {
    error = msg[0] ? msg : "waitGPUFrame failed";
    return false;
  }
  const VSVideoFormat* format = stage.vsapi->getVideoFrameFormat(frame);
  const int planes = format ? format->numPlanes : 0;
  if (planes < 3) {
    error = "the frame is not a 3-plane YUV frame";
    return false;
  }
  for (int p = 0; p < planes; ++p) {
    VSVulkanExportedMemory e{};
    if (stage.vk->exportGPUPlane(frame, p, &e, msg, sizeof msg)) {
      error = msg[0] ? msg : "exportGPUPlane failed";
      finishImports(stage, out);
      return false;
    }
    vsgpu::PlaneImport imported{};
    // get 成功时句柄已由它关闭；调用方不得再关（二次关闭会放掉可能已被复用的句柄值）。
    if (!stage.imports.get(stage.cu, e, imported, error)) {
      finishImports(stage, out);
      return false;
    }
    addBorrow(out, e);
    const int height = stage.vsapi->getFrameHeight(frame, p);
    // 平面基址 = 分配起点 + 平面在分配内的偏移：get 映射的是整块分配（bd.offset=0），
    // 同一块分配里的 y/u/v 各有自己的 offset（见 vsgpu_cu.h 的 Imports 说明）。
    out.plane[p].base = imported.ptr + static_cast<CUdeviceptr>(e.offset);
    out.plane[p].height = height;
    out.plane[p].pitch = height > 0 ? int(e.size / size_t(height)) : 0;
    out.planes = p + 1;
  }
  // 借用的映射可能活到下一帧（归还被推迟到内核完成之后）：持一份帧引用，VS 才不会在
  // cuMemFree 之前把池块收回去。必须放在导出循环之后（planeExportable 要求新帧 refcount 为 1）。
  if (stage.vsapi && stage.vsapi->addFrameRef) out.held = stage.vsapi->addFrameRef(frame);
  updateReservation(stage, error);
  return true;
}

bool importField(Stage& stage, const VSFrame* frame, ImportedFrame& out, std::string& error) {
  out = ImportedFrame{};
  if (!bindContext(stage, error)) return false;
  char msg[512] = {};
  if (stage.vk->waitGPUFrame(frame, msg, sizeof msg)) {
    error = msg[0] ? msg : "waitGPUFrame(motion) failed";
    return false;
  }
  const VSVideoFormat* format = stage.vsapi->getVideoFrameFormat(frame);
  const int planes = format ? (format->numPlanes < 2 ? format->numPlanes : 2) : 0;
  if (planes < 2) {
    error = "the motion frame is not a 2-plane field";
    return false;
  }
  for (int p = 0; p < planes; ++p) {
    VSVulkanExportedMemory e{};
    if (stage.vk->exportGPUPlane(frame, p, &e, msg, sizeof msg)) {
      error = msg[0] ? msg : "exportGPUPlane(motion) failed";
      finishImports(stage, out);
      return false;
    }
    vsgpu::PlaneImport imported{};
    // 句柄由 get 关闭（同 importFrame 的注释）。
    if (!stage.imports.get(stage.cu, e, imported, error)) {
      finishImports(stage, out);
      return false;
    }
    addBorrow(out, e);
    const int height = stage.vsapi->getFrameHeight(frame, p);
    out.plane[p].base = imported.ptr + static_cast<CUdeviceptr>(e.offset);
    out.plane[p].height = height;
    out.plane[p].pitch = height > 0 ? int(e.size / size_t(height)) : 0;
    out.planes = p + 1;
  }
  if (stage.fieldWidth == 0) stage.fieldWidth = stage.vsapi->getFrameWidth(frame, 0);
  if (stage.fieldHeight == 0) stage.fieldHeight = out.plane[0].height;
  if (stage.vsapi && stage.vsapi->addFrameRef) out.held = stage.vsapi->addFrameRef(frame);
  updateReservation(stage, error);
  return true;
}

void finishFrame(Stage& stage, const VSFrame* frame, const ImportedFrame& imported, uint64_t value) {
  for (int p = 0; p < imported.planes; ++p)
    stage.vk->setGPUPlaneProducer(frame, p, stage.timeline, value);
}

bool importOutput(Stage& stage, VSFrame* out, ImportedFrame& planes, std::string& error) {
  planes = ImportedFrame{};
  if (!bindContext(stage, error)) return false;
  char msg[512] = {};
  const VSVideoFormat* format = stage.vsapi->getVideoFrameFormat(out);
  const int count = format ? format->numPlanes : 0;
  for (int p = 0; p < count; ++p) {
    VSVulkanExportedMemory e{};
    if (stage.vk->exportGPUPlane(out, p, &e, msg, sizeof msg)) {
      error = msg[0] ? msg : "exportGPUPlane(output) failed";
      finishImports(stage, planes);
      return false;
    }
    vsgpu::PlaneImport imported{};
    // 句柄由 get 关闭（同 importFrame 的注释）。
    if (!stage.imports.get(stage.cu, e, imported, error)) {
      finishImports(stage, planes);
      return false;
    }
    addBorrow(planes, e);
    const int height = stage.vsapi->getFrameHeight(out, p);
    planes.plane[p].base = imported.ptr + static_cast<CUdeviceptr>(e.offset);
    planes.plane[p].height = height;
    planes.plane[p].pitch = height > 0 ? int(e.size / size_t(height)) : 0;
    planes.planes = p + 1;
  }
  if (stage.vsapi && stage.vsapi->addFrameRef) planes.held = stage.vsapi->addFrameRef(out);
  updateReservation(stage, error);
  return true;
}

// ---- kernels ----------------------------------------------------------------------------------

bool measurePair(Stage& stage, const ImportedFrame& a, const ImportedFrame& b,
                 const fg::ColorFormat& format, fg::SceneMeasure& out, std::string& error) {
  out = fg::SceneMeasure{};
  if (!bindContext(stage, error)) return false;
  int width = stage.width, height = stage.height;
  const int cols = (width + kStep - 1) / kStep;
  const int rows = (height + kStep - 1) / kStep;
  if (cols < 3 || rows < 3) return true;  // too small for a direction histogram, like the CPU path

  const fg::YuvQuant quant = fg::yuvQuant(format.bits, format.fullRange);
  if (stage.cu.memsetD8Async(stage.measure, 0, sizeof(VfgGpuMeasure), stage.stream) !=
      CUDA_SUCCESS) {
    error = "cuMemsetD8Async(measure) failed";
    return false;
  }
  const unsigned char* ya = reinterpret_cast<const unsigned char*>(a.plane[0].base);
  const unsigned char* yb = reinterpret_cast<const unsigned char*>(b.plane[0].base);
  int yaPitch = a.plane[0].pitch, ybPitch = b.plane[0].pitch;
  int step = kStep, bytes = format.bytesPerSample();
  float lumaOffset = quant.lumaOffset, lumaScale = quant.lumaScale;
  VfgGpuMeasure* target = reinterpret_cast<VfgGpuMeasure*>(stage.measure);
  void* args[] = {&ya, &yaPitch, &yb, &ybPitch, &width, &height, &bytes, &step,
                  &lumaOffset, &lumaScale, &target};
  const unsigned bx = 16, by = 16;
  const CUresult rc = stage.cu.launchKernel(
      stage.sceneMeasure, unsigned((cols + bx - 1) / bx), unsigned((rows + by - 1) / by), 1, bx,
      by, 1, 0, stage.stream, args, nullptr);
  if (rc != CUDA_SUCCESS) {
    error = "cuLaunchKernel(scene_measure): " + cudaError(stage.cu, rc);
    return false;
  }
  VfgGpuMeasure host{};
  CUDA_MEMCPY2D cp{};
  cp.srcMemoryType = CU_MEMORYTYPE_DEVICE;
  cp.srcDevice = stage.measure;
  cp.srcPitch = sizeof(VfgGpuMeasure);
  cp.dstMemoryType = CU_MEMORYTYPE_HOST;
  cp.dstHost = &host;
  cp.dstPitch = sizeof(VfgGpuMeasure);
  cp.WidthInBytes = sizeof(VfgGpuMeasure);
  cp.Height = 1;
  if (stage.cu.memcpy2DAsync(&cp, stage.stream) != CUDA_SUCCESS) {
    error = "cuMemcpy2DAsync(measure) failed";
    return false;
  }
  if (!sync(stage, error)) return false;

  // Same arithmetic as fg::measureScene: the kernel produced the pieces, the host decides with them.
  out.blockMax = host.blockMax;
  const int sampleCount = (cols - 1) * (rows - 1);
  double totalA = 0.0, totalB = 0.0;
  for (int i = 0; i < kBins; ++i) {
    totalA += host.histA[i];
    totalB += host.histB[i];
  }
  if (host.coverA < kMinCoverage * sampleCount || host.coverB < kMinCoverage * sampleCount) return true;
  if (totalA <= 1e-8 || totalB <= 1e-8) return true;
  double distance = 0.0;
  for (int i = 0; i < kBins; ++i)
    distance += std::fabs(host.histA[i] / totalA - host.histB[i] / totalB);
  out.hog = 0.5 * distance;
  return true;
}

bool toColorBuffer(Stage& stage, const ImportedFrame& frame, int slot, const fg::ColorFormat& format,
                   std::string& error) {
  if (!bindContext(stage, error)) return false;
  const CUdeviceptr target = stage.resident[kColor0 + slot];
  if (!target) {
    error = "the session's colour buffer is null (prepareResident did not run)";
    return false;
  }
  // The engine texture is R10G10B10A2, so the row is one uint per pixel.
  int outPitch = int(stage.colorPitch / 4);
  const fg::YuvQuant quant = fg::yuvQuant(format.bits, format.fullRange);
  const fg::YuvCoefficients co = fg::yuvCoefficients(format.matrix);
  const float kg = 1.0f - co.kr - co.kb;
  // The kernel works in 8-bit units, so the quant constants are scaled with the samples.
  const int bytes = format.bytesPerSample();
  float inTo8 = bytes == 1 ? 1.0f : 255.0f / float(quant.maxValue);
  float yOff = quant.lumaOffset * inTo8, yScale = quant.lumaScale / inTo8;
  float cOff = quant.chromaOffset * inTo8, cScale = quant.chromaScale / inTo8;
  float rv = 2.0f * (1.0f - co.kr);
  float bu = 2.0f * (1.0f - co.kb);
  float gu = -2.0f * co.kb * (1.0f - co.kb) / kg;
  float gv = -2.0f * co.kr * (1.0f - co.kr) / kg;

  const unsigned char* yp = reinterpret_cast<const unsigned char*>(frame.plane[0].base);
  const unsigned char* up = reinterpret_cast<const unsigned char*>(frame.plane[1].base);
  const unsigned char* vp = reinterpret_cast<const unsigned char*>(frame.plane[2].base);
  int ypitch = frame.plane[0].pitch, upitch = frame.plane[1].pitch, vpitch = frame.plane[2].pitch;
  unsigned int* out = reinterpret_cast<unsigned int*>(target);
  int width = stage.width, height = stage.height;
  int subX = subShift(format.subW), subY = subShift(format.subH);
  int inBytes = bytes;
  void* args[] = {&yp, &ypitch, &up, &upitch, &vp, &vpitch, &out, &outPitch, &width, &height,
                  &subX, &subY, &inBytes, &yOff, &yScale, &cOff, &cScale, &rv, &gu, &gv, &bu};
  const unsigned bx = 32, by = 8;
  const CUresult rc = stage.cu.launchKernel(stage.yuvToRgb10, unsigned((width + bx - 1) / bx),
                                            unsigned((height + by - 1) / by), 1, bx, by, 1, 0,
                                            stage.stream, args, nullptr);
  if (rc != CUDA_SUCCESS) {
    error = "cuLaunchKernel(yuv_to_rgb10): " + cudaError(stage.cu, rc);
    return false;
  }
  return true;
}

bool packMotion(Stage& stage, const ImportedFrame& field, int slot, std::string& error) {
  if (!bindContext(stage, error)) return false;
  if (field.planes < 2) {
    error = "the motion field has fewer than two planes";
    return false;
  }
  const CUdeviceptr target = stage.resident[kMotion0 + slot];
  if (!target) {
    error = "the session's motion buffer is null";
    return false;
  }
  // R16G16_FLOAT: two halves per pixel, so a row is four bytes per pixel.
  int outPitch = int(stage.motionPitch / 4);
  const float* up = reinterpret_cast<const float*>(field.plane[0].base);
  const float* vp = reinterpret_cast<const float*>(field.plane[1].base);
  int upitch = field.plane[0].pitch, vpitch = field.plane[1].pitch;
  unsigned short* dst = reinterpret_cast<unsigned short*>(target);
  int width = stage.width, height = stage.height;
  int fieldWidth = stage.fieldWidth ? stage.fieldWidth : width;
  int fieldHeight = stage.fieldHeight ? stage.fieldHeight : height;
  if (stage.motionWidth != width || stage.motionHeight != height) {
    // The shared motion buffer is the engine's MRect; the kernel resamples into it, so the target
    // geometry is whatever that buffer holds, not the frame size.
    width = stage.motionWidth;
    height = stage.motionHeight;
  }
  void* args[] = {&up, &upitch, &vp, &vpitch, &dst, &outPitch, &width, &height, &fieldWidth,
                  &fieldHeight};
  const unsigned bx = 32, by = 8;
  const CUresult rc = stage.cu.launchKernel(stage.motionPack, unsigned((width + bx - 1) / bx),
                                            unsigned((height + by - 1) / by), 1, bx, by, 1, 0,
                                            stage.stream, args, nullptr);
  if (rc != CUDA_SUCCESS) {
    error = "cuLaunchKernel(motion_pack): " + cudaError(stage.cu, rc);
    return false;
  }
  return true;
}

bool fromOutputBuffer(Stage& stage, VSFrame* out, const fg::ColorFormat& format,
                      std::string& error) {
  if (!bindContext(stage, error)) return false;
  const CUdeviceptr source = stage.resident[kOutput];
  if (!source) {
    error = "the session's result buffer is null";
    return false;
  }
  ImportedFrame planes;
  if (!importOutput(stage, out, planes, error)) return false;
  const fg::YuvQuant quant = fg::yuvQuant(format.bits, format.fullRange);
  const fg::YuvCoefficients co = fg::yuvCoefficients(format.matrix);
  int bytes = format.bytesPerSample();

  const unsigned int* in = reinterpret_cast<const unsigned int*>(source);
  int inPitch = int(stage.outputPitch / 4);
  unsigned char* yp = reinterpret_cast<unsigned char*>(planes.plane[0].base);
  unsigned char* up = reinterpret_cast<unsigned char*>(planes.plane[1].base);
  unsigned char* vp = reinterpret_cast<unsigned char*>(planes.plane[2].base);
  int ypitch = planes.plane[0].pitch, upitch = planes.plane[1].pitch, vpitch = planes.plane[2].pitch;
  int width = stage.width, height = stage.height;
  int subW = format.subW > 0 ? format.subW : 1, subH = format.subH > 0 ? format.subH : 1;
  int outBytes = bytes;
  float lumaOff = quant.lumaOutOffset, lumaScale = quant.lumaOutScale;
  float chromaOff = quant.chromaOutOffset, chromaScale = quant.chromaOutScale;
  int maxValue = quant.maxValue;
  float kr = co.kr, kb = co.kb;
  void* args[] = {&in, &inPitch, &yp, &ypitch, &up, &upitch, &vp, &vpitch, &width, &height,
                  &subW, &subH, &outBytes, &lumaOff, &lumaScale, &chromaOff, &chromaScale,
                  &maxValue, &kr, &kb};
  const unsigned bx = 32, by = 8;
  const CUresult rc = stage.cu.launchKernel(stage.rgb10ToYuv, unsigned((width + bx - 1) / bx),
                                            unsigned((height + by - 1) / by), 1, bx, by, 1, 0,
                                            stage.stream, args, nullptr);
  if (rc != CUDA_SUCCESS) {
    error = "cuLaunchKernel(rgb10_to_yuv): " + cudaError(stage.cu, rc);
    finishImports(stage, planes);
    return false;
  }
  // 读回内核在这条流上，finishImports 的 streamSynchronize 会把它一起排空，
  // 因此归还映射时内核已经写完输出帧。2026-12-12 之前这里从不归还，借用计数只增不减，
  // 导入表到 kMaxImports 后整批 cuMemFree，上一帧 devPtr 被 VS 池复用 → DOUBLE FREE 家族。
  finishImports(stage, planes);
  return true;
}

bool copyFrame(Stage& stage, const ImportedFrame& frame, VSFrame* out, std::string& error) {
  if (!bindContext(stage, error)) return false;
  ImportedFrame planes;
  if (!importOutput(stage, out, planes, error)) return false;
  if (planes.planes != frame.planes) {
    error = "the source and output plane counts differ";
    finishImports(stage, planes);
    return false;
  }
  for (int p = 0; p < frame.planes; ++p) {
    CUDA_MEMCPY2D cp{};
    cp.srcMemoryType = CU_MEMORYTYPE_DEVICE;
    cp.srcDevice = frame.plane[p].base;
    cp.srcPitch = frame.plane[p].pitch;
    cp.dstMemoryType = CU_MEMORYTYPE_DEVICE;
    cp.dstDevice = planes.plane[p].base;
    cp.dstPitch = planes.plane[p].pitch;
    cp.WidthInBytes = frame.plane[p].pitch < planes.plane[p].pitch ? frame.plane[p].pitch
                                                                  : planes.plane[p].pitch;
    cp.Height = size_t(frame.plane[p].height < planes.plane[p].height
                           ? frame.plane[p].height
                           : planes.plane[p].height);
    if (stage.cu.memcpy2DAsync(&cp, stage.stream) != CUDA_SUCCESS) {
      error = "cuMemcpy2DAsync(plane copy) failed";
      finishImports(stage, planes);
      return false;
    }
  }
  // 输出帧的导入从这里起就是借用的终点：排空流后归还，映射不跨帧存活。
  finishImports(stage, planes);
  return true;
}

bool publishOutput(Stage& stage, VSFrame* out, std::string& error) {
  if (!bindContext(stage, error)) return false;
  stage.value += 1;
  CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS sp{};
  sp.params.fence.value = stage.value;
  sp.flags = 0;
  CUexternalSemaphore list[1] = {stage.sem};
  if (stage.cu.signalExternalSemaphoresAsync(list, &sp, 1, stage.stream) != CUDA_SUCCESS) {
    error = "cuSignalExternalSemaphoresAsync failed";
    return false;
  }
  const VSVideoFormat* format = stage.vsapi->getVideoFrameFormat(out);
  const int planes = format ? format->numPlanes : 0;
  for (int p = 0; p < planes; ++p)
    stage.vk->setGPUPlaneProducer(out, p, stage.timeline, stage.value);
  return true;
}

}  // namespace gpu
}  // namespace dlssg
