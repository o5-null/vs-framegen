#include "vsgpu_detect.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include "common/fg_scene.h"
#include "common/yuv.h"

namespace vsgpu {

bool DetectAsync::init(Cu& cu, Imports& imports, Semaphores& sems, Kernels& kernels, CUstream stream,
                       const VSAPI* vsapi, const VSVULKANAPI* vk, VSCore* core,
                       const VSVideoInfo& srcVi, float sceneThreshold, float cadenceThreshold,
                       std::string& error) {
  cu_ = &cu;
  imports_ = &imports;
  sems_ = &sems;
  kernels_ = &kernels;
  stream_ = stream;
  vsapi_ = vsapi;
  vk_ = vk;
  core_ = core;
  vi_ = srcVi;
  sceneThreshold_ = sceneThreshold;
  cadenceThreshold_ = cadenceThreshold;

  for (int s = 0; s < kSlots; ++s) slots_[s] = Slot{};
  outcomes_.clear();

  if (!cu.memAlloc) {
    error = "cuMemAlloc unavailable";
    return false;
  }
  if (!cu.memHostAlloc) {
    error = "cuMemHostAlloc unavailable";
    destroy(cu, imports, vsapi);
    return false;
  }
  if (!cu.eventCreate) {
    error = "cuEventCreate unavailable";
    destroy(cu, imports, vsapi);
    return false;
  }
  for (int s = 0; s < kSlots; ++s) {
    Slot& sl = slots_[s];
    if (cu.memAlloc(&sl.dev, sizeof(VfgGpuMeasure)) != CUDA_SUCCESS) {
      sl.dev = 0;
      error = "cuMemAlloc(measure) failed";
      destroy(cu, imports, vsapi);
      return false;
    }
    if (cu.memHostAlloc(reinterpret_cast<void**>(&sl.host), sizeof(VfgGpuMeasure), 0) !=
        CUDA_SUCCESS) {
      sl.host = nullptr;
      error = "cuMemHostAlloc(measure) failed";
      destroy(cu, imports, vsapi);
      return false;
    }
    if (cu.eventCreate(&sl.event, CU_EVENT_DISABLE_TIMING) != CUDA_SUCCESS) {
      sl.event = nullptr;
      error = "cuEventCreate(measure) failed";
      destroy(cu, imports, vsapi);
      return false;
    }
  }
  ready_ = true;
  return true;
}

void DetectAsync::destroy(Cu& cu, Imports& imports, const VSAPI* vsapi) {
  // Be safe even if called from an init failure path: fields may be partially populated.
  cu_ = &cu;
  imports_ = &imports;
  if (vsapi) vsapi_ = vsapi;
  bool hadPending = false;
  for (int s = 0; s < kSlots; ++s) {
    Slot& sl = slots_[s];
    if (sl.pending.valid) {
      if (sl.event && cu.eventSynchronize) cu.eventSynchronize(sl.event);
      hadPending = true;
    }
  }
  if (hadPending && stream_ && cu.streamSynchronize) cu.streamSynchronize(stream_);
  for (int s = 0; s < kSlots; ++s) {
    Slot& sl = slots_[s];
    if (sl.pending.valid) cleanupPending(s);
    if (sl.event && cu.eventDestroy) cu.eventDestroy(sl.event);
    sl.event = nullptr;
    if (sl.host && cu.memFreeHost) cu.memFreeHost(sl.host);
    sl.host = nullptr;
    if (sl.dev && cu.memFree) cu.memFree(sl.dev);
    sl.dev = 0;
  }
  outcomes_.clear();
  ready_ = false;
}

bool DetectAsync::importPlane(const VSVulkanExportedMemory& e, int planeHeight, PlaneRef& out,
                              std::string& error) {
  PlaneImport pi{};
  if (!imports_->get(*cu_, e, pi, error)) return false;
  out.base = pi.ptr + static_cast<CUdeviceptr>(e.offset);
  out.pitch = planeHeight > 0 ? static_cast<int>(e.size / planeHeight) : 0;
  out.memoryId = e.memoryId;
  out.importOffset = e.offset;
  out.importSize = e.size;
  return true;
}

void DetectAsync::releasePlaneNoSync(PlaneRef& p) {
  if (!p.memoryId) return;
  const uint64_t id = p.memoryId;
  const uint64_t off = p.importOffset;
  const uint64_t sz = p.importSize;
  p.memoryId = 0;
  if (imports_) imports_->releaseOne(*cu_, id, off, sz);
}

void DetectAsync::cleanupPending(int slot) {
  Pending& p = slots_[slot].pending;
  if (!p.valid) return;
  releasePlaneNoSync(p.pa);
  releasePlaneNoSync(p.pb);
  if (vsapi_) {
    if (p.fa) vsapi_->freeFrame(p.fa);
    if (p.fb) vsapi_->freeFrame(p.fb);
  }
  p = Pending{};
}

int DetectAsync::findPendingSlot(int index) const {
  for (int s = 0; s < kSlots; ++s) {
    if (slots_[s].pending.valid && slots_[s].pending.index == index) return s;
  }
  return -1;
}

int DetectAsync::oldestPendingSlot() const {
  int best = -1;
  for (int s = 0; s < kSlots; ++s) {
    if (!slots_[s].pending.valid) continue;
    if (best < 0 || slots_[s].pending.index < slots_[best].pending.index) best = s;
  }
  return best;
}

bool DetectAsync::completeSlot(int slot, std::string& error) {
  Slot& sl = slots_[slot];
  if (!sl.pending.valid) return true;
  const CUresult rc = cu_->eventSynchronize(sl.event);
  if (rc != CUDA_SUCCESS) {
    error = std::string("cuEventSynchronize(measure): ") + cu_->err(rc);
    if (stream_ && cu_->streamSynchronize) cu_->streamSynchronize(stream_);
    cleanupPending(slot);
    return false;
  }
  VfgGpuMeasure m{};
  std::memcpy(&m, sl.host, sizeof(m));
  const DetectOutcome out = reduce(m, sl.pending.cols, sl.pending.rows);
  outcomes_[sl.pending.index] = out;
  while (outcomes_.size() > kMaxOutcomes) outcomes_.erase(outcomes_.begin());
  cleanupPending(slot);
  return true;
}

bool DetectAsync::acquireFreeSlot(int requestIndex, int& slot, std::string& error) {
  for (int s = 0; s < kSlots; ++s) {
    if (!slots_[s].pending.valid) {
      slot = s;
      return true;
    }
  }
  // Both slots are occupied (unusual out-of-order request or nested prefetch).
  // Prefer evicting a stale future index (backward seek); otherwise complete the
  // oldest pending pair so its outcome is preserved and the slot can be reused.
  int victim = -1;
  for (int s = 0; s < kSlots; ++s) {
    if (!slots_[s].pending.valid) continue;
    if (slots_[s].pending.index > requestIndex &&
        (victim < 0 || slots_[s].pending.index > slots_[victim].pending.index)) {
      victim = s;
    }
  }
  if (victim < 0) victim = oldestPendingSlot();
  if (victim < 0) {
    error = "no detect slot available";
    return false;
  }
  if (!completeSlot(victim, error)) return false;
  slot = victim;
  return true;
}

bool DetectAsync::waitInput(const VSFrame* in, int planes, std::string& error) {
  for (int p = 0; p < planes; p++) {
    VSVulkanPlaneInfo pi{};
    if (vk_->getGPUPlane(in, p, &pi)) {
      error = "getGPUPlane(input) failed";
      return false;
    }
    if (!pi.readySemaphore) continue;
    CUexternalSemaphore sem = nullptr;
    if (!sems_->get(*cu_, vk_, core_, pi.readySemaphore, sem, error)) return false;
    CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS wp{};
    wp.params.fence.value = pi.readyValue;
    wp.flags = 0;
    CUexternalSemaphore list[1] = {sem};
    const CUresult rc = cu_->waitExternalSemaphoresAsync(list, &wp, 1, stream_);
    if (rc != CUDA_SUCCESS) {
      error = std::string("cuWaitExternalSemaphoresAsync: ") + cu_->err(rc);
      return false;
    }
  }
  return true;
}

DetectOutcome DetectAsync::reduce(const VfgGpuMeasure& m, int cols, int rows) const {
  DetectOutcome out{};
  // Same arithmetic as fg::measureScene and fg::gpu::measurePair: the kernel produced the pieces
  // (orientation histograms plus the luma sums for the corr/mae fallback), the host decides with
  // them so the GPU_SCENE node matches the CPU and resident-filter cut criteria.
  fg::SceneMeasure measure;
  measure.blockMax = m.blockMax;
  const double nSamples = double(cols) * double(rows);
  const double meanA = double(m.sumA) / nSamples;
  const double meanB = double(m.sumB) / nSamples;
  const double varA = (std::max)(0.0, double(m.sumA2) / nSamples - meanA * meanA);
  const double varB = (std::max)(0.0, double(m.sumB2) / nSamples - meanB * meanB);
  const double stdA = std::sqrt(varA);
  const double stdB = std::sqrt(varB);
  const double cov = double(m.sumAB) / nSamples - meanA * meanB;
  measure.mae = double(m.sumAbsDiff) / nSamples;
  measure.whiteFlash = fg::isWhiteFlash(meanA, stdA) || fg::isWhiteFlash(meanB, stdB);
  if (stdA < 1e-6 || stdB < 1e-6)
    measure.corr = std::fabs(meanA - meanB) < 1e-6 ? 1.0 : 0.0;
  else
    measure.corr = std::clamp(cov / (stdA * stdB), -1.0, 1.0);
  const int sampleCount = (cols - 1) * (rows - 1);
  double totalA = 0.0, totalB = 0.0;
  for (int i = 0; i < 9; ++i) {
    totalA += m.histA[i];
    totalB += m.histB[i];
  }
  if (sampleCount > 0 && m.coverA >= 0.05 * sampleCount && m.coverB >= 0.05 * sampleCount &&
      totalA > 1e-8 && totalB > 1e-8) {
    double distance = 0.0;
    for (int i = 0; i < 9; ++i)
      distance += std::fabs(m.histA[i] / totalA - m.histB[i] / totalB);
    measure.hog = 0.5 * distance;
  }
  out.cut = fg::sceneCutFromMeasure(measure, double(sceneThreshold_));
  out.cutByFallback = out.cut && measure.hog < double(sceneThreshold_);
  out.mae = float(measure.mae);
  out.blockMax = m.blockMax;
  return out;
}

bool DetectAsync::launch(int index, const VSFrame* a, const VSFrame* b, std::string& error) {
  if (!ready_) {
    error = "detect async not initialized";
    return false;
  }
  if (!a || !b) {
    error = "null frame passed to launch";
    return false;
  }
  // Prefetch and synchronous fallback can race to launch the same pair; keep the in-flight one.
  if (hasOutcome(index) || findPendingSlot(index) >= 0) return true;

  const VSVideoInfo& vi = vi_;
  const int w = vi.width;
  const int h = vsapi_->getFrameHeight(a, 0);
  constexpr int step = 4;
  const int cols = (w + step - 1) / step;
  const int rows = (h + step - 1) / step;
  if (w <= 0 || h <= 0 || cols < 3 || rows < 3) {
    outcomes_[index] = DetectOutcome{};
    return true;
  }

  int slot = -1;
  if (!acquireFreeSlot(index, slot, error)) return false;
  Slot& sl = slots_[slot];
  sl.pending = Pending{};

  char msg[512] = {};
  VSVulkanExportedMemory ea{}, eb{};
  if (vk_->exportGPUPlane(a, 0, &ea, msg, sizeof msg)) {
    error = msg[0] ? msg : "exportGPUPlane(a) failed";
    return false;
  }
  if (vk_->exportGPUPlane(b, 0, &eb, msg, sizeof msg)) {
    CloseHandle(reinterpret_cast<HANDLE>(ea.handle));
    error = msg[0] ? msg : "exportGPUPlane(b) failed";
    return false;
  }

  PlaneRef pa{}, pb{};
  if (!importPlane(ea, h, pa, error)) {
    // imports.get closed ea.handle on failure; eb.handle has not been handed to it yet.
    CloseHandle(reinterpret_cast<HANDLE>(eb.handle));
    return false;
  }
  if (!importPlane(eb, h, pb, error)) {
    releasePlaneNoSync(pa);
    return false;
  }

  auto abort = [&]() {
    if (cu_->streamSynchronize && stream_) cu_->streamSynchronize(stream_);
    releasePlaneNoSync(pa);
    releasePlaneNoSync(pb);
  };

  if (!waitInput(a, 1, error) || !waitInput(b, 1, error)) {
    abort();
    return false;
  }

  // Luma normalization matches fg_scene.cpp and the previous synchronous path.
  int err = 0;
  const bool full =
      vsapi_->mapGetInt(vsapi_->getFramePropertiesRO(a), "_Range", 0, &err) == 1 && err == 0;
  const fg::YuvQuant quant = fg::yuvQuant(vi.format.bitsPerSample, full);

  if (cu_->memsetD8Async(sl.dev, 0, sizeof(VfgGpuMeasure), stream_) != CUDA_SUCCESS) {
    error = "cuMemsetD8Async(measure) failed";
    abort();
    return false;
  }
  const unsigned char* ya = reinterpret_cast<const unsigned char*>(pa.base);
  const unsigned char* yb = reinterpret_cast<const unsigned char*>(pb.base);
  int yaPitch = pa.pitch, ybPitch = pb.pitch;
  int wi = w, hi = h, bytesv = vi.format.bytesPerSample, stepv = step;
  float lumaOffset = quant.lumaOffset, lumaScale = quant.lumaScale;
  VfgGpuMeasure* target = reinterpret_cast<VfgGpuMeasure*>(sl.dev);
  void* args[] = {(void*)&ya,     (void*)&yaPitch,   (void*)&yb,         (void*)&ybPitch,
                  (void*)&wi,     (void*)&hi,        (void*)&bytesv,     (void*)&stepv,
                  (void*)&lumaOffset, (void*)&lumaScale, (void*)&target};
  const unsigned bx = 16, by = 16;
  const CUresult rc = cu_->launchKernel(
      kernels_->sceneMeasure, unsigned((cols + bx - 1) / bx), unsigned((rows + by - 1) / by), 1,
      bx, by, 1, 0, stream_, args, nullptr);
  if (rc != CUDA_SUCCESS) {
    error = std::string("cuLaunchKernel(scene_measure): ") + cu_->err(rc);
    abort();
    return false;
  }

  CUDA_MEMCPY2D cp{};
  cp.srcMemoryType = CU_MEMORYTYPE_DEVICE;
  cp.srcDevice = sl.dev;
  cp.srcPitch = sizeof(VfgGpuMeasure);
  cp.dstMemoryType = CU_MEMORYTYPE_HOST;
  cp.dstHost = sl.host;  // page-locked: the copy is really asynchronous
  cp.dstPitch = sizeof(VfgGpuMeasure);
  cp.WidthInBytes = sizeof(VfgGpuMeasure);
  cp.Height = 1;
  if (cu_->memcpy2DAsync(&cp, stream_) != CUDA_SUCCESS) {
    error = "cuMemcpy2DAsync(measure) failed";
    abort();
    return false;
  }
  if (cu_->eventRecord(sl.event, stream_) != CUDA_SUCCESS) {
    error = "cuEventRecord(measure) failed";
    abort();
    return false;
  }

  sl.pending = Pending{};
  sl.pending.valid = true;
  sl.pending.index = index;
  sl.pending.fa = vsapi_->addFrameRef(a);
  sl.pending.fb = vsapi_->addFrameRef(b);
  sl.pending.pa = pa;
  sl.pending.pb = pb;
  sl.pending.cols = cols;
  sl.pending.rows = rows;
  return true;
}

bool DetectAsync::finishIndex(int index, std::string& error) {
  const int s = findPendingSlot(index);
  if (s < 0) return true;
  return completeSlot(s, error);
}

bool DetectAsync::finishPending(std::string& error) {
  const int s = oldestPendingSlot();
  if (s < 0) return true;
  return completeSlot(s, error);
}

bool DetectAsync::hasPending() const { return oldestPendingSlot() >= 0; }

int DetectAsync::pendingIndex() const {
  const int s = oldestPendingSlot();
  return s >= 0 ? slots_[s].pending.index : -1;
}

bool DetectAsync::hasPendingFor(int index) const { return findPendingSlot(index) >= 0; }

bool DetectAsync::getOutcome(int index, DetectOutcome& out) const {
  auto it = outcomes_.find(index);
  if (it == outcomes_.end()) return false;
  out = it->second;
  return true;
}

bool DetectAsync::hasOutcome(int index) const {
  return outcomes_.find(index) != outcomes_.end();
}

void DetectAsync::pruneBefore(int index) {
  for (auto it = outcomes_.begin(); it != outcomes_.end();) {
    if (it->first < index)
      it = outcomes_.erase(it);
    else
      ++it;
  }
}

}  // namespace vsgpu
