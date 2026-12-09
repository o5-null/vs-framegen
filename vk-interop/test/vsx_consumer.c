// vsx_consumer.c — 纯 C 建图 + 环形队列消费端：验证 VS GPU 平面导出的跨 API 交接
// 图：BlankClip(YUV420P8) -> std.GPUUpload -> vsxexport.Export
// 消费端用 CUDA 导入手柄，等 ready 时间线，读回校验后发 done 时间线信号
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "VapourSynth4.h"
#include "VSVulkan4.h"

#include "../vs-plugin/vsx_ring.h"

#define PKG "C:\\msys64\\clang64\\lib\\python3.14\\site-packages\\vapoursynth\\"
#define PLUGIN_DIR "E:\\code\\dlssg-vfi\\work\\vk-interop\\vs-plugin"

// ---- CUDA driver API（动态解析，无 import lib；不包含 cuda.h，避免版本宏）----
typedef int CUresult;
typedef struct CUctx_st *CUcontext;
typedef struct CUexternalMemory_st *CUexternalMemory;
typedef struct CUexternalSemaphore_st *CUexternalSemaphore;
typedef CUresult (*cuInit_t)(unsigned int);
typedef CUresult (*cuImportExternalMemory_t)(CUexternalMemory *, const void *);
typedef CUresult (*cuExternalMemoryGetMappedBuffer_t)(void **, CUexternalMemory, const void *);
typedef CUresult (*cuMemcpyDtoH_v2_t)(void *, unsigned long long, size_t);
typedef CUresult (*cuImportExternalSemaphore_t)(CUexternalSemaphore *, const void *);
typedef CUresult (*cuSignalExternalSemaphoresAsync_t)(const CUexternalSemaphore *, const void *, unsigned int, int);
typedef CUresult (*cuWaitExternalSemaphoresAsync_t)(const CUexternalSemaphore *, const void *, unsigned int, int);
typedef CUresult (*cuCtxSetCurrent_t)(CUcontext);
typedef CUresult (*cuDevicePrimaryCtxRetain_t)(CUcontext *, int);

static cuInit_t p_cuInit;
static cuImportExternalMemory_t p_cuImportExternalMemory;
static cuExternalMemoryGetMappedBuffer_t p_cuExternalMemoryGetMappedBuffer;
static cuMemcpyDtoH_v2_t p_cuMemcpyDtoH;
static cuImportExternalSemaphore_t p_cuImportSem;
static cuSignalExternalSemaphoresAsync_t p_cuSignal;
static cuWaitExternalSemaphoresAsync_t p_cuWait;
static cuCtxSetCurrent_t p_cuCtxSetCurrent;
static cuDevicePrimaryCtxRetain_t p_cuPrimaryCtxRetain;

typedef CUresult (*cuDeviceGetCount_t)(int *);
typedef CUresult (*cuDeviceGet_t)(int *, int);
typedef CUresult (*cuDeviceGetLuid_t)(char *, unsigned int *, int);
static cuDeviceGetCount_t p_cuDeviceGetCount;
static cuDeviceGet_t p_cuDeviceGet;
static cuDeviceGetLuid_t p_cuDeviceGetLuid;

