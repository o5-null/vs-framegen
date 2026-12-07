// VapourSynth R82 GPU 驻留零拷贝试点。
//
// 过滤器 vsgpucopy.Copy：输入 GPU 驻留帧，逐平面通过 Vulkan/CUDA 外部内存互操作复制到一个新的
// GPU 驻留帧，两端都不下载到 CPU。
//
// 与首版的差别（性能向）：
//   * 按 memoryId 缓存 CUDA 外部内存导入，不再每帧 import/CloseHandle；
//   * 输入平面用 VS 的 readySemaphore（导出成 CUDA 外部信号量）在流上等待，不再用
//     waitGPUFrame 做主机往返；
//   * 输出用自建 GPUTimeline，CUDA 在同一个流上 signal 之后才 setGPUPlaneProducer，
//     core 侧等的是真正的 GPU 完成点。
#include <windows.h>
#include <cuda.h>
#include <vulkan/vulkan.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>

#include "VapourSynth4.h"
#include "VSConstants4.h"
#include "VSHelper4.h"
#include "VSVulkan4.h"

namespace {

#define PKG_NS "vsgpucopy"
#define MAX_IMPORTS 48

struct Cu {
  HMODULE lib = nullptr;
  CUresult (*init)(unsigned) = nullptr;
  CUresult (*deviceGetCount)(int*) = nullptr;
  CUresult (*deviceGet)(CUdevice*, int) = nullptr;
  CUresult (*deviceGetUuid)(CUuuid*, CUdevice) = nullptr;
  CUresult (*primaryCtxRetain)(CUcontext*, CUdevice) = nullptr;
  CUresult (*ctxSetCurrent)(CUcontext) = nullptr;
  CUresult (*streamCreate)(CUstream*, unsigned) = nullptr;
  CUresult (*streamDestroy)(CUstream) = nullptr;
  CUresult (*importExternalMemory)(CUexternalMemory*, const CUDA_EXTERNAL_MEMORY_HANDLE_DESC*) = nullptr;
  CUresult (*externalMemoryGetMappedBuffer)(CUdeviceptr*, CUexternalMemory,
                                            const CUDA_EXTERNAL_MEMORY_BUFFER_DESC*) = nullptr;
  CUresult (*destroyExternalMemory)(CUexternalMemory) = nullptr;
  CUresult (*importExternalSemaphore)(CUexternalSemaphore*,
                                      const CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC*) = nullptr;
  CUresult (*destroyExternalSemaphore)(CUexternalSemaphore) = nullptr;
  CUresult (*signalExternalSemaphoresAsync)(const CUexternalSemaphore*,
                                            const CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS*, unsigned,
                                            CUstream) = nullptr;
  CUresult (*waitExternalSemaphoresAsync)(const CUexternalSemaphore*,
                                          const CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS*, unsigned,
                                          CUstream) = nullptr;
  CUresult (*memcpy2DAsync)(const CUDA_MEMCPY2D*, CUstream) = nullptr;
  CUresult (*getErrorName)(CUresult, const char**) = nullptr;

  bool load() {
    if (lib) return true;
    lib = LoadLibraryW(L"nvcuda.dll");
    if (!lib) return false;
    auto sym = [&](auto& fn, const char* name, const char* alt = nullptr) {
      FARPROC p = GetProcAddress(lib, name);
      if (!p && alt) p = GetProcAddress(lib, alt);
      fn = reinterpret_cast<std::decay_t<decltype(fn)>>(p);
      return fn != nullptr;
    };
    bool ok = true;
    ok &= sym(init, "cuInit");
    ok &= sym(deviceGetCount, "cuDeviceGetCount");
    ok &= sym(deviceGet, "cuDeviceGet");
    ok &= sym(deviceGetUuid, "cuDeviceGetUuid", "cuDeviceGetUuid_v2");
    ok &= sym(primaryCtxRetain, "cuDevicePrimaryCtxRetain");
    ok &= sym(ctxSetCurrent, "cuCtxSetCurrent", "cuCtxSetCurrent_v2");
    ok &= sym(streamCreate, "cuStreamCreate");
    ok &= sym(streamDestroy, "cuStreamDestroy_v2", "cuStreamDestroy");
    ok &= sym(importExternalMemory, "cuImportExternalMemory");
    ok &= sym(externalMemoryGetMappedBuffer, "cuExternalMemoryGetMappedBuffer");
    ok &= sym(destroyExternalMemory, "cuDestroyExternalMemory");
    ok &= sym(importExternalSemaphore, "cuImportExternalSemaphore");
    ok &= sym(destroyExternalSemaphore, "cuDestroyExternalSemaphore");
    ok &= sym(signalExternalSemaphoresAsync, "cuSignalExternalSemaphoresAsync");
    ok &= sym(waitExternalSemaphoresAsync, "cuWaitExternalSemaphoresAsync");
    ok &= sym(memcpy2DAsync, "cuMemcpy2DAsync_v2", "cuMemcpy2DAsync");
    ok &= sym(getErrorName, "cuGetErrorName");
    return ok;
  }

