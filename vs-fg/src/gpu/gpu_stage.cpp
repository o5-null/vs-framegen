// Shared GPU-resident stage layer implementation (see gpu/gpu_stage.h).
#include "gpu/gpu_stage.h"

#include "common/vfg_measure.h"
#include "common/yuv.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace fg {
namespace gpu {

namespace {

void addBorrow(ImportedFrame& f, const VSVulkanExportedMemory& e) {
  const ImportKey key = borrowKey(e);
  if (std::find(f.release, f.release + f.releases, key) == f.release + f.releases)
    f.release[f.releases++] = key;
}

void releasePending(StageBase& stage) {
  PendingRelease& p = stage.pending[stage.pendingHead];
  for (int i = 0; i < p.count; ++i) {
    const ImportKey& k = p.key[i];
    stage.imports.releaseOne(stage.cu, k.memoryId, k.offset, k.size);
  }
  p.count = 0;
  if (p.held) {
    if (stage.vsapi && stage.vsapi->freeFrame) stage.vsapi->freeFrame(p.held);
    p.held = nullptr;
  }
  stage.pendingHead = (stage.pendingHead + 1) % StageBase::kPendingReleases;
  --stage.pendingCount;
}

void drainCompleted(StageBase& stage) {
  const CuEvents& ev = cuEvents(stage.cu.lib);
  if (!ev.ok()) return;
  while (stage.pendingCount > 0) {
    PendingRelease& p = stage.pending[stage.pendingHead];
    if (!p.event) break;
    const CUresult rc = ev.query(p.event);
    if (rc == CUDA_SUCCESS) {
      releasePending(stage);
      continue;
    }
    if (rc == CUDA_ERROR_NOT_READY) return;
    // 查询本身出错（上下文不匹配之类）：先等一次再归还，别把映射留在不确定状态。
    if (ev.synchronize(p.event) != CUDA_SUCCESS) return;
    releasePending(stage);
  }
}

bool deferRelease(StageBase& stage, const ImportKey* keys, int count, const VSFrame* held) {
  const CuEvents& ev = cuEvents(stage.cu.lib);
  if (!ev.ok()) return false;
  drainCompleted(stage);
  if (stage.pendingCount == StageBase::kPendingReleases) {
    // 槽满（GPU 已经落后两帧以上）：这时才真正阻塞，等最老的一笔。
    PendingRelease& oldest = stage.pending[stage.pendingHead];
    if (!oldest.event || ev.synchronize(oldest.event) != CUDA_SUCCESS) return false;
    ++stage.pendingWaits;
    releasePending(stage);
  }
  const int index = (stage.pendingHead + stage.pendingCount) % StageBase::kPendingReleases;
  PendingRelease& slot = stage.pending[index];
  if (!slot.event && ev.create(&slot.event, CU_EVENT_DISABLE_TIMING) != CUDA_SUCCESS) {
    slot.event = nullptr;
    return false;
  }
  // 记在流的末尾：此刻已入队的每一次读写都完成，事件才算完成。
  if (ev.record(slot.event, stage.stream) != CUDA_SUCCESS) return false;
  const int n = count < 3 ? count : 3;
  for (int i = 0; i < n; ++i) slot.key[i] = keys[i];
  slot.count = n;
  slot.held = held;
  ++stage.pendingCount;
  return true;
}

// teardown 专用：调用方已经排空这条流，所以每一笔都已完成，直接归还。
void drainAllPending(StageBase& stage) {
  while (stage.pendingCount > 0) releasePending(stage);
}

void destroyPendingEvents(StageBase& stage) {
  const CuEvents& ev = cuEvents(stage.cu.lib);
  if (!ev.ok()) return;
  for (int i = 0; i < StageBase::kPendingReleases; ++i) {
    if (stage.pending[i].event) ev.destroy(stage.pending[i].event);
    stage.pending[i].event = nullptr;
  }
}

}  // namespace

const CuEvents& cuEvents(HMODULE lib) {
  // Keyed by module handle: the first call may happen before nvcuda.dll is loaded (lib == nullptr),
  // and caching that empty table forever would hide the event functions from later stages.
  static std::mutex lock;
  static std::unordered_map<HMODULE, CuEvents> tables;
  std::lock_guard<std::mutex> guard(lock);
  auto it = tables.find(lib);
  if (it != tables.end()) return it->second;
  CuEvents t;
  if (lib) {
    auto get = [lib](const char* name) { return reinterpret_cast<void*>(GetProcAddress(lib, name)); };
    t.create = reinterpret_cast<decltype(t.create)>(get("cuEventCreate"));
    t.record = reinterpret_cast<decltype(t.record)>(get("cuEventRecord"));
    t.query = reinterpret_cast<decltype(t.query)>(get("cuEventQuery"));
    t.synchronize = reinterpret_cast<decltype(t.synchronize)>(get("cuEventSynchronize"));
    t.destroy = reinterpret_cast<decltype(t.destroy)>(get("cuEventDestroy_v2"));
    if (!t.destroy) t.destroy = reinterpret_cast<decltype(t.destroy)>(get("cuEventDestroy"));
    t.waitEvent = reinterpret_cast<decltype(t.waitEvent)>(get("cuStreamWaitEvent"));
  }
  return tables.emplace(lib, t).first->second;
}

bool bindContext(StageBase& stage, std::string& error) {
  if (stage.cu.ctxSetCurrent(stage.ctx) != CUDA_SUCCESS) {
    error = "cuCtxSetCurrent failed";
    return false;
  }
  return true;
}

bool sync(StageBase& stage, std::string& error) {
  if (stage.cu.streamSynchronize(stage.stream) != CUDA_SUCCESS) {
    error = "cuStreamSynchronize failed";
    return false;
  }
  return true;
}

void updateReservation(StageBase& stage, std::string& error) {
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

void finishImports(StageBase& stage, ImportedFrame& frame) {
  const VSFrame* held = frame.held;
  frame.held = nullptr;
  if (!frame.releases) {
    // 失败路径可能只拿到了帧引用（还没导入任何平面），也要放掉。
    if (held) stage.vsapi->freeFrame(held);
    return;
  }
  if (stage.stream && stage.ctx && stage.cu.ctxSetCurrent(stage.ctx) == CUDA_SUCCESS &&
      deferRelease(stage, frame.release, frame.releases, held)) {
    frame.releases = 0;
    return;
  }
  // 保守退路：排空后立即拆映射。慢，但与旧行为一致。
  if (stage.stream) stage.cu.streamSynchronize(stage.stream);
  for (int i = 0; i < frame.releases; ++i) {
    const ImportKey& k = frame.release[i];
    stage.imports.releaseOne(stage.cu, k.memoryId, k.offset, k.size);
  }
  frame.releases = 0;
  if (held) stage.vsapi->freeFrame(held);
}

void finishFrame(StageBase& stage, const VSFrame* frame, const ImportedFrame& imported,
                 uint64_t value) {
  for (int p = 0; p < imported.planes; ++p)
    stage.vk->setGPUPlaneProducer(frame, p, stage.timeline, value);
}

bool importPlanes(StageBase& stage, const VSFrame* frame, int maxPlanes, const char* waitLabel,
                  const char* shapeError, const char* exportLabel, ImportedFrame& out,
                  std::string& error) {
  out = ImportedFrame{};
  if (!bindContext(stage, error)) return false;
  char msg[512] = {};
  // Host wait on the frame's producers: a producer-pair wait alone does not make the writes visible
  // outside the device's own domain, which a cross-API read needs.
  if (stage.vk->waitGPUFrame(frame, msg, sizeof msg)) {
    error = msg[0] ? msg : waitLabel;
    return false;
  }
  const VSVideoFormat* format = stage.vsapi->getVideoFrameFormat(frame);
  const int available = format ? format->numPlanes : 0;
  // ImportedFrame stores three planes; a format with more planes cannot be imported here.
  if (available > 3 || maxPlanes > 3) {
    error = shapeError;
    return false;
  }
  const int planes = available < maxPlanes ? available : maxPlanes;
  if (planes < maxPlanes) {
    error = shapeError;
    return false;
  }
  for (int p = 0; p < planes; ++p) {
    VSVulkanExportedMemory e{};
    if (stage.vk->exportGPUPlane(frame, p, &e, msg, sizeof msg)) {
      error = msg[0] ? msg : exportLabel;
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
    // The export defines a plane as stride * height, so the pitch follows from the plane's size.
    out.plane[p].pitch = height > 0 ? int(e.size / size_t(height)) : 0;
    out.planes = p + 1;
  }
  // 借用的映射可能活到下一帧（归还被推迟到内核完成之后）：持一份帧引用，VS 才不会在
  // cuMemFree 之前把池块收回去。必须放在导出循环之后（planeExportable 要求新帧 refcount 为 1）。
  if (stage.vsapi && stage.vsapi->addFrameRef) out.held = stage.vsapi->addFrameRef(frame);
  updateReservation(stage, error);
  return true;
}

bool importFrame(StageBase& stage, const VSFrame* frame, ImportedFrame& out, std::string& error) {
  return importPlanes(stage, frame, 3, "waitGPUFrame failed", "the frame is not a 3-plane YUV frame",
                      "exportGPUPlane failed", out, error);
}

bool importOutput(StageBase& stage, VSFrame* out, ImportedFrame& planes, std::string& error) {
  planes = ImportedFrame{};
  if (!bindContext(stage, error)) return false;
  char msg[512] = {};
  const VSVideoFormat* format = stage.vsapi->getVideoFrameFormat(out);
  const int count = format ? format->numPlanes : 0;
  // ImportedFrame stores three planes; reject formats with more planes instead of overflowing it.
  if (count > 3) {
    error = "the output frame has more than 3 planes";
    return false;
  }
  for (int p = 0; p < count; ++p) {
    VSVulkanExportedMemory e{};
    if (stage.vk->exportGPUPlane(out, p, &e, msg, sizeof msg)) {
      error = msg[0] ? msg : "exportGPUPlane(output) failed";
      finishImports(stage, planes);
      return false;
    }
    vsgpu::PlaneImport imported{};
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
  // 同 importFrame：引用必须取在导出之后，否则新帧的 refcount 变成 2，导出被拒。
  if (stage.vsapi && stage.vsapi->addFrameRef) planes.held = stage.vsapi->addFrameRef(out);
  updateReservation(stage, error);
  return true;
}

bool copyFrame(StageBase& stage, const ImportedFrame& frame, VSFrame* out, std::string& error) {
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

bool publishOutput(StageBase& stage, VSFrame* out, std::string& error) {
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

namespace {

// Scene measurement constants, matching fg::measureScene (fg_scene.cpp).
constexpr int kStep = 4;
constexpr int kBins = 9;
constexpr double kMinCoverage = 0.05;

int subShift(int subsample) { return subsample >= 2 ? 1 : 0; }

// The 8-bit-unit chroma neutral level rgba_to_yuv adds: 128 for limited range, 127.5 for full range.
float chromaOutIn8(const fg::YuvQuant& quant) {
  return quant.chromaOutOffset * 255.0f / float(quant.maxValue);
}

}  // namespace

bool convertYuvToRgba(StageBase& stage, CUfunction kernel, const ImportedFrame& frame,
                      const fg::ColorFormat& format, CUdeviceptr target, bool eightBit,
                      std::string& error) {
  if (!bindContext(stage, error)) return false;
  if (!target) {
    error = "the RGBA source surface is null";
    return false;
  }
  if (frame.planes < 3) {
    error = "the source frame is not a 3-plane YUV frame";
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
  int inBytes = bytes, eight = eightBit ? 1 : 0;
  void* args[] = {&yp, &ypitch, &up, &upitch, &vp, &vpitch, &out, &outPitch, &width, &height,
                  &subX, &subY, &inBytes, &inTo8, &yOff, &yScale, &cOff, &cScale, &rv, &gu, &gv,
                  &bu, &eight};
  const unsigned bx = 32, by = 8;
  const CUresult rc = stage.cu.launchKernel(kernel, unsigned((width + bx - 1) / bx),
                                            unsigned((height + by - 1) / by), 1, bx, by, 1, 0,
                                            stage.stream, args, nullptr);
  if (rc != CUDA_SUCCESS) {
    error = std::string("cuLaunchKernel(yuv_to_rgba): ") + stage.cu.err(rc);
    return false;
  }
  return true;
}

bool convertRgbaToYuv(StageBase& stage, CUfunction kernel, CUdeviceptr source,
                      const ImportedFrame& planes, const fg::ColorFormat& format, bool eightBit,
                      std::string& error) {
  if (!bindContext(stage, error)) return false;
  if (!source) {
    error = "the RGBA output surface is null";
    return false;
  }
  if (planes.planes < 3) {
    error = "the output frame is not a 3-plane YUV frame";
    return false;
  }
  const fg::YuvQuant quant = fg::yuvQuant(format.bits, format.fullRange);
  const fg::YuvCoefficients co = fg::yuvCoefficients(format.matrix);
  const int bytes = format.bytesPerSample();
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
  int outBytes = bytes, eight = eightBit ? 1 : 0;
  float kr = co.kr, kb = co.kb;
  void* args[] = {&in, &inPitch, &yp, &ypitch, &up, &upitch, &vp, &vpitch, &width, &height,
                  &subX, &subY, &outBytes, &outFrom8, &kr, &kb, &yGain, &yOffset, &cGain,
                  &cOutOffset, &eight};
  const unsigned bx = 32, by = 8;
  const CUresult rc = stage.cu.launchKernel(kernel, unsigned((width + bx - 1) / bx),
                                            unsigned((height + by - 1) / by), 1, bx, by, 1, 0,
                                            stage.stream, args, nullptr);
  if (rc != CUDA_SUCCESS) {
    error = std::string("cuLaunchKernel(rgba_to_yuv): ") + stage.cu.err(rc);
    return false;
  }
  return true;
}

bool measurePair(StageBase& stage, CUfunction sceneMeasure, const ImportedFrame& a,
                 const ImportedFrame& b, const fg::ColorFormat& format, fg::SceneMeasure& out,
                 std::string& error) {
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
      sceneMeasure, unsigned((cols + bx - 1) / bx), unsigned((rows + by - 1) / by), 1, bx, by, 1, 0,
      stage.stream, args, nullptr);
  if (rc != CUDA_SUCCESS) {
    error = std::string("cuLaunchKernel(scene_measure): ") + stage.cu.err(rc);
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
  const double nSamples = double(cols) * double(rows);
  const double meanA = double(host.sumA) / nSamples;
  const double meanB = double(host.sumB) / nSamples;
  const double varA = (std::max)(0.0, double(host.sumA2) / nSamples - meanA * meanA);
  const double varB = (std::max)(0.0, double(host.sumB2) / nSamples - meanB * meanB);
  const double stdA = std::sqrt(varA);
  const double stdB = std::sqrt(varB);
  const double cov = double(host.sumAB) / nSamples - meanA * meanB;
  out.mae = double(host.sumAbsDiff) / nSamples;
  out.whiteFlash = fg::isWhiteFlash(meanA, stdA) || fg::isWhiteFlash(meanB, stdB);
  if (stdA < 1e-6 || stdB < 1e-6)
    out.corr = std::fabs(meanA - meanB) < 1e-6 ? 1.0 : 0.0;
  else
    out.corr = std::clamp(cov / (stdA * stdB), -1.0, 1.0);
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

bool createTimelineSemaphore(StageBase& stage, std::string& error) {
  char msg[512] = {};
  stage.timeline = stage.vk->createGPUTimeline(stage.core, msg, sizeof msg);
  if (!stage.timeline) {
    error = msg[0] ? msg : "createGPUTimeline failed";
    return false;
  }
  VSVulkanExportedSemaphore exp{};
  if (stage.vk->exportGPUSemaphore(stage.core, stage.vk->getGPUTimelineSemaphore(stage.timeline),
                                   &exp, msg, sizeof msg)) {
    error = msg[0] ? msg : "exportGPUSemaphore(timeline) failed";
    return false;
  }
  CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC hd{};
  hd.type = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_WIN32;
  hd.handle.win32.handle = reinterpret_cast<void*>(exp.handle);
  const CUresult rc = stage.cu.importExternalSemaphore(&stage.sem, &hd);
  CloseHandle(reinterpret_cast<HANDLE>(exp.handle));
  if (rc != CUDA_SUCCESS) {
    error = std::string("import timeline semaphore: ") + stage.cu.err(rc);
    return false;
  }
  return true;
}

bool createMeasureBuffer(StageBase& stage, std::string& error) {
  if (stage.cu.memAlloc(&stage.measure, sizeof(VfgGpuMeasure)) != CUDA_SUCCESS) {
    error = "cuMemAlloc(measure) failed";
    return false;
  }
  return true;
}

bool reserveStageMemory(StageBase& stage, std::string& error) {
  char msg[512] = {};
  stage.reservation = stage.vk->reserveGPUMemory(stage.core, 0, msg, sizeof msg);
  if (!stage.reservation) {
    error = msg[0] ? msg : "reserveGPUMemory failed";
    return false;
  }
  return true;
}

void beginDestroy(StageBase& stage) {
  if (stage.ctx) stage.cu.ctxSetCurrent(stage.ctx);
  // cuMemFree 要求映射上没有在飞访问：帧路径只靠外部信号量做 GPU 侧同步，主机侧从不同步，
  // 所以在归还映射（clear 里的 cuMemFree）之前先把这条流排空。teardown 点等一次没有代价。
  if (stage.stream) stage.cu.streamSynchronize(stage.stream);
  // 延迟归还的映射还在队里等事件；流已经排空，所以每一笔都已完成。必须先还再 clear：
  // clear 会把整个导入表拆掉，之后再按旧键 releaseOne 就是在动已释放的映射。
  drainAllPending(stage);
  destroyPendingEvents(stage);
}

void destroyStageBase(StageBase& stage) {
  stage.imports.clear(stage.cu);
  if (stage.reservation) {
    stage.vk->updateGPUMemoryReservation(stage.reservation, 0);
    stage.vk->releaseGPUMemoryReservation(stage.reservation);
    stage.reservation = nullptr;
  }
  if (stage.sem) stage.cu.destroyExternalSemaphore(stage.sem);
  stage.sem = nullptr;
  if (stage.stream) stage.cu.streamDestroy(stage.stream);
  stage.stream = nullptr;
  if (stage.timeline) stage.vk->freeGPUTimeline(stage.timeline);
  stage.timeline = nullptr;
  if (stage.measure) stage.cu.memFree(stage.measure);
  stage.measure = 0;
}

}  // namespace gpu
}  // namespace fg