static int load_cuda(void)
{
    HMODULE h = LoadLibraryA("nvcuda.dll");
    if (!h) { printf("nvcuda.dll missing\n"); return -1; }
    p_cuInit = (cuInit_t)GetProcAddress(h, "cuInit");
    p_cuImportExternalMemory = (cuImportExternalMemory_t)GetProcAddress(h, "cuImportExternalMemory");
    p_cuExternalMemoryGetMappedBuffer = (cuExternalMemoryGetMappedBuffer_t)GetProcAddress(h, "cuExternalMemoryGetMappedBuffer");
    p_cuMemcpyDtoH = (cuMemcpyDtoH_v2_t)GetProcAddress(h, "cuMemcpyDtoH_v2");
    p_cuImportSem = (cuImportExternalSemaphore_t)GetProcAddress(h, "cuImportExternalSemaphore");
    p_cuSignal = (cuSignalExternalSemaphoresAsync_t)GetProcAddress(h, "cuSignalExternalSemaphoresAsync");
    p_cuWait = (cuWaitExternalSemaphoresAsync_t)GetProcAddress(h, "cuWaitExternalSemaphoresAsync");
    p_cuCtxSetCurrent = (cuCtxSetCurrent_t)GetProcAddress(h, "cuCtxSetCurrent");
    p_cuPrimaryCtxRetain = (cuDevicePrimaryCtxRetain_t)GetProcAddress(h, "cuDevicePrimaryCtxRetain");
    p_cuDeviceGetCount = (cuDeviceGetCount_t)GetProcAddress(h, "cuDeviceGetCount");
    p_cuDeviceGet = (cuDeviceGet_t)GetProcAddress(h, "cuDeviceGet");
    p_cuDeviceGetLuid = (cuDeviceGetLuid_t)GetProcAddress(h, "cuDeviceGetLuid");
    return (p_cuInit && p_cuImportExternalMemory && p_cuExternalMemoryGetMappedBuffer && p_cuMemcpyDtoH &&
            p_cuImportSem && p_cuSignal && p_cuWait && p_cuCtxSetCurrent && p_cuPrimaryCtxRetain) ? 0 : -1;
}

// ---- 环形队列：静态链接时插件与 exe 各有一份，必须从已加载的插件 DLL 里取 ----
static int (*p_ring_ready)(void);
static int (*p_ring_pop)(VsxFrame *, int);

#define MAX_IMPORTS 8
typedef struct { uint64_t id; CUexternalMemory mem; void *devptr; } Imported;
static Imported g_imports[MAX_IMPORTS];
static int g_nimports;

#define MAX_SEMS 8
typedef struct { int64_t handle; CUexternalSemaphore sem; } SemEntry;
static SemEntry g_sems[MAX_SEMS];
static int g_nsems;

static CUexternalSemaphore get_sem(int64_t handle, int32_t htype)
{
    if (!handle) return NULL;
    for (int i = 0; i < g_nsems; i++)
        if (g_sems[i].handle == handle) return g_sems[i].sem;
    if (g_nsems >= MAX_SEMS) return NULL;
    struct { uint32_t type; uint32_t pad0; void *handle; const char *name; uint32_t flags; } d;
    memset(&d, 0, sizeof(d));
    d.type = (uint32_t)htype;   // CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_WIN32 = 10
    d.handle = (void *)(uintptr_t)handle;
    CUexternalSemaphore sem = NULL;
    if (p_cuImportSem(&sem, &d) != 0) return NULL;
    g_sems[g_nsems].handle = handle;
    g_sems[g_nsems].sem = sem;
    g_nsems++;
    return sem;
}

