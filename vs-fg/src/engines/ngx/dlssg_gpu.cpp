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
#include "common/vfg_measure.h"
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

}  // namespace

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

  if (!createTimelineSemaphore(*stage, error)) return fail(error);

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
    CUresult rc = stage->cu.importExternalMemory(&stage->residentMem[i], &hd);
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
    if (stage->cu.importExternalSemaphore(&stage->fenceSem, &fhd) != CUDA_SUCCESS) {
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
  if (!createMeasureBuffer(*stage, error)) return fail(error);
  if (!reserveStageMemory(*stage, error)) return fail(error);
  return stage.release();
}

void destroyStage(Stage* stage, VSCore* core) {
  (void)core;
  if (!stage) return;
  beginDestroy(*stage);
  if (stage->fenceSem) stage->cu.destroyExternalSemaphore(stage->fenceSem);
  for (int i = 0; i < kResidentCount; ++i) {
    // 同 Imports::clear：cuExternalMemoryGetMappedBuffer 的返回指针必须自己 cuMemFree，
    // 否则这块外部内存被上下文钉住，宿主 vkFreeMemory 之后显存也不回来。
    if (stage->resident[i] && stage->cu.memFree) stage->cu.memFree(stage->resident[i]);
    stage->resident[i] = 0;
    if (stage->residentMem[i]) stage->cu.destroyExternalMemory(stage->residentMem[i]);
  }
  destroyStageBase(*stage);
  if (stage->cuDevice >= 0) stage->cu.primaryCtxRelease(stage->cuDevice);
  delete stage;
}

// ---- importing the clip's frames --------------------------------------------------------------

bool importField(Stage& stage, const VSFrame* frame, ImportedFrame& out, std::string& error) {
  if (!importPlanes(stage, frame, 2, "waitGPUFrame(motion) failed",
                    "the motion frame is not a 2-plane field", "exportGPUPlane(motion) failed", out,
                    error))
    return false;
  if (stage.fieldWidth == 0) stage.fieldWidth = stage.vsapi->getFrameWidth(frame, 0);
  if (stage.fieldHeight == 0) stage.fieldHeight = out.plane[0].height;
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

}  // namespace gpu
}  // namespace dlssg
