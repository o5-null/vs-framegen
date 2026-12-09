/* D3D12 中转路径验证：VS Vulkan plane --cuImport--> CUDA --cuMemcpyDtoD--> D3D12 共享堆
 * 证明「VS 帧 → D3D12 资源」全程不经过 CPU（只付一次显存内拷贝）。
 * 用法: vs_d3d12_clean.exe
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

#define PKG "C:\\msys64\\clang64\\lib\\python3.14\\site-packages\\vapoursynth\\"
typedef const VSAPI *(VS_CC *GetVSAPIFn)(int);

static int fail(const char *what, int rc) { printf("%s failed rc=%d\n", what, rc); return 1; }

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const int W = 1920, H = 1080;

    /* ---- D3D12：先建共享堆并取句柄（CUDA 需要先于 D3D12 初始化会踩坑，这里先建对象不影响） ---- */
    ID3D12Device *dev = NULL;
    HRESULT hr = D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&dev);
    if (FAILED(hr)) return fail("D3D12CreateDevice", (int)hr);

    D3D12_HEAP_DESC hdsc;
    memset(&hdsc, 0, sizeof hdsc);
    hdsc.SizeInBytes = 8 << 20;
    hdsc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hdsc.Properties.CreationNodeMask = 1;
    hdsc.Properties.VisibleNodeMask = 1;
    hdsc.Flags = D3D12_HEAP_FLAG_SHARED;
    ID3D12Heap *heap = NULL;
    hr = dev->CreateHeap(&hdsc, __uuidof(ID3D12Heap), (void **)&heap);
    if (FAILED(hr)) return fail("CreateHeap", (int)hr);
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof sa);
    sa.nLength = sizeof sa;
    HANDLE heapHandle = NULL;
    hr = dev->CreateSharedHandle(heap, &sa, GENERIC_ALL, NULL, &heapHandle);
    if (FAILED(hr)) return fail("CreateSharedHandle(heap)", (int)hr);
    printf("D3D12 heap ready: handle=%p size=%llu\n", heapHandle,
           (unsigned long long)hdsc.SizeInBytes);

    /* ---- VS：GPU 帧 + 导出 plane 0 ---- */
    HMODULE hVS = LoadLibraryA(PKG "libvapoursynth.dll");
    if (!hVS) return fail("LoadLibrary(libvapoursynth)", (int)GetLastError());
    const VSAPI *vsapi = ((GetVSAPIFn)GetProcAddress(hVS, "getVapourSynthAPI"))(VAPOURSYNTH_API_VERSION);
    const VSVULKANAPI *vk = vsapi->getVulkanAPI();
    VSCore *core = vsapi->createCore(0);
    char err[1024] = {0};
    VSVideoFormat fmt;
    vsapi->getVideoFormatByID(&fmt, pfYUV420P8, core);
    const VSFrame *frame = vk->newGPUVideoFrame(&fmt, W, H, NULL, core);
    if (!frame) return fail("newGPUVideoFrame", -1);
    VSVulkanExportedMemory vex;
    memset(&vex, 0, sizeof vex);
    int r = vk->exportGPUPlane(frame, 0, &vex, err, sizeof err);
    if (r) { printf("exportGPUPlane: %s\n", err); return 1; }
    printf("VS plane exported: off=%llu size=%llu memSize=%llu\n",
           (unsigned long long)vex.offset, (unsigned long long)vex.size,
           (unsigned long long)vex.memorySize);

    /* ---- CUDA：单一路径，cuInit -> ctxCreate -> set -> import -> map ---- */
    HMODULE hCu = LoadLibraryA("nvcuda.dll");
    if (!hCu) return fail("LoadLibrary(nvcuda)", (int)GetLastError());
