/* 验证 VS R82 的 GPU 帧能否导出可被 CUDA 导入的句柄（Plan A 的可行性闸门）。
 * 只做三件事：拿 Vulkan core info（含导出能力位）、建 GPU 帧并取 plane、exportGPUPlane
 * 后把 handle 交给 cuImportExternalMemory。 */
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include <cuda.h>
#define VS_USE_LATEST_API
#include "VapourSynth4.h"
#include "VSVulkan4.h"

#define PF_YUV420P8 0 /* 占位，下面用格式名查找 */

#define CUDAAPI __stdcall
#define PKG "C:\\msys64\\clang64\\lib\\python3.14\\site-packages\\vapoursynth\\"

typedef const VSAPI *(VS_CC *GetVSAPIFn)(int);

/* CUDA external memory 的最小声明，避免依赖 cuda.h */
typedef struct {
    int version;
    unsigned int flags;
    int handleTypes;
    void *handle;
    unsigned long long size;
} CuExtMemHandleDesc;
typedef struct {
    int requestedHandleTypes;
    void *handle;
} CuExtMemBufferDesc;

int main(void) {
    (void)0;
    HMODULE hVS = LoadLibraryA(PKG "libvapoursynth.dll");
    if (!hVS) { printf("LoadLibrary VS failed: %lu\n", GetLastError()); return 1; }
    GetVSAPIFn getAPI = (GetVSAPIFn)GetProcAddress(hVS, "getVapourSynthAPI");
    const VSAPI *vsapi = getAPI(VAPOURSYNTH_API_VERSION);
    const VSVULKANAPI *vk = vsapi->getVulkanAPI();
    printf("VulkanAPI=%p\n", (const void *)vk);
    if (!vsapi) { printf("getVapourSynthAPI failed\n"); return 1; }

    char err[1024] = {0};
    VSCore *core = vsapi->createCore(0);
    if (!core) { printf("createCore failed\n"); return 1; }

    VSVulkanCoreInfo info;
    memset(&info, 0, sizeof info);
    char name[256] = {0};
    int r = vk->getVulkanCoreInfo(core, &info, name, sizeof name);
    printf("getVulkanCoreInfo=%d name=\"%s\" msg=\"%s\"\n", r, name, err);
    printf("device=%s mem=%lld budget=%lld exportHandleType=0x%x semExportHandleType=0x%x unified=%d\n",
           info.deviceName, (long long)info.deviceMemory, (long long)info.budget,
           info.exportHandleType, info.semaphoreExportHandleType, info.unifiedMemory);

    /* 建一个 640x360 YUV420P8 GPU 帧 */
    VSVideoFormat fmt;
    if (!vsapi->getVideoFormatByID(&fmt, pfYUV420P8, core)) { printf("no pfYUV420P8\n"); return 1; }
    const VSFrame *f = vk->newGPUVideoFrame(&fmt, 640, 360, NULL, core);
    if (!f) { printf("newGPUVideoFrame failed (msg=\"%s\")\n", err); return 1; }
    printf("residency=%d (2=gpu)\n", vsapi->getFrameResidency(f));

    VSVulkanPlaneInfo pi;
    memset(&pi, 0, sizeof pi);
    r = vk->getGPUPlane(f, 0, &pi);
    printf("getGPUPlane(0)=%d buffer=%p size=%llu sem=%p value=%llu\n",
           r, (void *)pi.buffer, (unsigned long long)pi.bufferSize,
           (void *)pi.readySemaphore, (unsigned long long)pi.readyValue);

    VSVulkanExportedMemory ex;
    memset(&ex, 0, sizeof ex);
    err[0] = 0;
    r = vk->exportGPUPlane(f, 0, &ex, err, sizeof err);
    printf("exportGPUPlane(0)=%d msg=\"%s\"\n", r, err);
    if (!r) {
        printf("memoryId=%llu memSize=%llu typeIdx=%u offset=%llu size=%llu handleType=0x%x handle=%p\n",
               (unsigned long long)ex.memoryId, (unsigned long long)ex.memorySize,
               ex.memoryTypeIndex, (unsigned long long)ex.offset,
               (unsigned long long)ex.size, ex.handleType, (void *)ex.handle);
        /* 用真 cuda.h 的类型结构，但函数动态装载，避免 MSVC 导入库的 libcmt 依赖 */
        HMODULE hCu = LoadLibraryA("nvcuda.dll");
        if (!hCu) { printf("no nvcuda.dll\n"); return 1; }
        typedef CUresult (CUDAAPI *fnInit)(unsigned int);
        typedef CUresult (CUDAAPI *fnDeviceGet)(CUdevice *, int);
        typedef CUresult (CUDAAPI *fnPrimCtx)(CUcontext *, CUdevice, unsigned int);
        typedef CUresult (CUDAAPI *fnCtxSetCur)(CUcontext);
        typedef CUresult (CUDAAPI *fnImport)(CUexternalMemory *, const CUDA_EXTERNAL_MEMORY_HANDLE_DESC *);
        typedef CUresult (CUDAAPI *fnMapBuf)(CUdeviceptr *, CUexternalMemory, const CUDA_EXTERNAL_MEMORY_BUFFER_DESC *);
        fnInit cuInit2 = (fnInit)GetProcAddress(hCu, "cuInit");
        fnDeviceGet cuDeviceGet2 = (fnDeviceGet)GetProcAddress(hCu, "cuDeviceGet");
        fnPrimCtx cuDevicePrimaryCtxRetain2 = (fnPrimCtx)GetProcAddress(hCu, "cuDevicePrimaryCtxRetain");
        fnCtxSetCur cuCtxSetCurrent2 = (fnCtxSetCur)GetProcAddress(hCu, "cuCtxSetCurrent");
        fnImport cuImportExternalMemory2 = (fnImport)GetProcAddress(hCu, "cuImportExternalMemory");
        fnMapBuf cuExternalMemoryGetMappedBuffer2 = (fnMapBuf)GetProcAddress(hCu, "cuExternalMemoryGetMappedBuffer");

        CUresult cr = cuInit2(0);
        CUcontext ctx = NULL;
        CUdevice dev = 0;
        if (cr == CUDA_SUCCESS) cr = cuDeviceGet2(&dev, 0);
        if (cr == CUDA_SUCCESS) cr = cuDevicePrimaryCtxRetain2(&ctx, dev, 0);
        if (cr == CUDA_SUCCESS) cr = cuCtxSetCurrent2(ctx);
        printf("cuda init=%d dev=%d ctx=%p\n", (int)cr, (int)dev, (void *)ctx);

        CUexternalMemory ext = NULL;
        CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd;
        memset(&hd, 0, sizeof hd);
        hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32;
        hd.handle.win32.handle = (void *)ex.handle;
        hd.size = (unsigned long long)ex.memorySize;
        cr = cuImportExternalMemory2(&ext, &hd);
        printf("cuImportExternalMemory=%d ext=%p\n", (int)cr, (void *)ext);
        if (cr == CUDA_SUCCESS) {
            CUdeviceptr ptr = 0;
            CUDA_EXTERNAL_MEMORY_BUFFER_DESC bd;
            memset(&bd, 0, sizeof bd);
            bd.offset = (unsigned long long)ex.offset;
            bd.size = (unsigned long long)ex.size;
            cr = cuExternalMemoryGetMappedBuffer2(&ptr, ext, &bd);
            printf("cuExternalMemoryGetMappedBuffer=%d ptr=0x%llx\n", (int)cr, (unsigned long long)ptr);
        }
    }
    vsapi->freeFrame(f);
    vsapi->freeCore(core);
    return 0;
}
