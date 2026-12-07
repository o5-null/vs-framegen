// VapourSynth R82 GPU 驻留零拷贝试点。
//
// 过滤器 vsgpucopy.Copy：输入 GPU 驻留帧，逐平面通过 Vulkan/CUDA 外部内存互操作复制到一个新的
// GPU 驻留帧，两端都不下载到 CPU。用来验证 VSVulkan4.h 的 exportGPUPlane / newGPUVideoFrame /
// setGPUPlaneProducer 在真实 CUDA 环境下是否可用，是 vvfg GPU 输出路线的前置实验。
#include <windows.h>
#include <cuda.h>
#include <vulkan/vulkan.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "VapourSynth4.h"
#include "VSConstants4.h"
#include "VSHelper4.h"
#include "VSVulkan4.h"

namespace {

#define PKG_NS "vsgpucopy"

struct Cu {
  HMODULE lib = nullptr;
  CUresult (*init)(unsigned) = nullptr;
  CUresult (*deviceGetCount)(int*) = nullptr;
  CUresult (*deviceGet)(CUdevice*, int) = nullptr;
  CUresult (*deviceGetUuid)(CUuuid*, CUdevice) = nullptr;
  CUresult (*primaryCtxRetain)(CUcontext*, CUdevice) = nullptr;
  CUresult (*ctxSetCurrent)(CUcontext) = nullptr;
  CUresult (*importExternalMemory)(CUexternalMemory*, const CUDA_EXTERNAL_MEMORY_HANDLE_DESC*) = nullptr;
  CUresult (*externalMemoryGetMappedBuffer)(CUdeviceptr*, CUexternalMemory,
                                            const CUDA_EXTERNAL_MEMORY_BUFFER_DESC*) = nullptr;
  CUresult (*destroyExternalMemory)(CUexternalMemory) = nullptr;
  CUresult (*memcpy2DAsync)(const CUDA_MEMCPY2D*, CUstream) = nullptr;
  CUresult (*streamSynchronize)(CUstream) = nullptr;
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
    ok &= sym(importExternalMemory, "cuImportExternalMemory");
    ok &= sym(externalMemoryGetMappedBuffer, "cuExternalMemoryGetMappedBuffer");
    ok &= sym(destroyExternalMemory, "cuDestroyExternalMemory");
    ok &= sym(memcpy2DAsync, "cuMemcpy2DAsync_v2", "cuMemcpy2DAsync");
    ok &= sym(streamSynchronize, "cuStreamSynchronize");
    ok &= sym(getErrorName, "cuGetErrorName");
    return ok;
  }

  const char* err(CUresult rc) {
    const char* name = nullptr;
    return (getErrorName && getErrorName(rc, &name) == 0 && name) ? name : "CUDA error";
  }
};

struct Data {
  const VSAPI* vsapi = nullptr;
  const VSVULKANAPI* vk = nullptr;
  VSNode* src = nullptr;
  VSVideoInfo vi{};
  Cu cu;
  CUcontext ctx = nullptr;
  CUstream stream = nullptr;
  bool ready = false;
  char initError[512] = {};
};

/* 在 CUDA 设备里按 deviceUUID 找到 VS Vulkan 用的同一块卡，避免跨卡导入外部内存 */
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

