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
/* 2026-12-11：键改成 (memoryId, offset, size) 之后，同一块分配的 y/u/v 三个平面各占一条，
   一帧 3 平面 × 输入输出 = 6 条。48 会在数帧内就被打满并整批 clear —— 而此时上一帧的
   devPtr 可能还在 use。放宽到 256，并在溢出时打日志（正常应为 0 次）。 */
constexpr size_t kMaxImports = 256;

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
  CUresult (*memHostAlloc)(void**, size_t, unsigned) = nullptr;
  CUresult (*memFreeHost)(void*) = nullptr;
  CUresult (*memsetD8Async)(CUdeviceptr, unsigned char, size_t, CUstream) = nullptr;
  CUresult (*streamCreate)(CUstream*, unsigned) = nullptr;
  CUresult (*streamDestroy)(CUstream) = nullptr;
  CUresult (*streamSynchronize)(CUstream) = nullptr;
  CUresult (*eventCreate)(CUevent*, unsigned) = nullptr;
  CUresult (*eventRecord)(CUevent, CUstream) = nullptr;
  CUresult (*eventSynchronize)(CUevent) = nullptr;
  CUresult (*eventDestroy)(CUevent) = nullptr;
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

  Cu() = default;
  ~Cu() { unload(); }
  Cu(const Cu&) = delete;
  Cu& operator=(const Cu&) = delete;
  bool load();
  void unload();
  const char* err(CUresult rc) const;
};

struct PlaneImport {
  CUexternalMemory mem = nullptr;
  CUdeviceptr ptr = 0;
  size_t size = 0;
  uint64_t memoryId = 0;
  uint64_t baseOffset = 0;
  size_t allocSize = 0;
};

// 导入的键：VS 会把同一块分配（同 memoryId）分别导出为 y/u/v 三个平面，各自 offset/size
// 不同。只按 memoryId 建键时后一个平面会命中前一个的条目、覆盖并 free 掉它的 devPtr，
// 同一分配一帧内被 free 两次，驱动随后对所有 cuImportExternalMemory 返回
// CUDA_ERROR_OPERATING_SYSTEM (304)。
struct ImportKey {
  uint64_t memoryId = 0;
  uint64_t offset = 0;
  uint64_t size = 0;
  bool operator==(const ImportKey& o) const {
    return memoryId == o.memoryId && offset == o.offset && size == o.size;
  }
};

struct ImportKeyHash {
  size_t operator()(const ImportKey& k) const {
    size_t h = std::hash<uint64_t>()(k.memoryId);
    h ^= std::hash<uint64_t>()(k.offset) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h ^= std::hash<uint64_t>()(k.size) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
  }
};

// 平面显存导入：严格「借用」，不跨帧缓存。
//
// 历史（2026-12-12 复现）：上一版把导入按 (memoryId, offset, size) 缓存，又在导入后立即
// releaseOne，却没有按完整键删除 —— 条目里的 devPtr 在 cuMemFree 之后没有作废，下一帧的同号
// devPtr 被再次 cuMemFree，就是日志里的 `[vvfg] DOUBLE FREE ... count=2..9`（复现：vvfg 1 秒
// 内数十行，随后 kernel 读已失效映射 CUDA_ERROR_ILLEGAL_ADDRESS，滤镜被禁用）。用户报告
// 「VFG 播 5 分钟崩」是同一族：清理路径重复释放 / 访问。
//
// 现在的模型：
//   * acquire 成功 → 记一笔借用；同一块共享分配一帧里被多个平面导出时只导入一次，共用 devPtr，
//     平面地址 = ptr + e.offset；
//   * 用完归还（借用计数归零）立即 cuMemFree + cuDestroyExternalMemory。映射的生命周期因此
//     严格不超过一次使用，VS 归还池块并 vkFreeMemory 之后不会有残留 devPtr 指向旧内存。
struct Imports {
  std::unordered_map<ImportKey, PlaneImport, ImportKeyHash> map;
  // 借用计数：帧内可能对同一块分配导出多次（y/u/v、或同一帧被多个算子碰到），
  // 最后一次归还才拆映射。
  std::unordered_map<uint64_t, int> borrow;
  bool get(Cu& cu, const VSVulkanExportedMemory& e, PlaneImport& out, std::string& error);
  // 释放不看键，按计数：与 get 成对使用，直到最后一个借用者归还才真正拆映射。
  bool releaseOne(Cu& cu, uint64_t memoryId, uint64_t offset, uint64_t size);
  bool releaseAllFor(Cu& cu, uint64_t memoryId);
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
  CUfunction rgbaPadBorder = nullptr;   // 可选：lsfg 黑边填充（老 cubin 里没有）
  CUfunction rgbaMaskBorder = nullptr;  // 可选：lsfg 黑边置黑（老 cubin 里没有）
  bool load(Cu& cu, const std::wstring& cubinPath, std::string& error);
  void unload(Cu& cu);
};

// 从插件 DLL 所在目录拼出文件路径。
std::wstring moduleDirectory(HMODULE self);
std::string toUtf8(const std::wstring& s);

}  // namespace vsgpu
