/* 验证选定的 D3D12 路径：VS Vulkan plane --(cuImport)--> CUDA --(cuMemcpyDtoD)--> D3D12 资源(CUDA 再导入)
 * 全程不经过 CPU 数据路径，只做一次显存内拷贝。
 * 步骤：建 D3D12 shared buffer -> CreateSharedHandle -> CUDA 导入 -> 从 VS plane 拷过来 -> 读回比对。
 * 用法: vs_d3d12_bridge.exe
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <windows.h>
#include <d3d12.h>
#include <cuda.h>

#define VS_USE_LATEST_API
#include "VapourSynth4.h"
#include "VSVulkan4.h"

/* CUDA 全部动态装载：MSVC 的 cuda.lib 依赖 libcmt/oldnames，mingw 链不上 */
typedef CUresult (CUDAAPI *fn_cuInit)(unsigned int);
typedef CUresult (CUDAAPI *fn_cuDeviceGet)(CUdevice *, int);
typedef CUresult (CUDAAPI *fn_cuPrimCtx)(CUcontext *, CUdevice);
typedef CUresult (CUDAAPI *fn_cuCtxSetCurrent)(CUcontext);
typedef CUresult (CUDAAPI *fn_cuImportExtMem)(CUexternalMemory *, const CUDA_EXTERNAL_MEMORY_HANDLE_DESC *);
typedef CUresult (CUDAAPI *fn_cuMapExtBuf)(CUdeviceptr *, CUexternalMemory, const CUDA_EXTERNAL_MEMORY_BUFFER_DESC *);
typedef CUresult (CUDAAPI *fn_cuMemcpyHtoD)(CUdeviceptr, const void *, size_t);
typedef CUresult (CUDAAPI *fn_cuMemcpyDtoD)(CUdeviceptr, CUdeviceptr, size_t);
typedef CUresult (CUDAAPI *fn_cuMemcpyDtoH)(void *, CUdeviceptr, size_t);
typedef CUresult (CUDAAPI *fn_cuCtxGetCurrent)(CUcontext *);
typedef CUresult (CUDAAPI *fn_cuMemAlloc)(CUdeviceptr *, size_t);
typedef CUresult (CUDAAPI *fn_cuCtxCreate)(CUcontext *, unsigned int, CUdevice);
typedef CUresult (CUDAAPI *fn_cuMemcpyAsync)(CUdeviceptr, CUdeviceptr, size_t, CUstream);

static fn_cuInit cuInit_;
static fn_cuDeviceGet cuDeviceGet_;
static fn_cuPrimCtx cuDevicePrimaryCtxRetain_;
static fn_cuCtxSetCurrent cuCtxSetCurrent_;
static fn_cuImportExtMem cuImportExternalMemory_;
static fn_cuMapExtBuf cuExternalMemoryGetMappedBuffer_;
static fn_cuMemcpyHtoD cuMemcpyHtoD_;
static fn_cuMemcpyDtoD cuMemcpyDtoD_;
static fn_cuMemcpyDtoH cuMemcpyDtoH_;
static fn_cuCtxGetCurrent cuCtxGetCurrent_;
static fn_cuMemAlloc cuMemAlloc_;
static fn_cuCtxCreate cuCtxCreate_;
static fn_cuMemcpyAsync cuMemcpyDtoDAsync_;