static void *get_plane_ptr(VsxFrame *rf, int p)
{
    VsxPlane *pl = &rf->planes[p];
    for (int i = 0; i < g_nimports; i++)
        if (g_imports[i].id == pl->memoryId) return (uint8_t *)g_imports[i].devptr + pl->offset;
    if (g_nimports >= MAX_IMPORTS) return NULL;

    struct { uint32_t type; uint32_t pad0; void *handle; const char *name; unsigned long long size; uint32_t flags; uint32_t pad1; } md;
    memset(&md, 0, sizeof(md));
    // VkExternalMemoryHandleTypeFlagBits -> CUexternalMemoryHandleType
    // VK 0x2=OPAQUE_WIN32, 0x20=D3D12_HEAP, 0x40=D3D12_RESOURCE
    md.type = (pl->handleType == 0x20) ? 0x10u : (pl->handleType == 0x40 ? 0x20u : 1u);
    md.handle = (void *)(uintptr_t)pl->handle;
    md.size = pl->allocSize ? pl->allocSize : pl->offset + pl->size;   // 整个分配大小
    // DEBUG：逐个尝试 CUDA handle type，找出可用映射
    static int try_types = -1;
    if (try_types < 0) try_types = getenv("VSX_TRY_TYPES") != NULL;
    if (try_types && p == 0 && rf->n == 0) {
        DWORD hi = 0;
        BOOL okH = GetHandleInformation((HANDLE)(uintptr_t)pl->handle, &hi);
        printf("plane0 handle=%lld info=%d err=%lu size=%llu off=%llu\n",
               (long long)pl->handle, okH, okH ? 0 : GetLastError(),
               (unsigned long long)pl->size, (unsigned long long)pl->offset);
        uint32_t cand[] = { 1, 2, 3, 4, 0x10, 0x20, 0x40 };
        unsigned long long sizes[] = { pl->allocSize, pl->size, pl->offset + pl->size, 0 };
        for (int i = 0; i < 7; i++) {
            md.type = cand[i];
            for (int s = 0; s < 4; s++) {
                md.size = sizes[s];
                CUexternalMemory m2 = NULL;
                CUresult r2 = p_cuImportExternalMemory(&m2, &md);
                if (r2 == 0) printf("OK cu type 0x%x size=%llu\n", cand[i], sizes[s]);
                else if (i == 0) printf("try cu type 0x%x size=%llu -> rc=%d\n", cand[i], sizes[s], r2);
            }
        }
        md.type = 1;
        md.size = pl->allocSize;
    }
    CUexternalMemory mem = NULL;
    CUresult irc = p_cuImportExternalMemory(&mem, &md);
    if (irc != 0) { printf("import mem failed rc=%d vkhtype=0x%x (id=%llu)\n", irc, pl->handleType, (unsigned long long)pl->memoryId); return NULL; }

    struct { unsigned long long offset; unsigned long long size; uint32_t flags; uint32_t pad; } bd;
    memset(&bd, 0, sizeof(bd));
    bd.offset = 0;
    bd.size = pl->offset + pl->size;
    void *devptr = NULL;
    CUresult brc = p_cuExternalMemoryGetMappedBuffer(&devptr, mem, &bd);
    if (brc != 0) { printf("map buffer failed rc=%d\n", brc); return NULL; }

    g_imports[g_nimports].id = pl->memoryId;
    g_imports[g_nimports].mem = mem;
    g_imports[g_nimports].devptr = devptr;
    g_nimports++;
    return (uint8_t *)devptr + pl->offset;
}

typedef struct {
    const VSAPI *vsapi;
    int frame, total, mismatches, ok;
    const VSFrame *f;
    int n;
    char err[512];
} Ctx;

static void frame_done(void *ud, const VSFrame *f, int n, VSNode *node, const char *errmsg)
{
    Ctx *c = (Ctx *)ud;
    if (errmsg) { snprintf(c->err, sizeof c->err, "%s", errmsg); c->mismatches++; c->ok = 1; return; }
    fprintf(stderr, "[consumer] callback n=%d f=%p\n", n, (void *)f);
    c->f = f;
    c->n = n;
    c->ok = 1;
}

