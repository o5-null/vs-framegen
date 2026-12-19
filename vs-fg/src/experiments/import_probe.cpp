// 导入配额探针 v2：判定 CUDA 对「共享 GPU 分配导入」的限制是按什么计的。
//
// 用 OPAQUE_WIN32 的导出+反向导入，配合两种 phase：
//   phase1：同一块内存反复 import -> destroy（按分配计会疲劳；按数量计不会）
//   phase2：同时保留 N 个不同分配的导入（按数量计会疲劳）
// 另外探测 cuMemGetHandleForAddressRange 的可导出性：只有 OPAQUE_WIN32 才通用。

#include <windows.h>
#include <cuda.h>
#include <cstdio>
#include <cstdlib>

// CUDA 13 的 cuda.h 没有这个枚举（只在 cudaTypedefs/cudaVMM 里有），这里按驱动头定义补：
// CUmemRangeHandleType { D3D12_RESOURCE = 0x1, D3D12_HEAP = 0x2 } 的 win32 变体。
#ifndef CU_MEM_RANGE_HANDLE_TYPE_D3D12_RESOURCE_WIN32
typedef enum CUmemRangeHandleType_alt {
  CU_MEM_RANGE_HANDLE_TYPE_D3D12_RESOURCE_WIN32_ = 0x10001,
  CU_MEM_RANGE_HANDLE_TYPE_D3D12_HEAP_WIN32_ = 0x10002,
} CUmemRangeHandleType_alt;
#define CU_MEM_RANGE_HANDLE_TYPE_D3D12_RESOURCE_WIN32 CU_MEM_RANGE_HANDLE_TYPE_D3D12_RESOURCE_WIN32_
#define CU_MEM_RANGE_HANDLE_TYPE_D3D12_HEAP_WIN32 CU_MEM_RANGE_HANDLE_TYPE_D3D12_HEAP_WIN32_
#endif

static void* sym(const char* name) {
  static HMODULE lib = LoadLibraryA("nvcuda.dll");
  if (!lib) return nullptr;
  return reinterpret_cast<void*>(GetProcAddress(lib, name));
}

static CUresult (*cuGetErrName)(CUresult, const char**) = nullptr;
static const char* errName(CUresult rc) {
  const char* s = "?";
  if (cuGetErrName && cuGetErrName(rc, &s) == CUDA_SUCCESS && s) return s;
  return "?";
}

