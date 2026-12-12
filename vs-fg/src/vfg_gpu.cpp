// The device half of the GPU-resident vvfg path.
//
// The VFG session owns a CUDA context, two packed RGBA source surfaces and eight output surfaces.
// This file binds that context on the calling worker, imports the source planes VapourSynth exports,
// runs the three kernels that bridge the two layouts (scene measure, yuv -> packed RGBA, packed RGBA
// -> yuv), and publishes the timeline value a returned GPU frame is readable at.
//
// Nothing here allocates per frame except the core's own exports: the measure buffer, the imported
// planes (cached by memoryId) and the timeline are per filter instance.

#include "vfg_gpu_stage.h"

#include "fg_filter.h"
#include "fg_scene.h"
#include "vfg_measure.h"
#include "yuv.h"
#include "fg_log.h"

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
  char msg[512] = {};
  stage->timeline = stage->vk->createGPUTimeline(core, msg, sizeof msg);
  if (!stage->timeline) return fail(msg[0] ? msg : "createGPUTimeline failed");
  VSVulkanExportedSemaphore exp{};
  if (stage->vk->exportGPUSemaphore(core, stage->vk->getGPUTimelineSemaphore(stage->timeline), &exp,
                                    msg, sizeof msg))
    return fail(msg[0] ? msg : "exportGPUSemaphore(timeline) failed");
  CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC hd{};
  hd.type = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_WIN32;
  hd.handle.win32.handle = reinterpret_cast<void*>(exp.handle);
  CUresult rc = stage->cu.importExternalSemaphore(&stage->sem, &hd);
  CloseHandle(reinterpret_cast<HANDLE>(exp.handle));
  if (rc != CUDA_SUCCESS) return fail("import timeline semaphore: " + cudaError(stage->cu, rc));
  if (!stage->kernels.load(stage->cu, fgModuleDirectory() + L"\\vsgpu_kernels.cubin", error))
    return fail(error);
  if (!stage->kernels.sceneMeasure)
    return fail("vsgpu_kernels.cubin has no scene_measure kernel (rebuild it from yuv_kernels.cu)");
  if (stage->cu.memAlloc(&stage->measure, sizeof(VfgGpuMeasure)) != CUDA_SUCCESS)
    return fail("cuMemAlloc(measure) failed");
  stage->reservation = stage->vk->reserveGPUMemory(core, 0, msg, sizeof msg);
  if (!stage->reservation) return fail(msg[0] ? msg : "reserveGPUMemory failed");
  memTrace("createStage done", stage->cu);
  return stage.release();
}

void destroyStage(Stage* stage, VSCore* core) {
  (void)core;
  if (!stage) return;
  // The session outlives the stage (fg_filter.cpp releases it afterwards), so its context is still
  // valid here; bind it before touching anything CUDA owns. A stage that failed before it had a
  // context has nothing CUDA but the loader.
  if (stage->ctx) stage->cu.ctxSetCurrent(stage->ctx);
  memTrace("destroyStage enter", stage->cu);
  // cuMemFree 要求映射上没有在飞访问：帧路径只靠外部信号量做 GPU 侧同步，主机侧从不同步，
  // 所以在归还映射（clear 里的 cuMemFree）之前先把这条流排空。teardown 点等一次没有代价。
  if (stage->stream) stage->cu.streamSynchronize(stage->stream);
  stage->imports.clear(stage->cu);
  if (stage->reservation) {
    stage->vk->updateGPUMemoryReservation(stage->reservation, 0);
    stage->vk->releaseGPUMemoryReservation(stage->reservation);
  }
  if (stage->sem) stage->cu.destroyExternalSemaphore(stage->sem);
  if (stage->stream) stage->cu.streamDestroy(stage->stream);
  if (stage->timeline) stage->vk->freeGPUTimeline(stage->timeline);
  if (stage->measure) stage->cu.memFree(stage->measure);
  stage->kernels.unload(stage->cu);
  memTrace("destroyStage done", stage->cu);
  delete stage;
}

/* 归还一帧的导入借用（与 importFrame/importOutput 成对）。
 * 排空这条流是必须的：cuMemFree 要求映射上没有在飞访问，而帧路径只靠外部信号量做
 * GPU 侧同步。这里每个输入帧两次主机同步（约几十微秒），换来映射生命周期不超过一次使用。
 * 输出帧的 SSD 映射同理。 */
void finishImports(Stage& stage, ImportedFrame& frame) {
  if (!frame.releases) return;
  if (stage.stream) stage.cu.streamSynchronize(stage.stream);
  for (int i = 0; i < frame.releases; ++i) {
    const ImportKey& k = frame.release[i];
    stage.imports.releaseOne(stage.cu, k.memoryId, k.offset, k.size);
  }
  frame.releases = 0;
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
      return false;
    }
    vsgpu::PlaneImport imported{};
    // get 成功时句柄已由它关闭（成功/失败都关了），调用方不得再 CloseHandle ——
    // 二次关闭会放掉一个可能已被复用的句柄值（2026-12-12 复现的 DOUBLE FREE 家族）。
    if (!stage.imports.get(stage.cu, e, imported, error)) return false;
    const ImportKey key = borrowKey(e);
    if (std::find(out.release, out.release + out.releases, key) == out.release + out.releases)
      out.release[out.releases++] = key;
    const int height = stage.vsapi->getFrameHeight(frame, p);
    out.plane[p].base = imported.ptr + static_cast<CUdeviceptr>(e.offset);
    out.plane[p].height = height;
    // The export defines a plane as stride * height, so the pitch follows from the plane's size.
    out.plane[p].pitch = height > 0 ? int(e.size / size_t(height)) : 0;
    out.planes = p + 1;
  }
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
      return false;
    }
    vsgpu::PlaneImport imported{};
    // 句柄由 get 关闭（见 importFrame 的注释）。
    if (!stage.imports.get(stage.cu, e, imported, error)) return false;
    const ImportKey key = borrowKey(e);
    if (std::find(planes.release, planes.release + planes.releases, key) ==
        planes.release + planes.releases)
      planes.release[planes.releases++] = key;
    const int height = stage.vsapi->getFrameHeight(out, p);
    planes.plane[p].base = imported.ptr + static_cast<CUdeviceptr>(e.offset);
    planes.plane[p].height = height;
    planes.plane[p].pitch = height > 0 ? int(e.size / size_t(height)) : 0;
    planes.planes = p + 1;
  }
  updateReservation(stage, error);
  return true;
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
  // 写出的平面就此归还借用；调用方的 publishOutput 仍在这条流上，同步顺序由它保证。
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
  for (int p = 0; p < planes; ++p) stage.vk->setGPUPlaneProducer(out, p, stage.timeline, stage.value);
  return true;
}

}  // namespace gpu
}  // namespace vfg