// 主线程消费：取一帧记录、读回校验、发 done 时间线信号，最后释放 VS 帧
static int consume(Ctx *c)
{
    if (c->err[0]) { printf("frame %d error: %s\n", c->n, c->err); c->err[0] = 0; c->vsapi->freeFrame(c->f); return -1; }
    VsxFrame rf;
    int have = p_ring_pop(&rf, 2000);
    if (have != 1) { printf("frame %d: ring pop=%d\n", c->n, have); c->vsapi->freeFrame(c->f); return -1; }

    // 等生产者 ready 时间线
    if (rf.readyHandle) {
        CUexternalSemaphore sem = get_sem(rf.readyHandle, rf.readyHandleType);
        if (sem) {
            uint64_t v = rf.readyValue;
            struct { CUexternalSemaphore sem; uint64_t value; uint32_t flags; uint32_t pad; } w = { sem, v, 0, 0 };
            if (p_cuWait(&sem, &w, 1, 0) != 0) printf("wait ready failed\n");
        }
    }

    int bad = 0;
    uint64_t sum = 0;
    for (int p = 0; p < rf.nplanes; p++) {
        if (!rf.planes[p].handle) continue;
        uint8_t *ptr = (uint8_t *)get_plane_ptr(&rf, p);
        if (!ptr) { bad++; continue; }
        size_t w = rf.planes[p].width, h = rf.planes[p].height;
        size_t bytes = w * h;
        uint8_t *buf = (uint8_t *)malloc(bytes);
        if (p_cuMemcpyDtoH(buf, (unsigned long long)(uintptr_t)ptr, bytes) != 0) { printf("plane %d copy failed\n", p); bad++; free(buf); continue; }
        for (size_t i = 0; i < 64 && i < bytes; i++) sum += buf[i];
        uint8_t expect = p == 0 ? 100 : 128;
        if (buf[0] != expect || buf[bytes - 1] != expect) { printf("plane %d bytes %u/%u expect %u\n", p, buf[0], buf[bytes - 1], expect); bad++; }
        free(buf);
    }
    printf("frame %d: planes=%d bad=%d sum=%llu\n", c->n, rf.nplanes, bad, (unsigned long long)sum);
    if (bad) c->mismatches++;

    // 读完后在 done 时间线上发信号
    if (rf.doneHandle) {
        CUexternalSemaphore sem = get_sem(rf.doneHandle, rf.doneHandleType);
        if (sem) {
            struct { CUexternalSemaphore sem; uint64_t value; uint32_t flags; uint32_t pad; } s = { sem, rf.doneValue, 0, 0 };
            if (p_cuSignal(&sem, &s, 1, 0) != 0) printf("done signal failed\n");
        }
    }

    c->vsapi->freeFrame(c->f);
    c->f = NULL;
    c->frame++;
    return 0;
}