#define REQ(v)                                                     \
  do {                                                             \
    if (!(v)) { std::printf("[probe] missing %s\n", #v); return 2; }\
  } while (0)

int main() {
  cuGetErrName = reinterpret_cast<CUresult(*)(CUresult, const char**)>(sym("cuGetErrorName"));

  auto cuInit = reinterpret_cast<CUresult(*)(unsigned)>(sym("cuInit"));
  auto cuDeviceGet = reinterpret_cast<CUresult(*)(CUdevice*, int)>(sym("cuDeviceGet"));
  auto cuCtxCreate = reinterpret_cast<CUresult(*)(CUcontext*, unsigned, CUdevice)>(sym("cuCtxCreate_v2"));
  auto cuMemAlloc = reinterpret_cast<CUresult(*)(CUdeviceptr*, size_t)>(sym("cuMemAlloc_v2"));
  auto exportRange = reinterpret_cast<CUresult(*)(void*, CUdeviceptr, size_t, CUmemRangeHandleType,
                                                 unsigned long long)>(sym("cuMemGetHandleForAddressRange"));
  auto importMem = reinterpret_cast<CUresult(*)(CUexternalMemory*, const CUDA_EXTERNAL_MEMORY_HANDLE_DESC*)>(
      sym("cuImportExternalMemory"));
  auto destroyMem = reinterpret_cast<CUresult(*)(CUexternalMemory)>(sym("cuDestroyExternalMemory"));
  REQ(cuInit); REQ(cuDeviceGet); REQ(cuCtxCreate); REQ(cuMemAlloc); REQ(exportRange); REQ(importMem); REQ(destroyMem);

  if (cuInit(0) != CUDA_SUCCESS) { std::printf("[probe] cuInit failed\n"); return 3; }
  CUdevice dev{};
  cuDeviceGet(&dev, 0);
  CUcontext ctx{};
  if (cuCtxCreate(&ctx, 0, dev) != CUDA_SUCCESS) { std::printf("[probe] ctx failed\n"); return 3; }

  const size_t bytes = 4ull << 20;

  // cuMemGetHandleForAddressRange 在本 SDK 里只有 DMA_BUF_FD（Linux 用），Windows 上不可用。
  // 所以走 VS 的引导方向：用 cuMemCreate(VMM) 建一块带 WIN32 handleType 的分配。
  auto memGran = reinterpret_cast<CUresult(*)(size_t*, const CUmemAllocationProp*, CUmemAllocationGranularity_flags)>(
      sym("cuMemGetAllocationGranularity"));
  auto memCreate = reinterpret_cast<CUresult(*)(CUmemGenericAllocationHandle*, size_t,
                                                const CUmemAllocationProp*, unsigned long long)>(
      sym("cuMemCreate"));
  auto addrReserve = reinterpret_cast<CUresult(*)(CUdeviceptr*, size_t, size_t, CUdeviceptr, unsigned long long)>(
      sym("cuMemAddressReserve"));
  auto memMap = reinterpret_cast<CUresult(*)(CUdeviceptr, size_t, size_t, CUmemGenericAllocationHandle, unsigned long long)>(
      sym("cuMemMap"));
  auto memSetAccess = reinterpret_cast<CUresult(*)(CUdeviceptr, size_t, const CUmemAccessDesc*, size_t)>(
      sym("cuMemSetAccess"));
  auto memExportHandle = reinterpret_cast<CUresult(*)(void*, CUmemGenericAllocationHandle,
                                                      CUmemAllocationHandleType, unsigned long long)>(
      sym("cuMemExportToShareableHandle"));
  REQ(memGran); REQ(memCreate); REQ(addrReserve); REQ(memMap); REQ(memSetAccess); REQ(memExportHandle);

  CUmemAllocationProp prop{};
  prop.type = CU_MEM_ALLOCATION_TYPE_PINNED;
  prop.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
  prop.location.id = dev;
  prop.requestedHandleTypes = CU_MEM_HANDLE_TYPE_WIN32;

  CUresult tr = memGran(nullptr, &prop, CU_MEM_ALLOC_GRANULARITY_MINIMUM);
  std::printf("[probe] prop WIN32 granularity: %s\n", errName(tr));

  // 注意：gran 由 memGran 给出；先求一次 WIN32 粒度，再按候选类型逐个 cuMemCreate。
  CUmemAllocationHandleType types[] = {CU_MEM_HANDLE_TYPE_WIN32, CU_MEM_HANDLE_TYPE_WIN32_KMT,
                                       CU_MEM_HANDLE_TYPE_NONE};
  CUmemGenericAllocationHandle hAlloc{};
  CUmemAllocationHandleType usedType = CU_MEM_HANDLE_TYPE_NONE;
  size_t gran = 1 << 21;
  for (auto t : types) {
    prop.requestedHandleTypes = t;
    size_t g = 0;
    if (memGran(&g, &prop, CU_MEM_ALLOC_GRANULARITY_MINIMUM) != CUDA_SUCCESS) {
      std::printf("[probe]   type=%d granularity FAILED\n", (int)t);
      continue;
    }
    CUresult cr = memCreate(&hAlloc, (g + 3) & ~(size_t)3, &prop, 0);
    std::printf("[probe]   type=%d gran=%zu create=%s\n", (int)t, g, errName(cr));
    if (cr == CUDA_SUCCESS) { gran = g; usedType = t; break; }
  }
  if (usedType == CU_MEM_HANDLE_TYPE_NONE && !hAlloc) { std::printf("[probe] no VMM allocation possible\n"); return 0; }

  const size_t aligned = (bytes + gran - 1) & ~(gran - 1);
  if (aligned != bytes) {
    // 重建到对齐尺寸
    CUdeviceptr dummy=0;
    hAlloc = {};
    prop.requestedHandleTypes = usedType;
    memCreate(&hAlloc, aligned, &prop, 0);
  }
  std::printf("[probe] using type=%d gran=%zu size=%zu\n", (int)usedType, gran, aligned);

  void* shared = nullptr;
  CUresult er = memExportHandle(&shared, hAlloc, usedType, 0);
  std::printf("[probe] export %s\n", errName(er));
  if (er != CUDA_SUCCESS) return 0;

  auto importOnce = [&](CUexternalMemory* out) {
    if (usedType == CU_MEM_HANDLE_TYPE_WIN32_KMT) {
      // KMT 句柄不是内核对象，不能 DuplicateHandle，直接复用同一个值。
      CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd{};
      hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32;
      hd.handle.win32.handle = shared;
      hd.size = aligned;
      CUresult r = importMem(out, &hd);
      if (r != CUDA_SUCCESS)
        std::printf("        [detail] KMT import rc=%s handle=%p lastErr=%lu\n", errName(r), shared, GetLastError());
      return r;
    }
    HANDLE dup = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), static_cast<HANDLE>(shared), GetCurrentProcess(), &dup, 0,
                         FALSE, DUPLICATE_SAME_ACCESS))
      return CUDA_ERROR_UNKNOWN;
    CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd{};
    hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32;
    hd.handle.win32.handle = dup;
    hd.size = aligned;
    CUresult r = importMem(out, &hd);
    const DWORD gle = GetLastError();
    if (r != CUDA_SUCCESS)
      std::printf("        [detail] import rc=%s dup=%p lastErr=%lu (%s)\n", errName(r), dup, gle,
                  gle == 6 ? "INVALID_HANDLE" : gle == 87 ? "INVALID_PARAMETER" : "?");
    CloseHandle(dup);
    return r;
  };

  int f1 = -1; CUresult r1 = CUDA_SUCCESS;
  for (int i = 0; i < 400; i++) {
    CUexternalMemory m = nullptr;
    CUresult r = importOnce(&m);
    if (r != CUDA_SUCCESS) { f1 = i; r1 = r; break; }
    if (destroyMem(m) != CUDA_SUCCESS) { f1 = i; r1 = CUDA_ERROR_UNKNOWN; break; }
  }
  std::printf("[probe] PHASE1 same-alloc import/destroy: firstFail=%d rc=%s\n", f1, errName(r1));

  // phase 2（修正）：同一块分配「同时」保留 N 个导入，验证是否按数量计。
  const int N = 200;
  CUexternalMemory* held = new CUexternalMemory[N]();
  int hc = 0, f2 = -1; CUresult r2 = CUDA_SUCCESS;
  for (int i = 0; i < N; i++) {
    CUexternalMemory m = nullptr;
    CUresult r = importOnce(&m);
    if (r != CUDA_SUCCESS) { f2 = i; r2 = r; break; }
    held[hc++] = m;
  }
  std::printf("[probe] PHASE2 held imports: held=%d firstFail=%d rc=%s\n", hc, f2, errName(r2));

  // phase 3：拆掉后立刻再导入，看释放后配额是否立刻回来。
  for (int i = 0; i < hc; i++) destroyMem(held[i]);
  int f3 = -1; CUresult r3 = CUDA_SUCCESS;
  for (int i = 0; i < 200; i++) {
    CUexternalMemory m = nullptr;
    CUresult r = importOnce(&m);
    if (r != CUDA_SUCCESS) { f3 = i; r3 = r; break; }
    destroyMem(m);
  }
  std::printf("[probe] PHASE3 after-free import/destroy: firstFail=%d rc=%s\n", f3, errName(r3));
  delete[] held;

  std::printf("[probe] VERDICT: same-alloc=%s(%d), held=%s(%d), after-free=%s(%d)\n",
              f1 < 0 ? "UNLIMITED" : "LIMITED", f1, f2 < 0 ? "UNLIMITED" : "LIMITED", f2, f3 < 0 ? "UNLIMITED" : "LIMITED", f3);
  return 0;
}
