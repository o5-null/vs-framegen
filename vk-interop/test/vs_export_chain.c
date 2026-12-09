/* 端到端第二段验证：VapourSynth GPU 驻留帧 -> 导出 opaque 句柄 -> CUDA 导入
 * -> 映射 buffer -> 拷回主机 -> 逐字节校验常量内容。
 *
 * 这是 VS 帧进入「vf_vsgpu 零拷贝通道」的最后一段：mpv 侧拿到 VS 的 GPU 帧后，
 * 先 exportGPUPlane，再走和 nvdec 完全相同的 CUDA -> VkImage -> VO 路径。
 *
 * 用法：vs_export_chain.exe script.vpy [帧数]
 * 输出：每帧每平面的字节数、句柄、CUDA 导入结果、与期望常量是否一致、耗时。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <cuda.h>

#define VS_USE_LATEST_API
#define VSSCRIPT_USE_LATEST_API
#include "VSScript4.h"
#include "VapourSynth4.h"
#include "VSVulkan4.h"

#define PKG "C:\\msys64\\clang64\\lib\\python3.14\\site-packages\\vapoursynth\\"
#define CUDAAPI __stdcall

typedef const VSAPI *(VS_CC *GetVSAPIFn)(int);
typedef const VSSCRIPTAPI *(VS_CC *GetVSSAPIFn)(int);
typedef const char *(VS_CC *LastErrFn)(void);
typedef int (VS_CC *InitFn)(void);
typedef void (VS_CC *FinalizeFn)(void);

typedef CUresult (CUDAAPI *fnInit)(unsigned int);
typedef CUresult (CUDAAPI *fnDevGet)(CUdevice *, int);
typedef CUresult (CUDAAPI *fnPrimCtx)(CUcontext *, CUdevice, unsigned int);
typedef CUresult (CUDAAPI *fnCtxSet)(CUcontext);
typedef CUresult (CUDAAPI *fnImpMem)(CUexternalMemory *, const CUDA_EXTERNAL_MEMORY_HANDLE_DESC *);
typedef CUresult (CUDAAPI *fnMapBuf)(CUdeviceptr *, CUexternalMemory, const CUDA_EXTERNAL_MEMORY_BUFFER_DESC *);
typedef CUresult (CUDAAPI *fnDtoH)(void *, CUdeviceptr, size_t);
typedef CUresult (CUDAAPI *fnErrStr)(const char **, CUresult);

static fnInit pInit;
static fnDevGet pDevGet;
static fnPrimCtx pPrimCtx;
static fnCtxSet pCtxSet;
static fnImpMem pImpMem;
static fnMapBuf pMapBuf;
static fnDtoH pDtoH;
static fnErrStr pErrStr;

#define CC(x) do { CUresult r_ = (x); if (r_ != CUDA_SUCCESS) { \
    const char *s_ = "?"; if (pErrStr) pErrStr(&s_, r_); \
    printf("CUDA %s -> %d (%s)\n", #x, (int)r_, s_); return 0; } } while (0)

static HANDLE gEv;
static const VSFrame *gFrame;
static char gErr[512];

static void VS_CC frameDone(void *ud, const VSFrame *f, int n, VSNode *node, const char *errorMsg)
{
    (void)ud; (void)node; (void)n;
    gFrame = f;
    if (errorMsg)
        snprintf(gErr, sizeof gErr, "%s", errorMsg);
    SetEvent(gEv);
}

static int cuda_setup(void)
{
    HMODULE hCu = LoadLibraryA("nvcuda.dll");
    if (!hCu) { printf("no nvcuda.dll\n"); return 0; }
    pInit = (fnInit)GetProcAddress(hCu, "cuInit");
    pDevGet = (fnDevGet)GetProcAddress(hCu, "cuDeviceGet");
    pPrimCtx = (fnPrimCtx)GetProcAddress(hCu, "cuDevicePrimaryCtxRetain");
    pCtxSet = (fnCtxSet)GetProcAddress(hCu, "cuCtxSetCurrent");
    pImpMem = (fnImpMem)GetProcAddress(hCu, "cuImportExternalMemory");
    pMapBuf = (fnMapBuf)GetProcAddress(hCu, "cuExternalMemoryGetMappedBuffer");
    pDtoH = (fnDtoH)GetProcAddress(hCu, "cuMemcpyDtoH_v2");
    pErrStr = (fnErrStr)GetProcAddress(hCu, "cuGetErrorString");
    if (!pInit || !pDevGet || !pPrimCtx || !pCtxSet || !pImpMem || !pMapBuf || !pDtoH) {
        printf("missing CUDA symbols\n");
        return 0;
    }
    CUresult r = pInit(0);
    CUdevice dev = 0;
    CUcontext ctx = NULL;
    if (r == CUDA_SUCCESS) r = pDevGet(&dev, 0);
    if (r == CUDA_SUCCESS) r = pPrimCtx(&ctx, dev, 0);
    if (r == CUDA_SUCCESS) r = pCtxSet(ctx);
    printf("cuda boot=%d dev=%d ctx=%p\n", (int)r, (int)dev, (void *)ctx);
    return r == CUDA_SUCCESS;
}

/* 常量期望值：YUV420P8 color=[100,128,128] */
static const int expected[3] = { 100, 128, 128 };