int main(void)
{
    if (load_cuda() != 0) { printf("cuda load failed\n"); return 1; }
    p_cuInit(0);

    HMODULE hVS = LoadLibraryA(PKG "libvapoursynth.dll");
    if (!hVS) { printf("LoadLibrary(vs) failed %lu\n", GetLastError()); return 1; }
    const VSAPI *vsapi = ((const VSAPI *(*)(int))GetProcAddress(hVS, "getVapourSynthAPI"))(VAPOURSYNTH_API_VERSION);
    if (!vsapi) { printf("getVapourSynthAPI failed\n"); return 1; }

    SetEnvironmentVariableA("VAPOURSYNTH_EXTRA_PLUGIN_PATH", PLUGIN_DIR);

    VSCore *core = vsapi->createCore(0);
    if (!core) { printf("createCore failed\n"); return 1; }

    // 选与 VS 同一块 GPU 的 CUDA 设备（双 3080 时必须按 LUID 匹配）
    int cu_dev = 0;
    const VSVULKANAPI *vk = (const VSVULKANAPI *)vsapi->getVulkanAPI();
    if (vk) {
        VSVulkanCoreInfo info;
        memset(&info, 0, sizeof info);
        char msg[256] = { 0 };
        if (vk->getVulkanCoreInfo(core, &info, msg, sizeof msg) == 0) {
            printf("VS device: %s luidValid=%d export=0x%x budget=%lld\n",
                   info.deviceName, info.deviceLUIDValid, info.exportHandleType,
                   (long long)info.budget);
            if (info.deviceLUIDValid && p_cuDeviceGetCount && p_cuDeviceGet && p_cuDeviceGetLuid) {
                int n = 0;
                p_cuDeviceGetCount(&n);
                for (int i = 0; i < n; i++) {
                    int dev = 0;
                    p_cuDeviceGet(&dev, i);
                    char luid[8] = { 0 };
                    unsigned int mask = 0;
                    if (p_cuDeviceGetLuid(luid, &mask, dev) == 0 &&
                        memcmp(luid, info.deviceLUID, 8) == 0) {
                        cu_dev = dev;
                        printf("CUDA device %d matches VS LUID\n", i);
                        break;
                    }
                }
            }
        } else {
            printf("getVulkanCoreInfo failed: %s\n", msg);
        }
    }

    CUcontext ctx = NULL;
    CUresult rcr = p_cuPrimaryCtxRetain(&ctx, cu_dev);
    CUresult rcs = p_cuCtxSetCurrent(ctx);
    printf("ctx: dev=%d retain rc=%d ctx=%p setcurrent rc=%d\n", cu_dev, rcr, (void *)ctx, rcs);

    VSPlugin *stdp = vsapi->getPluginByNamespace("std", core);
    VSPlugin *vsx = vsapi->getPluginByNamespace("vsxexport", core);
    printf("core=%p std=%p vsx=%p\n", (void *)core, (void *)stdp, (void *)vsx);
    if (!stdp || !vsx) return 1;

    HMODULE hPlug = LoadLibraryA(PLUGIN_DIR "\\vsxexport.dll");
    if (!hPlug) { printf("LoadLibrary(plugin) failed %lu\n", GetLastError()); return 1; }
    p_ring_ready = (int (*)(void))GetProcAddress(hPlug, "vsx_ring_ready");
    p_ring_pop = (int (*)(VsxFrame *, int))GetProcAddress(hPlug, "vsx_ring_pop");
    if (!p_ring_ready || !p_ring_pop) { printf("ring symbols missing\n"); return 1; }
    printf("ring ready=%d\n", p_ring_ready());

    int err = 0;
    VSMap *args = vsapi->createMap();
    vsapi->mapSetInt(args, "format", pfYUV420P8, 0);
    vsapi->mapSetInt(args, "width", 640, 0);
    vsapi->mapSetInt(args, "height", 360, 0);
    vsapi->mapSetInt(args, "length", 10, 0);
    vsapi->mapSetFloat(args, "color", 100.0f, 0);
    vsapi->mapSetFloat(args, "color", 128.0f, 1);
    vsapi->mapSetFloat(args, "color", 128.0f, 1);
    VSMap *r = vsapi->invoke(stdp, "BlankClip", args);
    VSNode *clip = vsapi->mapGetNode(r, "clip", 0, &err);
    printf("BlankClip err=%d clip=%p msg=%s\n", err, (void *)clip, vsapi->mapGetError(r));
    vsapi->freeMap(r); vsapi->freeMap(args);
    if (!clip) return 1;

    args = vsapi->createMap();
    vsapi->mapSetNode(args, "clip", clip, 0);
    r = vsapi->invoke(stdp, "GPUUpload", args);
    VSNode *gpu = vsapi->mapGetNode(r, "clip", 0, &err);
    printf("GPUUpload err=%d node=%p msg=%s\n", err, (void *)gpu, vsapi->mapGetError(r));
    vsapi->freeMap(r); vsapi->freeMap(args);
    if (!gpu) return 1;

    args = vsapi->createMap();
    vsapi->mapSetNode(args, "clip", gpu, 0);
    r = vsapi->invoke(vsx, "Export", args);
    VSNode *out = vsapi->mapGetNode(r, "clip", 0, &err);
    printf("Export err=%d node=%p msg=%s\n", err, (void *)out, vsapi->mapGetError(r));
    vsapi->freeMap(r); vsapi->freeMap(args);
    if (!out) return 1;

    Ctx c;
    memset(&c, 0, sizeof(c));
    c.vsapi = vsapi;
    c.total = 10;
    for (int n = 0; n < c.total; n++) {
        c.ok = 0;
        c.f = NULL;
        vsapi->getFrameAsync(n, out, frame_done, &c);
        while (!c.ok) Sleep(1);
        consume(&c);
    }
    printf("M1 done: frames=%d mismatches=%d\n", c.frame, c.mismatches);
    return c.mismatches ? 1 : 0;
}
