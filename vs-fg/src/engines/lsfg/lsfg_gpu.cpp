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
#include <mutex>

namespace lsfg {
namespace gpu {

namespace {

// Guards creation/destruction of a session's BufferImport (the import is shared by every stage the
// session serves).
std::mutex g_importLock;

std::string cudaError(const vsgpu::Cu& cu, CUresult rc) { return cu.err(rc); }

// Maps one exported Win32 handle into a linear CUDA allocation and returns its base address.
bool importExternalBuffer(vsgpu::Cu& cu, uint64_t handle, uint64_t bytes, CUexternalMemory& ext,
                          CUdeviceptr& ptr, std::string& error) {
  CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd{};
  hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32;
  hd.handle.win32.handle = reinterpret_cast<void*>(static_cast<uintptr_t>(handle));
  hd.size = bytes;
  hd.flags = CUDA_EXTERNAL_MEMORY_DEDICATED;  // a dedicated Vulkan allocation is imported whole
  CUresult rc = cu.importExternalMemory(&ext, &hd);
  if (rc != CUDA_SUCCESS) {
    error = "cuImportExternalMemory(lsfg buffer): " + cudaError(cu, rc);
    return false;
  }
  CUDA_EXTERNAL_MEMORY_BUFFER_DESC bd{};
  bd.offset = 0;
  bd.size = bytes;
  rc = cu.externalMemoryGetMappedBuffer(&ptr, ext, &bd);
  if (rc != CUDA_SUCCESS) {
    error = "cuExternalMemoryGetMappedBuffer(lsfg buffer): " + cudaError(cu, rc);
    return false;
  }
  return true;
}

// Releases the CUDA resources a BufferImport holds (everything except the struct itself).
void releaseImport(BufferImport* imp) {
  if (!imp) return;
  if (imp->ctx) imp->cu.ctxSetCurrent(imp->ctx);
  if (imp->uploadPtr) imp->cu.memFree(imp->uploadPtr);
  if (imp->uploadExt) imp->cu.destroyExternalMemory(imp->uploadExt);
  if (imp->readbackPtr) imp->cu.memFree(imp->readbackPtr);
  if (imp->readbackExt) imp->cu.destroyExternalMemory(imp->readbackExt);
  imp->uploadPtr = 0;
  imp->uploadExt = nullptr;
  imp->readbackPtr = 0;
  imp->readbackExt = nullptr;
  if (imp->ctx) {
    imp->cu.ctxSetCurrent(nullptr);
    imp->cu.primaryCtxRelease(CUdevice(imp->cuDevice));
    imp->ctx = nullptr;
    imp->cuDevice = -1;
  }
}

// Opens the session's exported buffers once: matches the CUDA device behind the session's Vulkan
// device (by UUID), retains that device's primary context and imports both RGBA8 allocations.
bool createBufferImport(LsfgSession& session, BufferImport*& out, std::string& error) {
  auto imp = std::make_unique<BufferImport>();
  if (!imp->cu.load()) {
    error = "nvcuda.dll is not loadable";
    return false;
  }
  if (imp->cu.init(0) != CUDA_SUCCESS) {
    error = "cuInit failed";
    return false;
  }
  // Only the CUDA device behind the session's Vulkan device can import its allocations.
  int count = 0;
  if (imp->cu.deviceGetCount(&count) != CUDA_SUCCESS || count <= 0) {
    error = "cuDeviceGetCount failed";
    return false;
  }
  CUdevice chosen = -1;
  const uint8_t* wanted = session.deviceUuid();
  for (int i = 0; i < count; ++i) {
    CUdevice dev = 0;
    CUuuid uuid{};
    if (imp->cu.deviceGet(&dev, i) != CUDA_SUCCESS) continue;
    if (imp->cu.deviceGetUuid(&uuid, dev) != CUDA_SUCCESS) continue;
    if (std::memcmp(uuid.bytes, wanted, 16) == 0) {
      chosen = dev;
      break;
    }
  }
  if (chosen < 0) {
    error = "no CUDA device is behind the clip's Vulkan device; the resident path needs CUDA on "
            "that card";
    return false;
  }
  // The primary context is retained for the import's lifetime: every stage of this session
  // borrows it, and it is released only when the session shuts down.
  if (imp->cu.primaryCtxRetain(&imp->ctx, chosen) != CUDA_SUCCESS || !imp->ctx) {
    error = "cuDevicePrimaryCtxRetain failed";
    return false;
  }
  imp->cuDevice = int(chosen);
  auto fail = [&](std::string message) {
    releaseImport(imp.get());
    error = std::move(message);
    return false;
  };
  if (imp->cu.ctxSetCurrent(imp->ctx) != CUDA_SUCCESS) return fail("cuCtxSetCurrent failed");

  GpuBufferHandles handles{};
  if (!session.exportGpuBuffers(handles, error)) return fail(error);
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
  imp->frameBytes = VkDeviceSize(handles.frameBytes);
  if (!importExternalBuffer(imp->cu, handles.upload, handles.uploadBytes, imp->uploadExt,
                            imp->uploadPtr, error))
    return fail(error);
  if (!importExternalBuffer(imp->cu, handles.readback, handles.readbackBytes, imp->readbackExt,
                            imp->readbackPtr, error))
    return fail(error);
  out = imp.release();
  return true;
}

// Returns the session's import, creating it on first use. The import stays with the session across
// stage recreation (mpv re-creates the filter on every seek): the driver rejects re-importing the
// same Vulkan allocation after its earlier CUDA import has been destroyed.
BufferImport* ensureImport(LsfgSession& session, std::string& error) {
  std::lock_guard<std::mutex> guard(g_importLock);
  if (BufferImport* existing = session.bufferImport()) return existing;
  BufferImport* created = nullptr;
  if (!createBufferImport(session, created, error)) return nullptr;
  session.setBufferImport(created);
  return created;
}

}  // namespace

void destroyBufferImport(BufferImport* import) {
  if (!import) return;
  {
    std::lock_guard<std::mutex> guard(g_importLock);
    releaseImport(import);
  }
  delete import;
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

  // The session's RGBA8 buffers and the CUDA context they were imported into belong to the session
  // (see BufferImport): a stage re-created by a seek reuses the import the first stage made, since
  // the driver cannot import the same Vulkan allocation a second time.
  BufferImport* import = ensureImport(*stage->session, error);
  if (!import) return fail(error);
  stage->ctx = import->ctx;
  stage->uploadPtr = import->uploadPtr;
  stage->uploadPrevPtr = import->uploadPtr + CUdeviceptr(import->frameBytes);
  stage->readbackPtr = import->readbackPtr;
  stage->frameBytes = import->frameBytes;
  if (!bindContext(*stage, error)) return fail(error);

  if (stage->cu.streamCreate(&stage->stream, CU_STREAM_NON_BLOCKING) != CUDA_SUCCESS)
    return fail("cuStreamCreate failed");
  if (!fg::gpu::createTimelineSemaphore(*stage, error)) return fail(error);

  if (!stage->kernels.load(stage->cu, fgModuleDirectory() + L"\\vsgpu_kernels.cubin", error))
    return fail(error);
  if (!stage->kernels.yuvToRgba || !stage->kernels.rgbaToYuv)
    return fail("vsgpu_kernels.cubin has no yuv_to_rgba/rgba_to_yuv kernels");
  if (stage->session->borderCrop().active() &&
      (!stage->kernels.rgbaPadBorder || !stage->kernels.rgbaMaskBorder))
    return fail("vsgpu_kernels.cubin has no rgba_pad_border/rgba_mask_border kernels (rebuild the "
                "plugin package)");
  if (!fg::gpu::createMeasureBuffer(*stage, error)) return fail(error);
  if (!fg::gpu::reserveStageMemory(*stage, error)) return fail(error);
  return stage.release();
}

void destroyStage(Stage* stage, VSCore* core) {
  (void)core;
  if (!stage) return;
  fg::gpu::beginDestroy(*stage);
  // The upload/readback mappings and the CUDA context they live in belong to the session (see
  // BufferImport) and outlive this stage; the stage only tears down its own objects here.
  stage->uploadPtr = 0;
  stage->uploadPrevPtr = 0;
  stage->readbackPtr = 0;
  fg::gpu::destroyStageBase(*stage);
  stage->kernels.unload(stage->cu);
  delete stage;
}

// Launches one of the RGBA8 border kernels on `buf` (width x height RGBA8, pitch = width).
// `name` only labels the error message.
bool launchBorderKernel(Stage& stage, CUfunction kernel, CUdeviceptr buf, const BorderCrop& c,
                        const char* name, std::string& error) {
  if (!bindContext(stage, error)) return false;
  unsigned int* pixels = reinterpret_cast<unsigned int*>(buf);
  int width = int(stage.width), height = int(stage.height);
  int left = int(c.left), top = int(c.top), right = int(c.right), bottom = int(c.bottom);
  void* args[] = {&pixels, &width, &height, &left, &top, &right, &bottom};
  const unsigned bx = 32, by = 8;
  const CUresult rc = stage.cu.launchKernel(kernel, unsigned((width + bx - 1) / bx),
                                            unsigned((height + by - 1) / by), 1, bx, by, 1, 0,
                                            stage.stream, args, nullptr);
  if (rc != CUDA_SUCCESS) {
    error = std::string("cuLaunchKernel(") + name + "): " + cudaError(stage.cu, rc);
    return false;
  }
  return true;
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
  if (!fg::gpu::convertYuvToRgba(stage, stage.kernels.yuvToRgba, frame, format, target, true,
                                 error))
    return false;
  // Black bars (lsfg_crop): fill the bar area with the nearest picture edge before the optical
  // flow sees the frame, so the flow has no picture/bar step to latch onto.
  const BorderCrop crop = stage.session ? stage.session->borderCrop() : BorderCrop{};
  if (crop.active()) {
    if (!stage.kernels.rgbaPadBorder) {
      error = "vsgpu_kernels.cubin has no rgba_pad_border kernel (rebuild the plugin package)";
      return false;
    }
    if (!launchBorderKernel(stage, stage.kernels.rgbaPadBorder, target, crop, "rgba_pad_border",
                            error))
      return false;
  }
  return true;
}

bool fromDstSlot(Stage& stage, VSFrame* out, const fg::ColorFormat& format, std::string& error) {
  if (!stage.readbackPtr) {
    error = "the LSFG session's readback buffer is null";
    return false;
  }
  // The engine generated the whole frame (bars were padded before the pre-pass); write the bars
  // back to black before the RGBA -> YUV conversion, so the output keeps clean bars.
  const BorderCrop crop = stage.session ? stage.session->borderCrop() : BorderCrop{};
  if (crop.active()) {
    if (!stage.kernels.rgbaMaskBorder) {
      error = "vsgpu_kernels.cubin has no rgba_mask_border kernel (rebuild the plugin package)";
      return false;
    }
    if (!launchBorderKernel(stage, stage.kernels.rgbaMaskBorder, stage.readbackPtr, crop,
                            "rgba_mask_border", error))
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