bool initCuda(Data& d, VSCore* core, std::string& error) {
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
  if (d.vk->getVulkanHandles(core, &handles, msg, sizeof msg)) {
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
  d.stream = nullptr;  // 试点阶段用默认流
  d.ready = true;
  return true;
}

/* 把平面导入 CUDA，得到该平面的设备地址；调用方负责 destroyExternalMemory */
bool importPlane(Data& d, const VSVulkanExportedMemory& e, CUdeviceptr& ptr,
                 CUexternalMemory& ext, std::string& error) {
  CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd{};
  hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32;
  hd.handle.win32.handle = reinterpret_cast<void*>(e.handle);
  hd.size = e.memorySize;
  hd.flags = 0;
  CUresult rc = d.cu.importExternalMemory(&ext, &hd);
  if (rc != CUDA_SUCCESS) {
    error = std::string("cuImportExternalMemory: ") + d.cu.err(rc);
    return false;
  }
  CUDA_EXTERNAL_MEMORY_BUFFER_DESC bd{};
  bd.offset = e.offset;
  bd.size = e.size;
  bd.flags = 0;
  rc = d.cu.externalMemoryGetMappedBuffer(&ptr, ext, &bd);
  if (rc != CUDA_SUCCESS) {
    error = std::string("cuExternalMemoryGetMappedBuffer: ") + d.cu.err(rc);
    d.cu.destroyExternalMemory(ext);
    ext = nullptr;
    return false;
  }
  return true;
}

const VSFrame* VS_CC getFrame(int n, int activationReason, void* instanceData, void** frameData,
                              VSFrameContext* frameCtx, VSCore* core, const VSAPI* vsapi) {
  auto* d = static_cast<Data*>(instanceData);
  (void)frameData;

  if (activationReason == arInitial) {
    vsapi->requestFrameFilter(n, d->src, frameCtx);
    return nullptr;
  }
  if (activationReason != arAllFramesReady) return nullptr;
  if (!d->ready) {
    vsapi->setFilterError(d->initError, frameCtx);
    return nullptr;
  }

  const VSVideoInfo& vi = d->vi;
  char msg[512] = {};

  /* CUDA 上下文是线程局部的：VS 的工作线程不固定，每次取帧都要先绑到本会话的 context */
  if (d->cu.ctxSetCurrent(d->ctx) != CUDA_SUCCESS) {
    vsapi->setFilterError("cuCtxSetCurrent failed", frameCtx);
    return nullptr;
  }

  /* 输入帧以“交给外部 API”的方式取，取过就不再交还 core */
  const VSFrame* in = d->vk->getExportableFrameFilter(n, d->src, frameCtx, msg, sizeof msg);
  if (!in) {
    vsapi->setFilterError(msg[0] ? msg : "getExportableFrameFilter failed", frameCtx);
    return nullptr;
  }
  if (d->vk->waitGPUFrame(in, msg, sizeof msg)) {
    vsapi->setFilterError(msg[0] ? msg : "waitGPUFrame failed", frameCtx);
    return nullptr;
  }

  VSFrame* out = d->vk->newGPUVideoFrame(&vi.format, vi.width, vi.height, in, core);
  if (!out) {
    vsapi->setFilterError("newGPUVideoFrame failed", frameCtx);
    return nullptr;
  }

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

    CUexternalMemory xin = nullptr, xout = nullptr;
    CUdeviceptr pin = 0, pout = 0;
    std::string error;
    bool ok = importPlane(*d, ein, pin, xin, error) && importPlane(*d, eout, pout, xout, error);
    CloseHandle(reinterpret_cast<HANDLE>(ein.handle));
    CloseHandle(reinterpret_cast<HANDLE>(eout.handle));

    if (ok) {
      const int planeHeight = p == 0 ? vi.height : (vi.height + 1) / 2;
      CUDA_MEMCPY2D cp{};
      cp.srcMemoryType = CU_MEMORYTYPE_DEVICE;
      cp.srcDevice = pin;
      cp.srcPitch = static_cast<size_t>(ein.size / planeHeight);
      cp.dstMemoryType = CU_MEMORYTYPE_DEVICE;
      cp.dstDevice = pout;
      cp.dstPitch = static_cast<size_t>(eout.size / planeHeight);
      cp.WidthInBytes = cp.srcPitch;
      cp.Height = static_cast<size_t>(planeHeight);
      CUresult rc = d->cu.memcpy2DAsync(&cp, d->stream);
      if (rc != CUDA_SUCCESS) {
        error = std::string("cuMemcpy2DAsync: ") + d->cu.err(rc);
        ok = false;
      } else {
        rc = d->cu.streamSynchronize(d->stream);
        if (rc != CUDA_SUCCESS) {
          error = std::string("cuStreamSynchronize: ") + d->cu.err(rc);
          ok = false;
        }
      }
    }
    if (xin) d->cu.destroyExternalMemory(xin);
    if (xout) d->cu.destroyExternalMemory(xout);
    if (!ok) {
      vsapi->setFilterError(error.empty() ? "CUDA copy failed" : error.c_str(), frameCtx);
      return nullptr;
    }
    d->vk->setGPUPlaneProducer(out, p, nullptr, 0);  // 主机侧已完成写入
  }
  return out;
}

void VS_CC freeFilter(void* instanceData, VSCore* core, const VSAPI* vsapi) {
  (void)core;
  auto* d = static_cast<Data*>(instanceData);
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
  d->src = node;
  d->vi = vi;

  std::string error;
  if (!initCuda(*d, core, error))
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