#define SYM(name) GetProcAddress(hCu, name)
    CUresult (*pInit)(unsigned) = (CUresult (*)(unsigned))SYM("cuInit");
    CUresult (*pDevGet)(CUdevice *, int) = (CUresult (*)(CUdevice *, int))SYM("cuDeviceGet");
    CUresult (*pCtxCreate)(CUcontext *, unsigned, CUdevice) = (CUresult (*)(CUcontext *, unsigned, CUdevice))SYM("cuCtxCreate_v2");
    CUresult (*pCtxSet)(CUcontext) = (CUresult (*)(CUcontext))SYM("cuCtxSetCurrent");
    CUresult (*pImport)(CUexternalMemory *, const CUDA_EXTERNAL_MEMORY_HANDLE_DESC *) =
        (CUresult (*)(CUexternalMemory *, const CUDA_EXTERNAL_MEMORY_HANDLE_DESC *))SYM("cuImportExternalMemory");
    CUresult (*pMap)(CUdeviceptr *, CUexternalMemory, const CUDA_EXTERNAL_MEMORY_BUFFER_DESC *) =
        (CUresult (*)(CUdeviceptr *, CUexternalMemory, const CUDA_EXTERNAL_MEMORY_BUFFER_DESC *))SYM("cuExternalMemoryGetMappedBuffer");
    CUresult (*pH2D)(CUdeviceptr, const void *, size_t) = (CUresult (*)(CUdeviceptr, const void *, size_t))SYM("cuMemcpyHtoD_v2");
    CUresult (*pD2D)(CUdeviceptr, CUdeviceptr, size_t) = (CUresult (*)(CUdeviceptr, CUdeviceptr, size_t))SYM("cuMemcpyDtoD_v2");
    CUresult (*pD2H)(void *, CUdeviceptr, size_t) = (CUresult (*)(void *, CUdeviceptr, size_t))SYM("cuMemcpyDtoH_v2");
    CUresult (*pAlloc)(CUdeviceptr *, size_t) = (CUresult (*)(CUdeviceptr *, size_t))SYM("cuMemAlloc_v2");
    if (!pInit || !pDevGet || !pCtxCreate || !pCtxSet || !pImport || !pMap || !pH2D || !pD2D || !pD2H || !pAlloc)
        return fail("resolve cuda symbols", -1);

    if ((r = (int)pInit(0))) return fail("cuInit", r);
    CUdevice cdev = 0;
    if ((r = (int)pDevGet(&cdev, 0))) return fail("cuDeviceGet", r);
    CUcontext ctx = NULL;
    if ((r = (int)pCtxCreate(&ctx, 0, cdev))) return fail("cuCtxCreate", r);
    if ((r = (int)pCtxSet(ctx))) return fail("cuCtxSetCurrent", r);
    CUdeviceptr probe = 0;
    r = (int)pAlloc(&probe, 1 << 20);
    printf("cuda ctx=%p alloc=%d ptr=0x%llx\n", (void *)ctx, r, (unsigned long long)probe);
    if (r) return 1;

    CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd;
    memset(&hd, 0, sizeof hd);
    hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32;
    hd.handle.win32.handle = (void *)vex.handle;
    hd.size = (unsigned long long)vex.memorySize;
    CUexternalMemory vsMem = NULL;
    if ((r = (int)pImport(&vsMem, &hd))) return fail("import VS memory", r);
    CUdeviceptr vsPtr = 0;
    CUDA_EXTERNAL_MEMORY_BUFFER_DESC bd;
    memset(&bd, 0, sizeof bd);
    bd.offset = (unsigned long long)vex.offset;
    bd.size = (unsigned long long)vex.size;
    if ((r = (int)pMap(&vsPtr, vsMem, &bd))) return fail("map VS plane", r);
    printf("VS plane mapped at 0x%llx\n", (unsigned long long)vsPtr);

    memset(&hd, 0, sizeof hd);
    hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_HEAP;
    hd.handle.win32.handle = (void *)heapHandle;
    hd.size = (unsigned long long)hdsc.SizeInBytes;
    CUexternalMemory heapMem = NULL;
    if ((r = (int)pImport(&heapMem, &hd))) return fail("import D3D12 heap", r);
    CUdeviceptr heapPtr = 0;
    memset(&bd, 0, sizeof bd);
    bd.size = (unsigned long long)hdsc.SizeInBytes;
    if ((r = (int)pMap(&heapPtr, heapMem, &bd))) return fail("map D3D12 heap", r);
    printf("D3D12 heap mapped at 0x%llx\n", (unsigned long long)heapPtr);

    /* ---- 数据路径：host -> VS plane -> D3D12 heap -> host 比对 ---- */
    size_t n = (size_t)vex.size;
    unsigned char *src = (unsigned char *)malloc(n);
    unsigned char *back = (unsigned char *)malloc(n);
    for (size_t i = 0; i < n; i++) src[i] = (unsigned char)((i * 31) ^ (i >> 7));
    memset(back, 0, n);
    printf("H2D(host->VS plane)=%d\n", (int)pH2D(vsPtr, src, n));
    printf("D2D(VS plane->D3D12)=%d\n", (int)pD2D(heapPtr, vsPtr, n));
    printf("D2H(D3D12->host)=%d\n", (int)pD2H(back, heapPtr, n));
    printf("bytes equal=%s\n", memcmp(src, back, n) == 0 ? "YES" : "NO");

    /* 反向：D3D12 -> VS plane，验证「插件把结果写回 VS 帧」这条方向 */ {
        unsigned char *src2 = (unsigned char *)malloc(n);
        unsigned char *back2 = (unsigned char *)malloc(n);
        for (size_t i = 0; i < n; i++) src2[i] = (unsigned char)((i * 17) ^ (i >> 5));
        memset(back2, 0, n);
        int a = (int)pH2D(heapPtr, src2, n);
        int b = (int)pD2D(vsPtr, heapPtr, n);
        int c = (int)pD2H(back2, vsPtr, n);
        printf("reverse H2D=%d D2D(heap->VS plane)=%d D2H=%d equal=%s\n", a, b, c,
               memcmp(src2, back2, n) == 0 ? "YES" : "NO");
        free(src2); free(back2);
    }

    free(src);
    free(back);
    CloseHandle(heapHandle);
    CloseHandle((HANDLE)vex.handle);
    heap->Release();
    dev->Release();
    vsapi->freeFrame(frame);
    vsapi->freeCore(core);
    return 0;
}
