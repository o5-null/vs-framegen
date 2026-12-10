// VS Vulkan ⇄ CUDA 互操作的最小绑定层，供各插件共用。
//
// 这里只做三件事：按名字取 CUDA 驱动入口、把 VS 导出的显存/信号量导入 CUDA、
// 以及加载 cubin 里的核函数。具体算子放在 yuv_kernels.cu。
#pragma once
#include <windows.h>
#include <cuda.h>
#include <cstdint>
#include <string>
#include <unordered_map>
#include "VSVulkan4.h"

namespace vsgpu {

// 缓存上限：超过就整批销毁。VS 每个导出都会给出新 handle，所以缓存键用 memoryId。
constexpr size_t kMaxImports = 48;

struct Cu {
  HMODULE lib = nullptr;
  CUresult (*init)(unsigned) = nullptr;
  CUresult (*deviceGetCount)(int*) = nullptr;
  CUresult (*deviceGet)(CUdevice*, int) = nullptr;
  CUresult (*deviceGetUuid)(CUuuid*, CUdevice) = nullptr;
  CUresult (*deviceGetLuid)(char*, unsigned*, CUdevice) = nullptr;
  CUresult (*primaryCtxRetain)(CUcontext*, CUdevice) = nullptr;
  CUresult (*primaryCtxRelease)(CUdevice) = nullptr;
  CUresult (*ctxSetCurrent)(CUcontext) = nullptr;
  CUresult (*ctxGetDevice)(CUdevice*) = nullptr;
  CUresult (*memAlloc)(CUdeviceptr*, size_t) = nullptr;
  CUresult (*memFree)(CUdeviceptr) = nullptr;
  CUresult (*memsetD8Async)(CUdeviceptr, unsigned char, size_t, CUstream) = nullptr;
  CUresult (*streamCreate)(CUstream*, unsigned) = nullptr;
  CUresult (*streamDestroy)(CUstream) = nullptr;
  CUresult (*streamSynchronize)(CUstream) = nullptr;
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
  CUresult (*moduleLoad)(CUmodule*, const char*) = nullptr;
  CUresult (*moduleUnload)(CUmodule) = nullptr;
  CUresult (*moduleGetFunction)(CUfunction*, CUmodule, const char*) = nullptr;
  // 空闲/总显存，只为诊断打点（VFG_MEM_TRACE），不在功能路径上。
  CUresult (*memGetInfo)(size_t*, size_t*) = nullptr;
  CUresult (*launchKernel)(CUfunction, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned,
                           unsigned, CUstream, void**, void**) = nullptr;
  CUresult (*getErrorName)(CUresult, const char**) = nullptr;

  bool load();
  const char* err(CUresult rc) const;
};

struct PlaneImport {
  CUexternalMemory mem = nullptr;
  CUdeviceptr ptr = 0;
  size_t size = 0;
};

// 平面显存导入缓存。
struct Imports {
  std::unordered_map<uint64_t, PlaneImport> map;
  bool get(Cu& cu, const VSVulkanExportedMemory& e, PlaneImport& out, std::string& error);
  void clear(Cu& cu);
  // 已导入的分配字节总数：Windows 上每个导入的共享分配都在进程预算里再记一次账，
  // 插件要用 reserveGPUMemory 把它申报给核心，否则 10 GB 卡上会把显存放贷算漏。
  int64_t totalBytes() const;
};

// VS 时间线信号量导入缓存（键是 VkSemaphore 指针）。
struct Semaphores {
  std::unordered_map<uint64_t, CUexternalSemaphore> map;
  bool get(Cu& cu, const VSVULKANAPI* vk, VSCore* core, VkSemaphore sem, CUexternalSemaphore& out,
           std::string& error);
  void clear(Cu& cu);
};

// cubin 里的一组核函数。
struct Kernels {
  CUmodule module = nullptr;
  CUfunction yuvToRgb = nullptr;
  CUfunction rgbToYuv = nullptr;
  CUfunction yuvToRgba = nullptr;
  CUfunction rgbaToYuv = nullptr;
  CUfunction sceneMeasure = nullptr;  // 可选：老 cubin 里没有，加载失败不算错
  bool load(Cu& cu, const std::wstring& cubinPath, std::string& error);
  void unload(Cu& cu);
};

// 从插件 DLL 所在目录拼出文件路径。
std::wstring moduleDirectory(HMODULE self);
std::string toUtf8(const std::wstring& s);

}  // namespace vsgpu