  const char* err(CUresult rc) {
    const char* name = nullptr;
    return (getErrorName && getErrorName(rc, &name) == 0 && name) ? name : "CUDA error";
  }
};

struct PlaneImport {
  CUexternalMemory mem = nullptr;
  CUdeviceptr ptr = 0;
  size_t size = 0;
};

struct Data {
  const VSAPI* vsapi = nullptr;
  const VSVULKANAPI* vk = nullptr;
  VSCore* core = nullptr;
  VSNode* src = nullptr;
  VSVideoInfo vi{};
  Cu cu;
  CUcontext ctx = nullptr;
  CUstream stream = nullptr;
  VSGPUTimeline* timeline = nullptr;
  CUexternalSemaphore outSem = nullptr;
  uint64_t timelineValue = 0;
  std::unordered_map<uint64_t, PlaneImport> imports;       // key: memoryId
  std::unordered_map<uint64_t, CUexternalSemaphore> sems;  // key: (uintptr_t)VkSemaphore
  bool ready = false;
  char initError[512] = {};
};

bool cudaDeviceFor(Data& d, VkPhysicalDevice phys, CUdevice& out, std::string& error) {
  VkPhysicalDeviceIDProperties ids{};
  ids.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
  VkPhysicalDeviceProperties2 props{};
  props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  props.pNext = &ids;
  vkGetPhysicalDeviceProperties2(phys, &props);

  int count = 0;
  if (d.cu.deviceGetCount(&count) != CUDA_SUCCESS || count <= 0) {
    error = "cuDeviceGetCount failed";
    return false;
  }
  for (int i = 0; i < count; i++) {
    CUdevice dev{};
    CUuuid uuid{};
    if (d.cu.deviceGet(&dev, i) != CUDA_SUCCESS) continue;
    if (d.cu.deviceGetUuid(&uuid, dev) != CUDA_SUCCESS) continue;
    if (memcmp(uuid.bytes, ids.deviceUUID, 16) == 0) {
      out = dev;
      return true;
    }
  }
  error = "no CUDA device matches the Vulkan device UUID";
  return false;
}

/* 把 VS 的时间线信号量导入 CUDA，按 VkSemaphore 指针缓存 */
bool importSemaphore(Data& d, VkSemaphore sem, CUexternalSemaphore& out, std::string& error) {
  const uint64_t key = reinterpret_cast<uintptr_t>(sem);
  auto it = d.sems.find(key);
  if (it != d.sems.end()) {
    out = it->second;
    return true;
  }
  if (d.sems.size() >= MAX_IMPORTS) {
    for (auto& kv : d.sems) d.cu.destroyExternalSemaphore(kv.second);
    d.sems.clear();
  }
  VSVulkanExportedSemaphore exp{};
  char msg[512] = {};
  if (d.vk->exportGPUSemaphore(d.core, sem, &exp, msg, sizeof msg)) {
    error = msg[0] ? msg : "exportGPUSemaphore failed";
    return false;
  }
  CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC hd{};
  hd.type = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_WIN32;
  hd.handle.win32.handle = reinterpret_cast<void*>(exp.handle);
  hd.flags = 0;
  CUresult rc = d.cu.importExternalSemaphore(&out, &hd);
  CloseHandle(reinterpret_cast<HANDLE>(exp.handle));
  if (rc != CUDA_SUCCESS) {
    error = std::string("cuImportExternalSemaphore: ") + d.cu.err(rc);
    return false;
  }
  d.sems.emplace(key, out);
  return true;
}

/* 导入平面显存（按 memoryId 缓存） */
bool planePtr(Data& d, const VSVulkanExportedMemory& e, PlaneImport& out, std::string& error) {
  auto it = d.imports.find(e.memoryId);
  if (it != d.imports.end() && it->second.size >= e.size) {
    out = it->second;
    return true;
  }
  if (d.imports.size() >= MAX_IMPORTS) {
    for (auto& kv : d.imports) d.cu.destroyExternalMemory(kv.second.mem);
    d.imports.clear();
  }
  PlaneImport pi{};
  CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd{};
  hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32;
  hd.handle.win32.handle = reinterpret_cast<void*>(e.handle);
  hd.size = e.memorySize;
  hd.flags = 0;
  CUresult rc = d.cu.importExternalMemory(&pi.mem, &hd);
  if (rc != CUDA_SUCCESS) {
    error = std::string("cuImportExternalMemory: ") + d.cu.err(rc);
    return false;
  }
  CUDA_EXTERNAL_MEMORY_BUFFER_DESC bd{};
  bd.offset = 0;
  bd.size = e.memorySize;
  bd.flags = 0;
  rc = d.cu.externalMemoryGetMappedBuffer(&pi.ptr, pi.mem, &bd);
  if (rc != CUDA_SUCCESS) {
    error = std::string("cuExternalMemoryGetMappedBuffer: ") + d.cu.err(rc);
    d.cu.destroyExternalMemory(pi.mem);
    return false;
  }
  pi.size = e.memorySize;
  d.imports.emplace(e.memoryId, pi);
  out = pi;
  return true;
}

bool initCuda(Data& d, std::string& error) {
  if (!d.cu.load()) {
    error = "nvcuda.dll not loadable";
    return false;
  }
  if (d.cu.init(0) != CUDA_SUCCESS) {
    error = "cuInit failed";
    return false;
  }
  VSVulkanCoreHandles handles{};
  char msg[512] = {};
  if (d.vk->getVulkanHandles(d.core, &handles, msg, sizeof msg)) {
    error = std::string("getVulkanHandles: ") + msg;
    return false;
  }
  CUdevice dev{};
  if (!cudaDeviceFor(d, handles.physicalDevice, dev, error)) return false;
  if (d.cu.primaryCtxRetain(&d.ctx, dev) != CUDA_SUCCESS) {
    error = "cuDevicePrimaryCtxRetain failed";
    return false;
  }
  if (d.cu.ctxSetCurrent(d.ctx) != CUDA_SUCCESS) {
    error = "cuCtxSetCurrent failed";
    return false;
  }
  if (d.cu.streamCreate(&d.stream, CU_STREAM_NON_BLOCKING) != CUDA_SUCCESS) {
    error = "cuStreamCreate failed";
    return false;
  }

  d.timeline = d.vk->createGPUTimeline(d.core, msg, sizeof msg);
  if (!d.timeline) {
    error = msg[0] ? msg : "createGPUTimeline failed";
    return false;
  }
  VSVulkanExportedSemaphore exp{};
  if (d.vk->exportGPUSemaphore(d.core, d.vk->getGPUTimelineSemaphore(d.timeline), &exp, msg,
                               sizeof msg)) {
    error = msg[0] ? msg : "exportGPUSemaphore(timeline) failed";
    return false;
  }
  CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC hd{};
  hd.type = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_WIN32;
  hd.handle.win32.handle = reinterpret_cast<void*>(exp.handle);
  hd.flags = 0;
  CUresult rc = d.cu.importExternalSemaphore(&d.outSem, &hd);
  CloseHandle(reinterpret_cast<HANDLE>(exp.handle));
  if (rc != CUDA_SUCCESS) {
    error = std::string("import timeline semaphore: ") + d.cu.err(rc);
    return false;
  }
  d.ready = true;
  return true;
}

const VSFrame* VS_CC getFrame(int n, int activationReason, void* instanceData, void** frameData,
                              VSFrameContext* frameCtx, VSCore* core, const VSAPI* vsapi) {
  auto* d = static_cast<Data*>(instanceData);
  (void)frameData;
  (void)core;

  if (activationReason == arInitial) {
    vsapi->requestFrameFilter(n, d->src, frameCtx);
    return nullptr;
  }
  if (activationReason != arAllFramesReady) return nullptr;
  if (!d->ready) {
    vsapi->setFilterError(d->initError, frameCtx);
    return nullptr;
  }
  /* CUDA 上下文是线程局部的：VS 工作线程不固定，每次取帧都要绑一次 */
  if (d->cu.ctxSetCurrent(d->ctx) != CUDA_SUCCESS) {
    vsapi->setFilterError("cuCtxSetCurrent failed", frameCtx);
    return nullptr;
  }

  const VSVideoInfo& vi = d->vi;
  char msg[512] = {};

  const VSFrame* in =
      d->vk->getExportableFrameFilter(n, d->src, frameCtx, msg, sizeof msg);
  if (!in) {
    vsapi->setFilterError(msg[0] ? msg : "getExportableFrameFilter failed", frameCtx);
    return nullptr;
  }

  VSFrame* out = d->vk->newGPUVideoFrame(&vi.format, vi.width, vi.height, in, core);
  if (!out) {
    vsapi->setFilterError("newGPUVideoFrame failed", frameCtx);
    return nullptr;
  }

  /* 输入：导出 -> 导入 -> 流上等 readyValue */
  for (int p = 0; p < vi.format.numPlanes; p++) {
    VSVulkanPlaneInfo pi{};
    if (d->vk->getGPUPlane(in, p, &pi)) {
      vsapi->setFilterError("getGPUPlane(input) failed", frameCtx);
      return nullptr;
    }
    if (pi.readySemaphore) {
      CUexternalSemaphore sem = nullptr;
      std::string error;
      if (!importSemaphore(*d, pi.readySemaphore, sem, error)) {
        vsapi->setFilterError(error.c_str(), frameCtx);
        return nullptr;
      }
      CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS wp{};
      wp.params.fence.value = pi.readyValue;
      wp.flags = 0;
      CUexternalSemaphore waitList[1] = {sem};
      CUresult rc = d->cu.waitExternalSemaphoresAsync(waitList, &wp, 1, d->stream);
      if (rc != CUDA_SUCCESS) {
        vsapi->setFilterError((std::string("cuWaitExternalSemaphoresAsync: ") + d->cu.err(rc)).c_str(),
                              frameCtx);
        return nullptr;
      }
    }
  }

  /* 逐平面拷贝，输出平面导入后缓存起来 */
  for (int p = 0; p < vi.format.numPlanes; p++) {
    VSVulkanExportedMemory ein{}, eout{};
    if (d->vk->exportGPUPlane(in, p, &ein, msg, sizeof msg)) {
      vsapi->setFilterError(msg[0] ? msg : "exportGPUPlane(input) failed", frameCtx);
      return nullptr;
    }
    if (d->vk->exportGPUPlane(out, p, &eout, msg, sizeof msg)) {
      CloseHandle(reinterpret_cast<HANDLE>(ein.handle));
      vsapi->setFilterError(msg[0] ? msg : "exportGPUPlane(output) failed", frameCtx);
      return nullptr;
    }

    PlaneImport pin{}, pout{};
    std::string error;
    bool ok = planePtr(*d, ein, pin, error) && planePtr(*d, eout, pout, error);
    CloseHandle(reinterpret_cast<HANDLE>(ein.handle));
    CloseHandle(reinterpret_cast<HANDLE>(eout.handle));
    if (!ok) {
      vsapi->setFilterError(error.c_str(), frameCtx);
      return nullptr;
    }

    const int planeHeight = p == 0 ? vi.height : (vi.height + 1) / 2;
    const size_t inPitch = static_cast<size_t>(ein.size / planeHeight);
    const size_t outPitch = static_cast<size_t>(eout.size / planeHeight);
    CUDA_MEMCPY2D cp{};
    cp.srcMemoryType = CU_MEMORYTYPE_DEVICE;
    cp.srcDevice = pin.ptr + static_cast<CUdeviceptr>(ein.offset);
    cp.srcPitch = inPitch;
    cp.dstMemoryType = CU_MEMORYTYPE_DEVICE;
    cp.dstDevice = pout.ptr + static_cast<CUdeviceptr>(eout.offset);
    cp.dstPitch = outPitch;
    cp.WidthInBytes = inPitch < outPitch ? inPitch : outPitch;
    cp.Height = static_cast<size_t>(planeHeight);
    CUresult rc = d->cu.memcpy2DAsync(&cp, d->stream);
    if (rc != CUDA_SUCCESS) {
      vsapi->setFilterError((std::string("cuMemcpy2DAsync: ") + d->cu.err(rc)).c_str(), frameCtx);
      return nullptr;
    }
  }

  /* 一个信号量值覆盖本帧所有平面：signal 在流上排队，然后按值发布 */
  const uint64_t value = ++d->timelineValue;
  CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS sp{};
  sp.params.fence.value = value;
  sp.flags = 0;
  CUexternalSemaphore signalList[1] = {d->outSem};
  CUresult rc = d->cu.signalExternalSemaphoresAsync(signalList, &sp, 1, d->stream);
  if (rc != CUDA_SUCCESS) {
    vsapi->setFilterError((std::string("cuSignalExternalSemaphoresAsync: ") + d->cu.err(rc)).c_str(),
                          frameCtx);
    return nullptr;
  }
  for (int p = 0; p < vi.format.numPlanes; p++) d->vk->setGPUPlaneProducer(out, p, d->timeline, value);
  return out;
}

void VS_CC freeFilter(void* instanceData, VSCore* core, const VSAPI* vsapi) {
  (void)core;
  auto* d = static_cast<Data*>(instanceData);
  if (d->cu.lib) {
    for (auto& kv : d->imports) d->cu.destroyExternalMemory(kv.second.mem);
    for (auto& kv : d->sems) d->cu.destroyExternalSemaphore(kv.second);
    if (d->outSem) d->cu.destroyExternalSemaphore(d->outSem);
    if (d->stream) d->cu.streamDestroy(d->stream);
    if (d->timeline) d->vk->freeGPUTimeline(d->timeline);
  }
  vsapi->freeNode(d->src);
  delete d;
}

void VS_CC create(const VSMap* in, VSMap* out, void* userData, VSCore* core, const VSAPI* vsapi) {
  (void)userData;
  int err = 0;
  VSNode* node = vsapi->mapGetNode(in, "clip", 0, &err);
  if (err || !node) {
    vsapi->mapSetError(out, PKG_NS ": clip is required");
    return;
  }
  VSVideoInfo vi = *vsapi->getVideoInfo(node);
  if (vi.format.colorFamily == cfUndefined || vi.width <= 0 || vi.height <= 0) {
    vsapi->freeNode(node);
    vsapi->mapSetError(out, PKG_NS ": constant format required");
    return;
  }

  auto* d = new Data();
  d->vsapi = vsapi;
  d->vk = vsapi->getVulkanAPI();
  d->core = core;
  d->src = node;
  d->vi = vi;

  std::string error;
  if (!initCuda(*d, error))
    snprintf(d->initError, sizeof d->initError, PKG_NS ": %s", error.c_str());

  VSFilterDependency deps[1] = {{node, rpStrictSpatial}};
  VSNode* outNode = vsapi->createVideoFilterEx2(PKG_NS ".Copy", &d->vi, getFrame, freeFilter,
                                                fmParallel, ffGPUOutput, deps, 1, d, core);
  if (!outNode) {
    vsapi->freeNode(node);
    delete d;
    vsapi->mapSetError(out, PKG_NS ": createVideoFilterEx2 failed");
    return;
  }
  vsapi->mapSetNode(out, "clip", outNode, 0);
}

}  // namespace

VS_EXTERNAL_API(void) VapourSynthPluginInit2(VSPlugin* plugin, const VSPLUGINAPI* vspapi) {
  vspapi->configPlugin("com.example.vsgpucopy", PKG_NS, "VS R82 GPU zero-copy pilot",
                       VS_MAKE_VERSION(1, 0), VAPOURSYNTH_API_VERSION, 0, plugin);
  vspapi->registerFunction("Copy", "clip:vnode:gpu;", "clip:vnode:gpu;", create, nullptr, plugin);
}
