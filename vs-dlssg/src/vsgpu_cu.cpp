#include "vsgpu_cu.h"

#include <cstdio>
#include <cstdlib>

namespace vsgpu {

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
  ok &= sym(memsetD8Async, "cuMemsetD8Async");
  ok &= sym(streamCreate, "cuStreamCreate");
  ok &= sym(streamDestroy, "cuStreamDestroy_v2", "cuStreamDestroy");
  ok &= sym(streamSynchronize, "cuStreamSynchronize");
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
  return ok;
}

const char* Cu::err(CUresult rc) const {
  const char* name = nullptr;
  return (getErrorName && getErrorName(rc, &name) == 0 && name) ? name : "CUDA error";
}

bool Imports::get(Cu& cu, const VSVulkanExportedMemory& e, PlaneImport& out, std::string& error) {
  auto it = map.find(e.memoryId);
  if (it != map.end() && it->second.size >= e.size) {
    out = it->second;
    return true;
  }
  if (map.size() >= kMaxImports) clear(cu);
  PlaneImport pi{};
  CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd{};
  hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32;
  hd.handle.win32.handle = reinterpret_cast<void*>(e.handle);
  hd.size = e.memorySize;
  hd.flags = 0;
  CUresult rc = cu.importExternalMemory(&pi.mem, &hd);
  if (rc != CUDA_SUCCESS) {
    error = std::string("cuImportExternalMemory: ") + cu.err(rc);
    return false;
  }
  CUDA_EXTERNAL_MEMORY_BUFFER_DESC bd{};
  bd.offset = 0;
  bd.size = e.memorySize;
  bd.flags = 0;
  rc = cu.externalMemoryGetMappedBuffer(&pi.ptr, pi.mem, &bd);
  if (rc != CUDA_SUCCESS) {
    error = std::string("cuExternalMemoryGetMappedBuffer: ") + cu.err(rc);
    cu.destroyExternalMemory(pi.mem);
    return false;
  }
  pi.size = e.memorySize;
  map.emplace(e.memoryId, pi);
  out = pi;
  return true;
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
  if (map.size() >= kMaxImports) clear(cu);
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
  return true;
}

void Kernels::unload(Cu& cu) {
  // cubin 是逐个 filter 实例加载的（mpv 每次 seek 重建整条链），而模块内存归 CUDA
  // 上下文所有：只要上下文被跨代复用（VSFG_KEEP 默认开），不卸载就是每步一行泄漏。
  if (module && cu.moduleUnload) {
    if (cu.moduleUnload(module) != CUDA_SUCCESS && std::getenv("VFG_MEM_TRACE"))
      std::fprintf(stderr, "[vvfg] cuModuleUnload failed\n");
  }
  module = nullptr;
  yuvToRgb = nullptr;
  rgbToYuv = nullptr;
  yuvToRgba = nullptr;
  rgbaToYuv = nullptr;
  sceneMeasure = nullptr;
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
