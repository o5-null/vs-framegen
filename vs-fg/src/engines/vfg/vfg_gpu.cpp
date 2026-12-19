// The device half of the GPU-resident vvfg path.
//
// The VFG session owns a CUDA context, two packed RGBA source surfaces and eight output surfaces.
// This file binds that context on the calling worker, imports the source planes VapourSynth exports,
// runs the three kernels that bridge the two layouts (scene measure, yuv -> packed RGBA, packed RGBA
// -> yuv), and publishes the timeline value a returned GPU frame is readable at.
//
// Nothing here allocates per frame except the core's own exports: the measure buffer, the imported
// planes (cached by memoryId) and the timeline are per filter instance.

#include "engines/vfg/vfg_gpu_stage.h"

#include "common/fg_filter.h"
#include "common/fg_scene.h"
#include "common/vfg_measure.h"
#include "common/yuv.h"
#include "common/fg_log.h"

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <utility>

namespace vfg {
namespace gpu {

namespace {

constexpr int kStep = 4;
constexpr int kBins = 9;
constexpr double kPi = 3.14159265358979323846;
constexpr double kMinMag = 0.02;
constexpr double kMinCoverage = 0.05;

int subShift(int subsample) { return subsample >= 2 ? 1 : 0; }

// The 8-bit-unit chroma neutral level rgba_to_yuv adds: 128 for limited range, 127.5 for full range.
// Both are that range's chromaOutOffset scaled back to 8-bit units.
float chromaOutIn8(const fg::YuvQuant& quant) {
  return quant.chromaOutOffset * 255.0f / float(quant.maxValue);
}

std::string cudaError(const vsgpu::Cu& cu, CUresult rc) {
  return cu.err(rc);
}

// 诊断打点（VFG_MEM_TRACE=1）：在 stage 生命周期的边界报空闲显存。
// 会话的 CUDA 上下文跨代复用，所以「destroy 后的空闲」比「上一代 create 后的空闲」低，
// 就说明有东西留在上下文里；这一对数字能直接把泄漏定位到某一侧。
void memTrace(const char* what, const vsgpu::Cu& cu) {
  if (!std::getenv("VFG_MEM_TRACE") || !cu.memGetInfo) return;
  size_t freeBytes = 0, totalBytes = 0;
  if (cu.memGetInfo(&freeBytes, &totalBytes) != CUDA_SUCCESS) return;
  FGLOG_I("vvfg", "%s: free %.1f of %.1f MiB", what,
               double(freeBytes) / 1048576.0, double(totalBytes) / 1048576.0);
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
  return gpuInput && exportable && yuv;
}

Stage* createStage(FilterData* data, VSCore* core, std::string& error) {
  if (!data->session) {
    error = "no frame generator session";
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
  // The session builds its lane on the adapter it was configured with; the plugin writes into those
  // surfaces, so that context is the one this stage has to run in (no primary-context retention).
  if (!stage->session->prepare(error)) return nullptr;
  stage->ctx = static_cast<CUcontext>(stage->session->cudaContext());
  if (!stage->ctx) {
    error = "the VFG session has no CUDA context";
    return nullptr;
  }
  if (!bindContext(*stage, error)) return nullptr;
  stage->eightBit = stage->session->eightBit();

  // The clip's frames live on the Vulkan device, and only the CUDA device behind the same UUID can
  // import them. With two GPUs in the machine this is where a wrong `gpu=` shows up.
  VSVulkanCoreInfo info{};
  {
    char msg[512] = {};
    if (stage->vk->getVulkanCoreInfo(core, &info, msg, sizeof msg)) {
      error = std::string("getVulkanCoreInfo: ") + (msg[0] ? msg : "failed");
      return nullptr;
    }
  }
  CUdevice device = 0;
  CUuuid uuid{};
  if (stage->cu.ctxGetDevice(&device) != CUDA_SUCCESS ||
      stage->cu.deviceGetUuid(&uuid, device) != CUDA_SUCCESS) {
    error = "the CUDA context's device could not be queried";
    return nullptr;
  }
  if (std::memcmp(uuid.bytes, info.deviceUUID, 16) != 0) {
    error = "the frame generator runs on a different GPU than the clip's Vulkan device; set gpu= to "
            "the CUDA index of that device";
    return nullptr;
  }

  // Everything above this line only borrowed what the session already owns. From here on the stage
  // owns CUDA objects, so every failure has to release them: destroyStage is the single place that
  // knows how, and a unique_ptr alone would leak the driver resources.
  auto fail = [&](std::string message) -> Stage* {
    error = std::move(message);
    destroyStage(stage.release(), core);
    return nullptr;
  };

  if (stage->cu.streamCreate(&stage->stream, CU_STREAM_NON_BLOCKING) != CUDA_SUCCESS)
    return fail("cuStreamCreate failed");
  // 源面就绪事件：滤镜把转换内核排进这条流之后 record，session 的 lane 流在每个 run 之前等它。
  // 这就是原来「滤镜每帧 streamSynchronize」要保证的那件事，现在只剩 GPU 侧排序。
  // DISABLE_TIMING：只用来排序，不做计时查询。
  {
    const CuEvents& ev = cuEvents(stage->cu.lib);
    if (!ev.create) return fail("cuEventCreate is missing (nvcuda.dll)");
    for (CUevent& e : stage->srcReady)
      if (ev.create(&e, CU_EVENT_DISABLE_TIMING) != CUDA_SUCCESS)
        return fail("cuEventCreate(source ready) failed");
  }
  if (!createTimelineSemaphore(*stage, error)) return fail(error);
  if (!stage->kernels.load(stage->cu, fgModuleDirectory() + L"\\vsgpu_kernels.cubin", error))
    return fail(error);
  if (!stage->kernels.sceneMeasure)
    return fail("vsgpu_kernels.cubin has no scene_measure kernel (rebuild it from yuv_kernels.cu)");
  if (!createMeasureBuffer(*stage, error)) return fail(error);
  if (!reserveStageMemory(*stage, error)) return fail(error);
  memTrace("createStage done", stage->cu);
  return stage.release();
}

void destroyStage(Stage* stage, VSCore* core) {
  (void)core;
  if (!stage) return;
  // The session outlives the stage (fg_filter.cpp releases it afterwards), so its context is still
  // valid here; bind it before touching anything CUDA owns. A stage that failed before it had a
  // context has nothing CUDA but the loader.
  memTrace("destroyStage enter", stage->cu);
  beginDestroy(*stage);
  destroyStageBase(*stage);
  // 源面就绪事件随 stage 一起释放（流已排空，事件都已记录过，没有等待会悬在这里）。
  {
    const CuEvents& ev = cuEvents(stage->cu.lib);
    if (ev.destroy)
      for (CUevent& e : stage->srcReady)
        if (e) ev.destroy(e);
  }
  stage->kernels.unload(stage->cu);
  memTrace("destroyStage done", stage->cu);
  delete stage;
}

// Host-side luma measurement, same arithmetic as fg::measureScene: a 9-bin gradient-direction
// histogram for the cut distance and the max block difference for duplicates. It reads the luma
// plane through the pointer the caller already imported, so nothing crosses CUDA streams and no
// device buffer has to be read back (that readback failed after a few seconds of playback).
static bool measurePairHost(const void* aBase, int aPitch, const void* bBase, int bPitch, int width,
                            int height, const fg::ColorFormat& format, fg::SceneMeasure& out) {
  out = fg::SceneMeasure{};
  const int cols = (width + kStep - 1) / kStep;
  const int rows = (height + kStep - 1) / kStep;
  if (cols < 3 || rows < 3) return true;  // too small for a direction histogram, like the CPU path
  if (!aBase || !bBase) return true;
  const fg::YuvQuant quant = fg::yuvQuant(format.bits, format.fullRange);
  const int bytes = format.bytesPerSample();
  const uint8_t* pa = reinterpret_cast<const uint8_t*>(aBase);
  const uint8_t* pb = reinterpret_cast<const uint8_t*>(bBase);
  constexpr int kBinsH = 9;      // orientation bins over 0..pi
  constexpr int kMaxPts = 1024;  // bounded cost: the grid is sampled, not walked
  double histA[kBinsH] = {0}, histB[kBinsH] = {0};
  double coverA = 0, coverB = 0, blockMax = 0;
  const int total = (cols - 1) * (rows - 1);
  const int stridePts = total > kMaxPts ? total / kMaxPts : 1;
  auto luma = [&](const uint8_t* p, size_t off) {
    float v = bytes == 2 ? float(*reinterpret_cast<const uint16_t*>(p + off)) : float(*(p + off));
    return (v - quant.lumaOffset) * quant.lumaScale;
  };
  for (int i = 0; i < total; i += stridePts) {
    const int x = i % cols, y = i / cols;
    const size_t oa = size_t(y) * size_t(kStep) * size_t(aPitch) +
                      size_t(x) * size_t(kStep) * size_t(bytes);
    const size_t ob = size_t(y) * size_t(kStep) * size_t(bPitch) +
                      size_t(x) * size_t(kStep) * size_t(bytes);
    const float ca = luma(pa, oa), cb = luma(pb, ob);
    const float ax = luma(pa, oa + size_t(kStep) * size_t(bytes)) - ca;
    const float ay = luma(pa, oa + size_t(kStep) * size_t(aPitch)) - ca;
    const float bx = luma(pb, ob + size_t(kStep) * size_t(bytes)) - cb;
    const float by = luma(pb, ob + size_t(kStep) * size_t(bPitch)) - cb;
    const double diff = std::fabs(ca - cb);
    if (diff > blockMax) blockMax = diff;
    const double magA = std::fabs(ax) + std::fabs(ay), magB = std::fabs(bx) + std::fabs(by);
    if (magA > 0.01) {
      double ang = std::atan2((double)ay, (double)ax);
      if (ang < 0) ang += 3.14159265358979323846;
      int bin = int(ang / 3.14159265358979323846 * kBinsH);
      if (bin < 0) bin = 0;
      if (bin >= kBinsH) bin = kBinsH - 1;
      histA[bin] += magA;
      coverA += magA;
    }
    if (magB > 0.01) {
      double ang = std::atan2((double)by, (double)bx);
      if (ang < 0) ang += 3.14159265358979323846;
      int bin = int(ang / 3.14159265358979323846 * kBinsH);
      if (bin < 0) bin = 0;
      if (bin >= kBinsH) bin = kBinsH - 1;
      histB[bin] += magB;
      coverB += magB;
    }
  }
  out.blockMax = float(blockMax);
  if (coverA <= 1e-8 || coverB <= 1e-8) return true;
  double dist = 0.0;
  for (int i = 0; i < kBinsH; ++i) dist += std::fabs(histA[i] / coverA - histB[i] / coverB);
  out.hog = 0.5 * dist;
  return true;
}

bool measurePair(Stage& stage, const ImportedFrame& a, const ImportedFrame& b,
                 const fg::ColorFormat& format, fg::SceneMeasure& out, std::string& error) {
  out = fg::SceneMeasure{};
  // 2026-12-11: the old GPU measurement read a small struct back with cuMemcpy2DAsync and failed
  // after ~3 s of playback (cuMemcpy2DAsync(measure) failed / CUDA_ERROR_ILLEGAL_ADDRESS), which
  // killed the whole chain. The measurement only reads the two luma planes, so do the same
  // arithmetic on the host: no stream traffic, no device read-back.
  if (!a.plane[0].base || !b.plane[0].base) {
    error = "measurePair: plane not imported";
    return false;
  }
  return measurePairHost(reinterpret_cast<const void*>(a.plane[0].base), a.plane[0].pitch,
                         reinterpret_cast<const void*>(b.plane[0].base), b.plane[0].pitch,
                         stage.width, stage.height, format, out);
}


bool toSourceSlot(Stage& stage, const ImportedFrame& frame, int slot, const fg::ColorFormat& format,
                  std::string& error) {
  if (!bindContext(stage, error)) return false;
  const CUdeviceptr target = static_cast<CUdeviceptr>(stage.session->deviceSrcSlot(slot));
  if (!target) {
    error = "the VFG session's source surface is null (prepare() did not run)";
    return false;
  }
  // 上一轮的 in-between 可能还在读 shared[slot]（设备路径的 run 是排队的）：这次覆写必须排在它们之后。
  // 流等待，不阻塞主机；阻塞式 generateDevice 的调用方已经等过整条流，在这里等于空操作。
  if (!stage.session->waitDeviceRuns(stage.stream, error))
    return false;
  const fg::YuvQuant quant = fg::yuvQuant(format.bits, format.fullRange);
  const fg::YuvCoefficients co = fg::yuvCoefficients(format.matrix);
  const float kg = 1.0f - co.kr - co.kb;
  // The kernels work in 8-bit units, so the quant constants are scaled with the same factor the
  // samples are.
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
  int outPitch = stage.width;
  int width = stage.width, height = stage.height;
  int subX = subShift(format.subW), subY = subShift(format.subH);
  int inBytes = bytes, eight = stage.eightBit ? 1 : 0;
  void* args[] = {&yp, &ypitch, &up, &upitch, &vp, &vpitch, &out, &outPitch, &width, &height,
                  &subX, &subY, &inBytes, &inTo8, &yOff, &yScale, &cOff, &cScale, &rv, &gu, &gv,
                  &bu, &eight};
  const unsigned bx = 32, by = 8;
  const CUresult rc = stage.cu.launchKernel(stage.kernels.yuvToRgba,
                                            unsigned((width + bx - 1) / bx),
                                            unsigned((height + by - 1) / by), 1, bx, by, 1, 0,
                                            stage.stream, args, nullptr);
  if (rc != CUDA_SUCCESS) {
    error = "cuLaunchKernel(yuv_to_rgba): " + cudaError(stage.cu, rc);
    return false;
  }
  // 转换已排进本条流：记「该槽源面就绪」事件。session 的 lane 流会在 run 之前等它，取代滤镜原来每帧
  // 在这条流上的整体排空；事件之后排的拷贝内核不会进这份记录（事件完成只看它之前的工作）。
  const CuEvents& ev = cuEvents(stage.cu.lib);
  if (!ev.record) {
    error = "cuEventRecord is missing (nvcuda.dll)";
    return false;
  }
  if (ev.record(stage.srcReady[slot], stage.stream) != CUDA_SUCCESS) {
    error = "cuEventRecord(source ready) failed";
    return false;
  }
  stage.srcReadyKnown[slot] = true;
  return true;
}

bool fromDstSlot(Stage& stage, VSFrame* out, int slot, const fg::ColorFormat& format,
                 std::string& error) {
  if (!bindContext(stage, error)) return false;
  const CUdeviceptr source = static_cast<CUdeviceptr>(stage.session->deviceDstSlot(slot));
  if (!source) {
    error = "the VFG session's output surface is null";
    return false;
  }
  // 写这一槽的 run 可能还在 lane 流上没跑完（设备路径不再整条流排空）：让本流等它的完成事件再拷贝，
  // 输出仍然"可读即可拷"，只是等待发生在 GPU 队列里。事件还没记过（这一槽没跑过 run）就不多等。
  if (const CUevent done = static_cast<CUevent>(stage.session->deviceDstEvent(slot))) {
    const CuEvents& ev = cuEvents(stage.cu.lib);
    if (!ev.waitEvent) {
      error = "cuStreamWaitEvent is missing (nvcuda.dll)";
      return false;
    }
    const CUresult wrc = ev.waitEvent(stage.stream, done, 0);
    if (wrc != CUDA_SUCCESS) {
      error = "cuStreamWaitEvent(deviceDstSlot) failed: " + cudaError(stage.cu, wrc);
      return false;
    }
  }
  ImportedFrame planes;
  if (!importOutput(stage, out, planes, error)) return false;
  const fg::YuvQuant quant = fg::yuvQuant(format.bits, format.fullRange);
  const fg::YuvCoefficients co = fg::yuvCoefficients(format.matrix);
  int bytes = format.bytesPerSample();
  float outFrom8 = bytes == 1 ? 1.0f : float(quant.maxValue) / 255.0f;
  float yGain = quant.lumaOutScale * 255.0f / float(quant.maxValue);
  float yOffset = quant.lumaOutOffset * 255.0f / float(quant.maxValue);
  float cGain = quant.chromaOutScale * 255.0f / float(quant.maxValue);
  float cOutOffset = chromaOutIn8(quant);

  const unsigned int* in = reinterpret_cast<const unsigned int*>(source);
  int inPitch = stage.width;
  unsigned char* yp = reinterpret_cast<unsigned char*>(planes.plane[0].base);
  unsigned char* up = reinterpret_cast<unsigned char*>(planes.plane[1].base);
  unsigned char* vp = reinterpret_cast<unsigned char*>(planes.plane[2].base);
  int ypitch = planes.plane[0].pitch, upitch = planes.plane[1].pitch, vpitch = planes.plane[2].pitch;
  int width = stage.width, height = stage.height;
  int subX = subShift(format.subW), subY = subShift(format.subH);
  int outBytes = bytes, eight = stage.eightBit ? 1 : 0;
  float kr = co.kr, kb = co.kb;
  void* args[] = {&in, &inPitch, &yp, &ypitch, &up, &upitch, &vp, &vpitch, &width, &height,
                  &subX, &subY, &outBytes, &outFrom8, &kr, &kb, &yGain, &yOffset, &cGain,
                  &cOutOffset, &eight};
  const unsigned bx = 32, by = 8;
  const CUresult rc = stage.cu.launchKernel(stage.kernels.rgbaToYuv,
                                            unsigned((width + bx - 1) / bx),
                                            unsigned((height + by - 1) / by), 1, bx, by, 1, 0,
                                            stage.stream, args, nullptr);
  if (rc != CUDA_SUCCESS) {
    error = "cuLaunchKernel(rgba_to_yuv): " + cudaError(stage.cu, rc);
    finishImports(stage, planes);
    return false;
  }
  // 这一槽读完了（内核已排进本流）：记事件，lane 流下一次重写该槽前会等它，避免覆盖正在被读的槽。
  if (!stage.session->markDstRead(slot, stage.stream, error)) {
    finishImports(stage, planes);
    return false;
  }
  // 写出的平面就此归还借用；调用方的 publishOutput 仍在这条流上，同步顺序由它保证。
  finishImports(stage, planes);
  return true;
}

}  // namespace gpu
}  // namespace vfg