static int cuda_load(void) {
    HMODULE h = LoadLibraryA("nvcuda.dll");
    if (!h) return 0;
    cuInit_ = (fn_cuInit)GetProcAddress(h, "cuInit");
    cuDeviceGet_ = (fn_cuDeviceGet)GetProcAddress(h, "cuDeviceGet");
    cuDevicePrimaryCtxRetain_ = (fn_cuPrimCtx)GetProcAddress(h, "cuDevicePrimaryCtxRetain");
    cuCtxSetCurrent_ = (fn_cuCtxSetCurrent)GetProcAddress(h, "cuCtxSetCurrent");
    cuImportExternalMemory_ = (fn_cuImportExtMem)GetProcAddress(h, "cuImportExternalMemory");
    cuExternalMemoryGetMappedBuffer_ = (fn_cuMapExtBuf)GetProcAddress(h, "cuExternalMemoryGetMappedBuffer");
    cuMemcpyHtoD_ = (fn_cuMemcpyHtoD)GetProcAddress(h, "cuMemcpyHtoD");
    if (!cuMemcpyHtoD_) cuMemcpyHtoD_ = (fn_cuMemcpyHtoD)GetProcAddress(h, "cuMemcpyHtoD_v2");
    cuMemcpyDtoD_ = (fn_cuMemcpyDtoD)GetProcAddress(h, "cuMemcpyDtoD");
    if (!cuMemcpyDtoD_) cuMemcpyDtoD_ = (fn_cuMemcpyDtoD)GetProcAddress(h, "cuMemcpyDtoD_v2");
    cuMemcpyDtoH_ = (fn_cuMemcpyDtoH)GetProcAddress(h, "cuMemcpyDtoH");
    if (!cuMemcpyDtoH_) cuMemcpyDtoH_ = (fn_cuMemcpyDtoH)GetProcAddress(h, "cuMemcpyDtoH_v2");
    cuCtxGetCurrent_ = (fn_cuCtxGetCurrent)GetProcAddress(h, "cuCtxGetCurrent");
    cuMemAlloc_ = (fn_cuMemAlloc)GetProcAddress(h, "cuMemAlloc");
    cuCtxCreate_ = (fn_cuCtxCreate)GetProcAddress(h, "cuCtxCreate");
    if (!cuCtxCreate_) cuCtxCreate_ = (fn_cuCtxCreate)GetProcAddress(h, "cuCtxCreate_v2");
    if (!cuMemAlloc_) cuMemAlloc_ = (fn_cuMemAlloc)GetProcAddress(h, "cuMemAlloc_v2");
    cuMemcpyDtoDAsync_ = (fn_cuMemcpyAsync)GetProcAddress(h, "cuMemcpyDtoDAsync");
    return cuInit_ && cuDeviceGet_ && cuDevicePrimaryCtxRetain_ && cuCtxSetCurrent_ &&
           cuImportExternalMemory_ && cuExternalMemoryGetMappedBuffer_ &&
           cuMemcpyHtoD_ && cuMemcpyDtoD_ && cuMemcpyDtoH_;
}
#define cuInit cuInit_
#define cuDeviceGet cuDeviceGet_
#define cuDevicePrimaryCtxRetain cuDevicePrimaryCtxRetain_
#define cuCtxSetCurrent cuCtxSetCurrent_
#define cuImportExternalMemory cuImportExternalMemory_
#define cuExternalMemoryGetMappedBuffer cuExternalMemoryGetMappedBuffer_
#define cuMemcpyHtoD cuMemcpyHtoD_
#define cuMemcpyDtoD cuMemcpyDtoD_
#define cuMemcpyDtoH cuMemcpyDtoH_

#define PKG "C:\\msys64\\clang64\\lib\\python3.14\\site-packages\\vapoursynth\\"

typedef const VSAPI *(VS_CC *GetVSAPIFn)(int);

static void hrp(const char *what, HRESULT hr) { printf("%s hr=0x%08lX\n", what, (unsigned long)hr); }

