// The device half of the GPU-resident LSFG path: CUDA device matching the LSFG session's Vulkan
// device, the session's exported RGBA8 buffers imported as linear CUDA memory, and the shared
// yuv <-> RGBA8 conversion kernels.
//
// The session's Vulkan pipeline and the CUDA stage run on the same physical device (matched by the
// core's deviceUUID). Both share the session's upload/readback allocations: CUDA writes the two
// source frames into upload (cur at 0, prev at frameBytes) and reads the generated frame from
// readback. The hand-off is host-synchronised in this first version: the frame half syncs the CUDA
// stream before the Vulkan passes and reads the readback buffer right after them.

#include "engines/lsfg/lsfg_gpu_stage.h"

#include "common/fg_filter.h"
#include "common/fg_log.h"

#include <algorithm>
#include <cstring>
#include <memory>

namespace lsfg {
namespace gpu {

namespace {

std::string cudaError(const vsgpu::Cu& cu, CUresult rc) { return cu.err(rc); }

// Maps one exported Win32 handle into a linear CUDA allocation and returns its base address.
bool importExternalBuffer(Stage& stage, uint64_t handle, uint64_t bytes, CUexternalMemory& ext,
                          CUdeviceptr& ptr, std::string& error) {
  CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd{};
  hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32;
  hd.handle.win32.handle = reinterpret_cast<void*>(static_cast<uintptr_t>(handle));
  hd.size = bytes;
  hd.flags = CUDA_EXTERNAL_MEMORY_DEDICATED;  // a dedicated Vulkan allocation is imported whole
  CUresult rc = stage.cu.importExternalMemory(&ext, &hd);
  if (rc != CUDA_SUCCESS) {
    error = "cuImportExternalMemory(lsfg buffer): " + cudaError(stage.cu, rc);
    return false;
  }
  CUDA_EXTERNAL_MEMORY_BUFFER_DESC bd{};
  bd.offset = 0;
  bd.size = bytes;
  rc = stage.cu.externalMemoryGetMappedBuffer(&ptr, ext, &bd);
  if (rc != CUDA_SUCCESS) {
    error = "cuExternalMemoryGetMappedBuffer(lsfg buffer): " + cudaError(stage.cu, rc);
    return false;
  }
  return true;
}

}  // namespace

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
          "resident=2 needs a GPU resident clip: put std.GPUUpload() before FrameGen (or feed it a "
          "clip that already returns GPU frames)";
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
  const bool gpuMode = gpuInput && exportable && yuv;
  if (gpuMode && config.lanes > 1) {
    error = "lanes>1 is not supported on the GPU-resident path (the session runs one lane); set "
            "lanes=1 or use resident=1";
    return false;
  }
  return gpuMode;
}

Stage* createStage(FilterData* data, VSCore* core, std::string& error) {
  if (!data->session) {
    error = "no frame generator session";
    return nullptr;
  }
  if (!data->session->gpuResident()) {
    error = "the LSFG session was not created in GPU-resident mode";
    return nullptr;
  }
  auto stage = std::make_unique<Stage>();
  stage->vsapi = data->vsapi;
  stage->core = core;
  stage->vk = data->vsapi->getVulkanAPI();
  stage->session = data->session;
  stage->width = data->vi.width;
  stage->height = data->vi.height;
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

  // Everything above this line only borrowed the CUDA loader. From here on the stage owns CUDA
  // objects, so every failure goes through destroyStage: a unique_ptr alone would leak them.
  auto fail = [&](std::string message) -> Stage* {
    error = std::move(message);
    destroyStage(stage.release(), core);
    return nullptr;
  };

  // The clip's frames live on the Vulkan device, and only the CUDA device behind the same UUID can
  // import them. The LSFG session runs on that same device, so its UUID is the one to match.
  VSVulkanCoreInfo info{};
  {
    char msg[512] = {};
    if (stage->vk->getVulkanCoreInfo(core, &info, msg, sizeof msg))
      return fail(std::string("getVulkanCoreInfo: ") + (msg[0] ? msg : "failed"));
  }
  if (std::memcmp(info.deviceUUID, stage->session->deviceUuid(), 16) != 0)
    return fail("the clip's Vulkan device is not the GPU the LSFG session runs on");

  int count = 0;
  if (stage->cu.deviceGetCount(&count) != CUDA_SUCCESS || count <= 0)
    return fail("cuDeviceGetCount failed");
  CUdevice chosen = -1;
  for (int i = 0; i < count; ++i) {
    CUdevice dev = 0;
    CUuuid uuid{};
    if (stage->cu.deviceGet(&dev, i) != CUDA_SUCCESS) continue;
    if (stage->cu.deviceGetUuid(&uuid, dev) != CUDA_SUCCESS) continue;
    if (std::memcmp(uuid.bytes, info.deviceUUID, 16) == 0) {
      chosen = dev;
      break;
    }
  }
  if (chosen < 0)
    return fail("no CUDA device is behind the clip's Vulkan device; the resident path needs CUDA "
                "on that card");
  if (stage->cu.primaryCtxRetain(&stage->ctx, chosen) != CUDA_SUCCESS || !stage->ctx)
    return fail("cuDevicePrimaryCtxRetain failed");
  stage->cuDevice = int(chosen);
  if (!bindContext(*stage, error)) return fail(error);

  if (stage->cu.streamCreate(&stage->stream, CU_STREAM_NON_BLOCKING) != CUDA_SUCCESS)
    return fail("cuStreamCreate failed");
  if (!fg::gpu::createTimelineSemaphore(*stage, error)) return fail(error);

  // The session's shared RGBA8 buffers: created once with the session and opened once here.
  GpuBufferHandles handles{};
  if (!stage->session->exportGpuBuffers(handles, error)) return fail(error);
  // Own the caller's handle copies until the importer has duplicated them, so every failure path
  // below closes them (and success closes them when this scope ends).
  struct HandleGuard {
    uint64_t h;
    ~HandleGuard() {
      if (h) CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(h)));
    }
  } uploadGuard{handles.upload}, readbackGuard{handles.readback};
  if (!handles.upload || !handles.readback)
    return fail("the LSFG session did not export its buffers");
  stage->frameBytes = VkDeviceSize(handles.frameBytes);
  if (!importExternalBuffer(*stage, handles.upload, handles.uploadBytes, stage->uploadExt,
                            stage->uploadPtr, error))
    return fail(error);
  if (!importExternalBuffer(*stage, handles.readback, handles.readbackBytes, stage->readbackExt,
                            stage->readbackPtr, error))
    return fail(error);
  stage->uploadPrevPtr = stage->uploadPtr + CUdeviceptr(stage->frameBytes);

  if (!stage->kernels.load(stage->cu, fgModuleDirectory() + L"\\vsgpu_kernels.cubin", error))
    return fail(error);
  if (!stage->kernels.yuvToRgba || !stage->kernels.rgbaToYuv)
    return fail("vsgpu_kernels.cubin has no yuv_to_rgba/rgba_to_yuv kernels");
  if (!fg::gpu::createMeasureBuffer(*stage, error)) return fail(error);
  if (!fg::gpu::reserveStageMemory(*stage, error)) return fail(error);
  return stage.release();
}

