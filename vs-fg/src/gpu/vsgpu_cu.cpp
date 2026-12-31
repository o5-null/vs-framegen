#include "gpu/vsgpu_cu.h"

#include <cstdio>
#include <cstdlib>
#include "common/fg_log.h"

namespace vsgpu {

static int s_hitLog = 0;

bool Cu::load() {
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
  ok &= sym(deviceGetLuid, "cuDeviceGetLuid");
  ok &= sym(primaryCtxRetain, "cuDevicePrimaryCtxRetain");
  ok &= sym(primaryCtxRelease, "cuDevicePrimaryCtxRelease_v2", "cuDevicePrimaryCtxRelease");
  ok &= sym(ctxSetCurrent, "cuCtxSetCurrent", "cuCtxSetCurrent_v2");
  ok &= sym(ctxGetDevice, "cuCtxGetDevice");
  ok &= sym(memAlloc, "cuMemAlloc_v2", "cuMemAlloc");
  ok &= sym(memFree, "cuMemFree_v2", "cuMemFree");
  ok &= sym(memHostAlloc, "cuMemHostAlloc");
  ok &= sym(memFreeHost, "cuMemFreeHost");
  ok &= sym(memsetD8Async, "cuMemsetD8Async");
  ok &= sym(streamCreate, "cuStreamCreate");
  ok &= sym(streamDestroy, "cuStreamDestroy_v2", "cuStreamDestroy");
  ok &= sym(streamSynchronize, "cuStreamSynchronize");
  ok &= sym(eventCreate, "cuEventCreate");
  ok &= sym(eventRecord, "cuEventRecord");
  ok &= sym(eventSynchronize, "cuEventSynchronize");
  ok &= sym(eventDestroy, "cuEventDestroy_v2", "cuEventDestroy");
  ok &= sym(importExternalMemory, "cuImportExternalMemory");
  ok &= sym(externalMemoryGetMappedBuffer, "cuExternalMemoryGetMappedBuffer");
  ok &= sym(destroyExternalMemory, "cuDestroyExternalMemory");
  ok &= sym(importExternalSemaphore, "cuImportExternalSemaphore");
  ok &= sym(destroyExternalSemaphore, "cuDestroyExternalSemaphore");
  ok &= sym(signalExternalSemaphoresAsync, "cuSignalExternalSemaphoresAsync");
  ok &= sym(waitExternalSemaphoresAsync, "cuWaitExternalSemaphoresAsync");
  ok &= sym(memcpy2DAsync, "cuMemcpy2DAsync_v2", "cuMemcpy2DAsync");
  ok &= sym(moduleLoad, "cuModuleLoad");
  ok &= sym(moduleUnload, "cuModuleUnload");
  // 只用于诊断打点，缺了不影响功能，所以不进 ok。
  sym(memGetInfo, "cuMemGetInfo_v2", "cuMemGetInfo");
  ok &= sym(moduleGetFunction, "cuModuleGetFunction");
  ok &= sym(launchKernel, "cuLaunchKernel");
  ok &= sym(getErrorName, "cuGetErrorName");
  if (!ok) {
    FreeLibrary(lib);
    lib = nullptr;
  }
  return ok;
}

void Cu::unload() {
  if (lib) {
    FreeLibrary(lib);
    lib = nullptr;
  }
}

const char* Cu::err(CUresult rc) const {
  const char* name = nullptr;
  return (getErrorName && getErrorName(rc, &name) == 0 && name) ? name : "CUDA error";
}

bool Imports::get(Cu& cu, const VSVulkanExportedMemory& e, PlaneImport& out, std::string& error) {
  /* 键必须带上平面的 (offset,size)：VS 会把同一块分配（同 memoryId）分别导出成
     y/u/v 三个平面，offset 各不相同。只按 memoryId 建键时，后一个平面会命中前一个
     平面的条目 → 覆盖并 free 掉它的 devPtr → 同一分配一帧内被 free 两次，驱动随后对
     所有 cuImportExternalMemory 返回 CUDA_ERROR_OPERATING_SYSTEM (304) 并禁用滤镜。
     2026-12-11 实测：修前日志里成对出现 DOUBLE FREE 与 304。 */
  const ImportKey key{e.memoryId, uint64_t(e.offset), uint64_t(e.size)};
  auto it = map.find(key);
  if (it != map.end()) {
    /* 命中：这块分配本代已导入并映射过，CUDA 侧直接复用 devPtr。但 exportGPUPlane 这一次
       仍然新建了一个 NT section 句柄（同一块内存的又一个引用），必须在这里关掉 —— CUDA 持有
       的是早先那次导入的句柄，关掉这个新句柄不影响映射。

       以前这一支直接 return，句柄无人关闭：每命中一次就漏一个 Section 句柄，长期播放时
       内核 Section 对象与驱动共享引用线性增长（0.4.0 驻留路径实测 0.6–3.7 个/输出帧，
       用户感知为"内存线性增加"，播放结束后也不回收）。

       约定不变：句柄交给 get，get 成功或失败都负责关闭，调用方不得再关（见 vfg_gpu.cpp
       importFrame 的注释；二次关闭会放到一个已被复用的旧句柄值上）。 */
    CloseHandle(reinterpret_cast<HANDLE>(e.handle));
    out = it->second;
    ++borrow[e.memoryId];
    if (std::getenv("VSGPU_IMPORT_TRACE") && s_hitLog++ < 5)
      FGLOG_I("vvfg", "import HIT memId=%llu off=%llu size=%llu borrow=%d",
                   (unsigned long long)e.memoryId, (unsigned long long)e.offset,
                   (unsigned long long)e.size, borrow[e.memoryId]);
    return true;
  }
  if (map.size() >= kMaxImports) {
    // Evict entries that are no longer borrowed; an entry with a live borrow must stay mapped
    // until its last user releases it, so never clear the whole table here.
    size_t evicted = 0;
    for (auto it = map.begin(); it != map.end();) {
      const auto b = borrow.find(it->first.memoryId);
      if (b != borrow.end() && b->second > 0) {
        ++it;
        continue;
      }
      if (it->second.ptr && cu.memFree) cu.memFree(it->second.ptr);
      cu.destroyExternalMemory(it->second.mem);
      it = map.erase(it);
      ++evicted;
    }
    if (std::getenv("VSGPU_IMPORT_TRACE"))
      FGLOG_I("vvfg", "import table overflow (%zu), evicted %zu idle entries", map.size() + evicted,
              evicted);
    if (map.size() >= kMaxImports) {
      CloseHandle(reinterpret_cast<HANDLE>(e.handle));
      error = "import table is full of borrowed entries";
      return false;
    }
  }
  PlaneImport pi{};
  CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd{};
  hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32;
  hd.handle.win32.handle = reinterpret_cast<void*>(e.handle);
  hd.size = e.memorySize;
  hd.flags = 0;
  CUresult rc = cu.importExternalMemory(&pi.mem, &hd);
  if (rc != CUDA_SUCCESS) {
    CloseHandle(reinterpret_cast<HANDLE>(e.handle));
    error = std::string("cuImportExternalMemory: ") + cu.err(rc);
    return false;
  }
  CUDA_EXTERNAL_MEMORY_BUFFER_DESC bd{};
  bd.offset = 0;
  bd.size = e.memorySize;
  bd.flags = 0;
  rc = cu.externalMemoryGetMappedBuffer(&pi.ptr, pi.mem, &bd);
  if (rc != CUDA_SUCCESS) {
    CloseHandle(reinterpret_cast<HANDLE>(e.handle));
    error = std::string("cuExternalMemoryGetMappedBuffer: ") + cu.err(rc);
    cu.destroyExternalMemory(pi.mem);
    return false;
  }
  /* VS 的约定：exportGPUPlane 交出的句柄归调用方，导入成功后由我方关闭。
     不关的话每帧每平面漏一个 NT 句柄，且驱动侧共享引用计数不降。 */
  CloseHandle(reinterpret_cast<HANDLE>(e.handle));
  pi.size = e.memorySize;
  pi.memoryId = e.memoryId;
  pi.baseOffset = e.offset;
  pi.allocSize = e.memorySize;
  map.emplace(key, pi);
  ++borrow[e.memoryId];
  out = pi;
  return true;
}

/* 归还一笔借用（与 get 成对）。
 * 2026-12-12 收敛为「借用」模型：条目只在借用期间存在，最后一个借用者归还时立即
 * cuMemFree(mapped) + cuDestroyExternalMemory。调用方负责在归还前把这条流排空。
 *
 * 为什么不能跨帧缓存（2026-12-11 试过方案 B，2026-12-12 复现为崩溃）：
 * VS 的池块在最后一个区域归还时会立即 vkFreeMemory（vsvulkanalloc.cpp 的 free()），
 * memoryId 是块级 id —— 块被驱动回收后重新分配可能拿到同一个 id，但物理上是另一块内存。
 * 跨帧留下的 devPtr 因此指向已失效映射（核读 → CUDA_ERROR_ILLEGAL_ADDRESS），
 * 而按旧键再次 release 会把这块 devPtr 第二次 cuMemFree（日志里的 DOUBLE FREE），
 * 之后整条链被禁用。逐帧 import/export 的代价（每次 seek +107 MiB）由 VS 侧的池与
 * 本表的借用计数吸收，不能再拿稳定性换。 */
bool Imports::releaseOne(Cu& cu, uint64_t memoryId, uint64_t offset, uint64_t size) {
  auto b = borrow.find(memoryId);
  if (b != borrow.end() && b->second > 1) {
    --b->second;
    return true;
  }
  if (b != borrow.end()) borrow.erase(b);
  const ImportKey key{memoryId, offset, size};
  auto it = map.find(key);
  if (it == map.end()) {
    // 键对不上（平面偏移/尺寸与导入时不同）：退化为整块释放，保证不留下悬挂映射。
    return releaseAllFor(cu, memoryId);
  }
  // cuda.h 要求：cuExternalMemoryGetMappedBuffer 返回的 devPtr 必须用 cuMemFree 释放，
  // 否则映射本身一直钉住外部分配（VS 的整块池内存）。
  CUresult frc = CUDA_SUCCESS;
  if (it->second.ptr && cu.memFree) frc = cu.memFree(it->second.ptr);
  CUresult drc = cu.destroyExternalMemory(it->second.mem);
  if (std::getenv("VSGPU_IMPORT_TRACE") && (frc != CUDA_SUCCESS || drc != CUDA_SUCCESS)) {
    std::string m = "[vvfg] release FAILED memId=" + std::to_string(memoryId) +
                    " off=" + std::to_string(offset) + " free=" + cu.err(frc) +
                    " destroy=" + cu.err(drc);
    m.push_back(static_cast<char>(10));
    std::fputs(m.c_str(), stderr);
  }
  map.erase(it);
  return true;
}

bool Imports::releaseAllFor(Cu& cu, uint64_t memoryId) {
  borrow.erase(memoryId);
  bool any = false;
  for (auto it = map.begin(); it != map.end();) {
    if (it->first.memoryId == memoryId) {
      if (it->second.ptr && cu.memFree) cu.memFree(it->second.ptr);
      cu.destroyExternalMemory(it->second.mem);
      it = map.erase(it);
      any = true;
    } else {
      ++it;
    }
  }
  return any;
}

void Imports::clear(Cu& cu) {
  for (auto& kv : map) {
    /* cuda.h 对 cuExternalMemoryGetMappedBuffer 写得很清楚："The returned pointer devPtr must be
       freed using ::cuMemFree."。只销毁外部内存对象不够：映射出来的 devPtr 是上下文里的一笔
       分配，它钉住整块外部内存（VS 的分配器块是 128 MiB）。不 cuMemFree 的表现是：VS 那边
       vkFreeMemory 执行了、显存却不回来，每个 seek 精确漏一块 128 MiB，直到 CUDA 上下文销毁
       （VSFG_KEEP=0）才一次性还回来。 */
    if (kv.second.ptr && cu.memFree) cu.memFree(kv.second.ptr);
    cu.destroyExternalMemory(kv.second.mem);
  }
  map.clear();
  borrow.clear();
}

int64_t Imports::totalBytes() const {
  int64_t total = 0;
  for (const auto& kv : map) total += int64_t(kv.second.size);
  return total;
}

bool Semaphores::get(Cu& cu, const VSVULKANAPI* vk, VSCore* core, VkSemaphore sem,
                     CUexternalSemaphore& out, std::string& error) {
  const uint64_t key = reinterpret_cast<uintptr_t>(sem);
  auto it = map.find(key);
  if (it != map.end()) {
    out = it->second;
    return true;
  }
  if (map.size() >= kMaxImports) {
    // Semaphores are cached for the core's lifetime and may be in use; refuse instead of
    // destroying live imports.
    error = "semaphore import table is full";
    return false;
  }
  VSVulkanExportedSemaphore exp{};
  char msg[512] = {};
  if (vk->exportGPUSemaphore(core, sem, &exp, msg, sizeof msg)) {
    error = msg[0] ? msg : "exportGPUSemaphore failed";
    return false;
  }
  CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC hd{};
  // VS 的时间线信号量在 CUDA 侧只认 TIMELINE_SEMAPHORE_WIN32，OPAQUE_WIN32 会报 INVALID_VALUE。
  hd.type = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_WIN32;
  hd.handle.win32.handle = reinterpret_cast<void*>(exp.handle);
  hd.flags = 0;
  CUresult rc = cu.importExternalSemaphore(&out, &hd);
  CloseHandle(reinterpret_cast<HANDLE>(exp.handle));
  if (rc != CUDA_SUCCESS) {
    error = std::string("cuImportExternalSemaphore: ") + cu.err(rc);
    return false;
  }
  map.emplace(key, out);
  return true;
}

void Semaphores::clear(Cu& cu) {
  for (auto& kv : map) cu.destroyExternalSemaphore(kv.second);
  map.clear();
}

bool Kernels::load(Cu& cu, const std::wstring& cubinPath, std::string& error) {
  if (module) return true;
  const std::string path = toUtf8(cubinPath);
  CUresult rc = cu.moduleLoad(&module, path.c_str());
  if (rc != CUDA_SUCCESS) {
    error = std::string("cuModuleLoad(") + path + "): " + cu.err(rc);
    module = nullptr;
    return false;
  }
  if (cu.moduleGetFunction(&yuvToRgb, module, "yuv_to_rgb") != CUDA_SUCCESS ||
      cu.moduleGetFunction(&rgbToYuv, module, "rgb_to_yuv") != CUDA_SUCCESS ||
      cu.moduleGetFunction(&yuvToRgba, module, "yuv_to_rgba") != CUDA_SUCCESS ||
      cu.moduleGetFunction(&rgbaToYuv, module, "rgba_to_yuv") != CUDA_SUCCESS) {
    error = "cubin is missing yuv_to_rgb / rgb_to_yuv / yuv_to_rgba / rgba_to_yuv";
    unload(cu);
    return false;
  }
  // 场景测量核是 vvfg 的 GPU 路径才用的；试点插件带的旧 cubin 里没有它，能缺省。
  if (cu.moduleGetFunction(&sceneMeasure, module, "scene_measure") != CUDA_SUCCESS)
    sceneMeasure = nullptr;
  // lsfg 的黑边核同理：旧 cubin 缺省，vlsfg 在启用 lsfg_crop 时自行检查。
  if (cu.moduleGetFunction(&rgbaPadBorder, module, "rgba_pad_border") != CUDA_SUCCESS)
    rgbaPadBorder = nullptr;
  if (cu.moduleGetFunction(&rgbaMaskBorder, module, "rgba_mask_border") != CUDA_SUCCESS)
    rgbaMaskBorder = nullptr;
  return true;
}

void Kernels::unload(Cu& cu) {
  // cubin 是逐个 filter 实例加载的（mpv 每次 seek 重建整条链），而模块内存归 CUDA
  // 上下文所有：只要上下文被跨代复用（VSFG_KEEP 默认开），不卸载就是每步一行泄漏。
  if (module && cu.moduleUnload) {
    if (cu.moduleUnload(module) != CUDA_SUCCESS && std::getenv("VFG_MEM_TRACE"))
      FGLOG_E("vvfg", "cuModuleUnload failed");
  }
  module = nullptr;
  yuvToRgb = nullptr;
  rgbToYuv = nullptr;
  yuvToRgba = nullptr;
  rgbaToYuv = nullptr;
  sceneMeasure = nullptr;
  rgbaPadBorder = nullptr;
  rgbaMaskBorder = nullptr;
}

std::wstring moduleDirectory(HMODULE self) {
  wchar_t buf[32768];
  const DWORD n = GetModuleFileNameW(self, buf, 32768);
  if (n == 0) return {};
  std::wstring path(buf, n);
  const size_t slash = path.find_last_of(L"\\/");
  return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
}

std::string toUtf8(const std::wstring& s) {
  if (s.empty()) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0,
                                    nullptr, nullptr);
  std::string out(static_cast<size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n, nullptr,
                      nullptr);
  return out;
}

}  // namespace vsgpu