static int check_plane(const VSVULKANAPI *vk, CUexternalMemory ext, uint64_t offset,
                       uint64_t size, int plane, const unsigned char *host,
                       int w, int h)
{
    CUdeviceptr ptr = 0;
    CUDA_EXTERNAL_MEMORY_BUFFER_DESC bd;
    memset(&bd, 0, sizeof bd);
    bd.offset = offset;
    bd.size = size;
    CC(pMapBuf(&ptr, ext, &bd));
    CC(pDtoH((void *)host, ptr, size));

    int pw = plane ? (w + 1) / 2 : w;
    int ph = plane ? (h + 1) / 2 : h;
    size_t n = (size_t)pw * ph;
    if (n > size)
        n = size;
    int mismatch = 0;
    for (size_t i = 0; i < n; i++) {
        if (host[i] != (unsigned char)expected[plane]) {
            if (mismatch < 3)
                printf("    平面 %d 第 %zu 字节 = %d，期望 %d\n",
                       plane, i, host[i], expected[plane]);
            mismatch++;
        }
    }
    printf("    平面 %d: %dx%d %llu 字节 (offset=%llu) 导入=%s 校验 %s (mismatch=%d/%zu)\n",
           plane, pw, ph, (unsigned long long)size, (unsigned long long)offset,
           ptr ? "ok" : "?", mismatch ? "FAIL" : "MATCH", mismatch, n);
    return mismatch == 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) { printf("usage: %s script.vpy [frames]\n", argv[0]); return 2; }
    int count = argc > 2 ? atoi(argv[2]) : 3;

    HMODULE hVS = LoadLibraryA(PKG "libvapoursynth.dll");
    HMODULE hSS = LoadLibraryA(PKG "libvsscript.dll");
    if (!hVS || !hSS) { printf("LoadLibrary failed: %lu\n", GetLastError()); return 1; }

    const VSAPI *vsapi = ((GetVSAPIFn)GetProcAddress(hVS, "getVapourSynthAPI"))(VAPOURSYNTH_API_VERSION);
    const VSSCRIPTAPI *sapi = ((GetVSSAPIFn)GetProcAddress(hSS, "getVSScriptAPI"))(VSSCRIPT_API_VERSION);
    InitFn pssInit = (InitFn)GetProcAddress(hSS, "vsscript_init");
    FinalizeFn pssFin = (FinalizeFn)GetProcAddress(hSS, "vsscript_finalize");
    if (!vsapi || !sapi) { printf("api null\n"); return 1; }
    if (pssInit && pssInit() != 0) { printf("vsscript_init failed\n"); return 1; }

    const VSVULKANAPI *vk = vsapi->getVulkanAPI();
    if (!vk) { printf("no VSVulkanAPI\n"); return 1; }

    char msg[1024] = {0};
    VSScript *e = sapi->createScript(NULL);
    int ev = sapi->evaluateFile(e, argv[1]);
    if (ev != 0 || sapi->getExitCode(e) != 0) {
        printf("script error: eval=%d exit=%d msg=%s\n", ev, sapi->getExitCode(e),
               sapi->getError(e) ? sapi->getError(e) : "(null)");
        return 1;
    }

    VSNode *node = sapi->getOutputNodeEx(e, 0, sgfAllowGPUResident);
    if (!node) { printf("getOutputNodeEx NULL\n"); return 1; }

    VSCore *core = sapi->getCore(e);
    VSVulkanCoreInfo ci;
    memset(&ci, 0, sizeof ci);
    vk->getVulkanCoreInfo(core, &ci, msg, sizeof msg);
    printf("VS 设备: %s export=0x%x semExport=0x%x msg=\"%s\"\n",
           ci.deviceName, ci.exportHandleType, ci.semaphoreExportHandleType, msg);

    const VSVideoInfo *vi = vsapi->getVideoInfo(node);
    if (!vi) { printf("no video info\n"); return 1; }
    int w = vi->width, h = vi->height;
    printf("帧: %dx%d 长度=%d\n", w, h, vi->numFrames);

    if (!cuda_setup())
        return 1;

    gEv = CreateEvent(NULL, FALSE, FALSE, NULL);
    unsigned char *host = malloc((size_t)w * h * 2);
    int ok = 1;
    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    for (int n = 0; n < count; n++) {
        gFrame = NULL;
        gErr[0] = 0;
        vsapi->getFrameAsync(n, node, frameDone, NULL);
        if (WaitForSingleObject(gEv, 60000) != WAIT_OBJECT_0 || !gFrame) {
            printf("frame %d failed: %s\n", n, gErr[0] ? gErr : "(no frame)");
            ok = 0;
            break;
        }
        const VSFrame *f = gFrame;
        int resid = vsapi->getFrameResidency(f);
        // 读之前必须等 GPU 侧完成（VS 文档要求 waitGPUFrame）
        int wr = vk->waitGPUFrame(f, msg, sizeof msg);

        CUexternalMemory cached_ext = NULL;
        uint64_t cached_id = 0;
        for (int p = 0; p < 3; p++) {
            VSVulkanPlaneInfo pi;
            memset(&pi, 0, sizeof pi);
            int gr = vk->getGPUPlane(f, p, &pi);
            VSVulkanExportedMemory ex;
            memset(&ex, 0, sizeof ex);
            msg[0] = 0;
            int er = vk->exportGPUPlane(f, p, &ex, msg, sizeof msg);
            if (n == 0)
                printf("  帧0 平面 %d: getGPUPlane=%d buffer=%p size=%llu | export=%d handle=0x%llx "
                       "memId=%llu memSize=%llu typeIdx=%u offset=%llu size=%llu msg=\"%s\"\n",
                       p, gr, (void *)pi.buffer, (unsigned long long)pi.bufferSize, er,
                       (unsigned long long)ex.handle, (unsigned long long)ex.memoryId,
                       (unsigned long long)ex.memorySize, ex.memoryTypeIndex,
                       (unsigned long long)ex.offset, (unsigned long long)ex.size, msg);
            if (er || !ex.handle) { ok = 0; break; }

            if (!cached_ext || cached_id != ex.memoryId) {
                CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd;
                memset(&hd, 0, sizeof hd);
                hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32;
                hd.handle.win32.handle = (void *)ex.handle;
                hd.size = (unsigned long long)ex.memorySize;
                CC(pImpMem(&cached_ext, &hd));
                cached_id = ex.memoryId;
            } else {
                CloseHandle((HANDLE)ex.handle);
            }
            if (!check_plane(vk, cached_ext, ex.offset, ex.size, p, host, w, h))
                ok = 0;
        }
        vsapi->freeFrame(f);
        if (!ok)
            break;
        if (n == 0)
            printf("  帧0 residency=%d waitGPUFrame=%d\n", resid, wr);
    }

    QueryPerformanceCounter(&t1);
    double ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / freq.QuadPart;
    printf("结果: %s，%d 帧 %.2f ms 总计 %.2f ms/帧\n",
           ok ? "ALL MATCH" : "FAIL", count, ms, ms / count);

    free(host);
    CloseHandle(gEv);
    vsapi->freeNode(node);
    sapi->freeScript(e);
    if (pssFin) pssFin();
    return ok ? 0 : 1;
}