/* 把 CUDA 里的一段数据读回主机，用于校验 */
static int readback(CUdeviceptr src, void *dst, size_t bytes) {
    return (int)cuMemcpyDtoH_(dst, src, bytes);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const int W = 1920, H = 1080;

    /* ---- 1. VS 侧：GPU 帧 + 导出 plane 0 ---- */
    HMODULE hVS = LoadLibraryA(PKG "libvapoursynth.dll");
    if (!hVS) { printf("load VS failed: %lu\n", GetLastError()); return 1; }
    const VSAPI *vsapi = ((GetVSAPIFn)GetProcAddress(hVS, "getVapourSynthAPI"))(VAPOURSYNTH_API_VERSION);
    const VSVULKANAPI *vk = vsapi->getVulkanAPI();
    VSCore *core = vsapi->createCore(0);
    char err[1024] = {0};

    VSVideoFormat fmt;
    vsapi->getVideoFormatByID(&fmt, pfYUV420P8, core);
    const VSFrame *f = vk->newGPUVideoFrame(&fmt, W, H, NULL, core);
    if (!f) { printf("newGPUVideoFrame failed\n"); return 1; }
    VSVulkanExportedMemory vex;
    memset(&vex, 0, sizeof vex);
    if (vk->exportGPUPlane(f, 0, &vex, err, sizeof err)) { printf("export VS plane: %s\n", err); return 1; }
    size_t planeBytes = (size_t)vex.size;   /* = stride * H */
    printf("VS plane: off=%llu size=%zu memSize=%llu\n",
           (unsigned long long)vex.offset, planeBytes, (unsigned long long)vex.memorySize);


    /* ---- 3. CUDA：导入 VS plane 与 D3D12 资源 ---- */
    if (!cuda_load()) { printf("cuda_load failed\n"); return 1; }
    printf("fn: init=%p import=%p map=%p h2d=%p d2d=%p d2h=%p\n", (void*)cuInit_, (void*)cuImportExternalMemory_, (void*)cuExternalMemoryGetMappedBuffer_, (void*)cuMemcpyHtoD_, (void*)cuMemcpyDtoD_, (void*)cuMemcpyDtoH_);
    CUresult cr = cuInit(0);
    CUdevice cuDev = 0;
    CUcontext ctx = NULL;
    if (cr == CUDA_SUCCESS) cr = cuDeviceGet(&cuDev, 0);
    if (cr == CUDA_SUCCESS) cr = cuDevicePrimaryCtxRetain(&ctx, cuDev);
    { CUcontext c2 = NULL; int r2 = (int)cuCtxCreate_(&c2, 0, cuDev); int r3 = (int)cuCtxSetCurrent(c2); CUdeviceptr q = 0; int r4 = cuMemAlloc_ ? (int)cuMemAlloc_(&q, 4096) : -1; printf("ctxCreate=%d ctx=%p set=%d alloc=%d ptr=0x%llx\n", r2, (void*)c2, r3, r4, (unsigned long long)q); }
    if (cr == CUDA_SUCCESS) cr = cuCtxSetCurrent(ctx);
    printf("cuda init=%d\n", (int)cr);
    { CUdeviceptr own = 0; int ar = cuMemAlloc_ ? (int)cuMemAlloc_(&own, 4096) : -1; unsigned char tiny[4096] = {1}; int cr2 = (ar == 0 && cuMemcpyHtoD_) ? (int)cuMemcpyHtoD_(own, tiny, sizeof tiny) : -2; printf("self alloc=%d ptr=0x%llx h2d=%d\n", ar, (unsigned long long)own, cr2); }
    { CUcontext cur = NULL; int gr = cuCtxGetCurrent_ ? (int)cuCtxGetCurrent_(&cur) : -1; printf("ctx current=%p get=%d want=%p\n", (void*)cur, (int)gr, (void*)ctx); }
    if (cr != CUDA_SUCCESS) return 1;

    /* ---- 2. D3D12 侧：建可共享 buffer，导出 NT 句柄 ---- */
    ID3D12Device *dev = NULL;
    HRESULT hr = D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&dev);
    hrp("D3D12CreateDevice", hr);
    if (FAILED(hr)) return 1;

    D3D12_HEAP_PROPERTIES hp;
    memset(&hp, 0, sizeof hp);
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = 1;
    hp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC bd;
    memset(&bd, 0, sizeof bd);
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = planeBytes;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource *d3dRes = NULL;
    hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &bd,
                                      D3D12_RESOURCE_STATE_COMMON, NULL,
                                      __uuidof(ID3D12Resource), (void **)&d3dRes);
    hrp("CreateCommittedResource(SHARED, UAV)", hr);
    if (FAILED(hr)) return 1;

    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof sa);
    sa.nLength = sizeof sa;
    HANDLE d3dHandle = NULL;
    hr = dev->CreateSharedHandle(d3dRes, &sa, GENERIC_ALL, NULL, &d3dHandle);
    hrp("CreateSharedHandle(D3D12 resource)", hr);
    if (FAILED(hr)) return 1;

    /* 备选：CUDA 直接导入 D3D12 共享堆（CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_HEAP），
       资源由插件在堆内自行 placed，CUDA 映射整块堆 */
    ID3D12Heap *d3dHeap = NULL;
    HANDLE hh_heap = NULL;
    UINT64 heap_size = 0;
    int useHeap = 0;
    {
        D3D12_HEAP_DESC hdsc;
        memset(&hdsc, 0, sizeof hdsc);
        hdsc.SizeInBytes = ((planeBytes + (1 << 20) - 1) >> 20) << 20; /* 1 MiB 对齐 */
        hdsc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        hdsc.Properties.CreationNodeMask = 1;
        hdsc.Properties.VisibleNodeMask = 1;
        hdsc.Flags = D3D12_HEAP_FLAG_SHARED;
        HRESULT h2 = dev->CreateHeap(&hdsc, __uuidof(ID3D12Heap), (void **)&d3dHeap);
        hrp("CreateHeap(SHARED)", h2);
        if (SUCCEEDED(h2)) {
            HANDLE hh = NULL;
            SECURITY_ATTRIBUTES sa2;
            memset(&sa2, 0, sizeof sa2);
            sa2.nLength = sizeof sa2;
            h2 = dev->CreateSharedHandle(d3dHeap, &sa2, GENERIC_ALL, NULL, &hh);
            hrp("CreateSharedHandle(heap)", h2);
            if (SUCCEEDED(h2)) {
                hh_heap = hh;
                heap_size = hdsc.SizeInBytes;
                printf("heap handle=%p size=%llu\n", hh, (unsigned long long)hdsc.SizeInBytes);
            }
        }
    }

    CUexternalMemory vsExt = NULL, d3dExt = NULL;
    CUdeviceptr heapPtr = 0;
    CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd;
    memset(&hd, 0, sizeof hd);
    hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32;
    hd.handle.win32.handle = (void *)vex.handle;
    hd.size = (unsigned long long)vex.memorySize;
    cuCtxSetCurrent(ctx);
    cr = cuImportExternalMemory(&vsExt, &hd);
    printf("import VS memory=%d\n", (int)cr);

    CUdeviceptr vsPtr = 0;
    CUDA_EXTERNAL_MEMORY_BUFFER_DESC bdsc;
    memset(&bdsc, 0, sizeof bdsc);
    bdsc.offset = (unsigned long long)vex.offset;
    bdsc.size = (unsigned long long)vex.size;
    if (cr == CUDA_SUCCESS) cr = cuExternalMemoryGetMappedBuffer(&vsPtr, vsExt, &bdsc);
    printf("map VS plane=%d ptr=0x%llx\n", (int)cr, (unsigned long long)vsPtr);

    /* 先试堆导入：CUDA 对 D3D12_HEAP 的支持有 size 参数，和资源导入的路径不同 */
    if (hh_heap) {
        memset(&hd, 0, sizeof hd);
        hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_HEAP;
        hd.handle.win32.handle = (void *)hh_heap;
        hd.size = (unsigned long long)heap_size;
        CUexternalMemory heapExt = NULL;
        CUresult hcr = cuImportExternalMemory(&heapExt, &hd);
        printf("import D3D12 heap=%d ext=%p\n", (int)hcr, (void *)heapExt);
        if (hcr == CUDA_SUCCESS) {
            CUdeviceptr hp = 0;
            CUDA_EXTERNAL_MEMORY_BUFFER_DESC hb;
            memset(&hb, 0, sizeof hb);
            hb.offset = 0;
            hb.size = (unsigned long long)heap_size;
            CUresult mcr = cuExternalMemoryGetMappedBuffer(&hp, heapExt, &hb);
            printf("map D3D12 heap=%d ptr=0x%llx\n", (int)mcr, (unsigned long long)hp);
            if (mcr == CUDA_SUCCESS) heapPtr = hp;
        }
    }

    CUdeviceptr d3dPtr = heapPtr;   /* 堆路径可用时直接写堆内第 0 字节，插件再 placed 资源 */
    if (!heapPtr) {
        memset(&hd, 0, sizeof hd);
        hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE;
        hd.handle.win32.handle = (void *)d3dHandle;
        hd.size = 0;
        cr = cuImportExternalMemory(&d3dExt, &hd);
        printf("import D3D12 resource=%d\n", (int)cr);
        memset(&bdsc, 0, sizeof bdsc);
        bdsc.size = (unsigned long long)planeBytes;
        if (cr == CUDA_SUCCESS) cr = cuExternalMemoryGetMappedBuffer(&d3dPtr, d3dExt, &bdsc);
        printf("map D3D12 buffer=%d ptr=0x%llx\n", (int)cr, (unsigned long long)d3dPtr);
    }
    if (!vsPtr || !d3dPtr) return 1;

    /* ---- 4. 写测试图样到 VS plane，再拷到 D3D12 资源，读回比对 ---- */
    unsigned char *host = (unsigned char *)malloc(planeBytes);
    for (size_t i = 0; i < planeBytes; i++) host[i] = (unsigned char)(i * 7 + (i >> 8));
    { CUcontext cur = NULL; cuCtxGetCurrent_(&cur); if (cur != ctx) { printf("ctx switched: cur=%p -> %p\n", (void*)cur, (void*)ctx); cuCtxSetCurrent_(ctx); } }
    cr = cuMemcpyHtoD(vsPtr, host, planeBytes);
    printf("H2D into VS plane=%d\n", (int)cr);
    cr = cuMemcpyDtoD(d3dPtr, vsPtr, planeBytes);
    printf("D2D VS plane -> D3D12 (%s)=%d\n", heapPtr ? "heap" : "resource", (int)cr);

    unsigned char *back = (unsigned char *)malloc(planeBytes);
    memset(back, 0, planeBytes);
    printf("readback=%d\n", readback(d3dPtr, back, planeBytes));
    printf("bytes equal=%s\n", memcmp(host, back, planeBytes) == 0 ? "YES" : "NO");

    free(host);
    free(back);
    CloseHandle(d3dHandle);
    CloseHandle((HANDLE)vex.handle);
    d3dRes->Release();
    dev->Release();
    vsapi->freeFrame(f);
    vsapi->freeCore(core);
    return 0;
}