void destroyStage(Stage* stage, VSCore* core) {
  (void)core;
  if (!stage) return;
  fg::gpu::beginDestroy(*stage);
  // The imported allocations belong to this stage: unmap and release them before the shared
  // teardown (which clears the import table and the reservation).
  if (stage->uploadPtr) stage->cu.memFree(stage->uploadPtr);
  if (stage->uploadExt) stage->cu.destroyExternalMemory(stage->uploadExt);
  if (stage->readbackPtr) stage->cu.memFree(stage->readbackPtr);
  if (stage->readbackExt) stage->cu.destroyExternalMemory(stage->readbackExt);
  stage->uploadPtr = 0;
  stage->uploadExt = nullptr;
  stage->readbackPtr = 0;
  stage->readbackExt = nullptr;
  fg::gpu::destroyStageBase(*stage);
  stage->kernels.unload(stage->cu);
  if (stage->cuDevice >= 0) stage->cu.primaryCtxRelease(CUdevice(stage->cuDevice));
  delete stage;
}

bool toSourceSlot(Stage& stage, const ImportedFrame& frame, int slot, const fg::ColorFormat& format,
                  std::string& error) {
  // slot 0 is the pair's earlier frame (prev, offset frameBytes), slot 1 the later one (cur,
  // offset 0): the session's upload buffer keeps cur first, prev second.
  const CUdeviceptr target = slot == 0 ? stage.uploadPrevPtr : stage.uploadPtr;
  if (!target) {
    error = "the LSFG session's upload buffer is null";
    return false;
  }
  return fg::gpu::convertYuvToRgba(stage, stage.kernels.yuvToRgba, frame, format, target, true,
                                   error);
}

bool fromDstSlot(Stage& stage, VSFrame* out, const fg::ColorFormat& format, std::string& error) {
  if (!stage.readbackPtr) {
    error = "the LSFG session's readback buffer is null";
    return false;
  }
  ImportedFrame planes;
  if (!importOutput(stage, out, planes, error)) return false;
  if (!fg::gpu::convertRgbaToYuv(stage, stage.kernels.rgbaToYuv, stage.readbackPtr, planes, format,
                                 true, error)) {
    finishImports(stage, planes);
    return false;
  }
  finishImports(stage, planes);
  return true;
}

}  // namespace gpu
}  // namespace lsfg
