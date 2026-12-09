/*
 * vsxexport — VapourSynth 滤镜插件：把 GPU 驻留帧的显存导出给外部 API（这里给 mpv）。
 *
 * 背景：VapourSynth 只允许在滤镜的 getframe 里用 getExportableFrameFilter() 取得
 * "可导出帧"，应用侧（VSScript 宿主）无法自行导出（实测 exportGPUPlane 报错
 * "Only a plane handed to the foreign API can be exported"）。因此必须有一个插件
 * 站在图里，把帧的显存句柄、就绪/完成时间线通过环形队列交给宿主。
 *
 * 契约：
 *   1. getframe 里 getExportableFrameFilter(n, src, frameCtx)
 *   2. 逐平面 getGPUPlane + exportGPUPlane
 *   3. 就绪信号量 exportGPUSemaphore（按 VkSemaphore 缓存句柄）
 *   4. 全部成功后 push 记录，再逐平面 setGPUPlaneProducer(frame, plane, doneTimeline, seq)
 *   5. 返回该帧；核心在宿主的 done 时间线到达 seq 前不会复用平面内存
 *   6. 宿主读完后在 done 时间线上 signal seq（NT 句柄见记录）
 *
 * 失败/超时：环形队列满会阻塞生产者（背压）；超过 10 s 视为宿主消失，
 * 该帧照常返回但记录丢弃（原型限制，见 vsx_ring.h）。
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#define VS_USE_LATEST_API
#include "VapourSynth4.h"
#include "VSVulkan4.h"

#include "vsx_ring.h"

#ifndef VS_EXTERNAL_API
#define VS_EXTERNAL_API(ret) __declspec(dllexport) ret
#endif

#define VSX_NS "vsxexport"
#define VSX_IDENTIFIER "com.vapoursynth.vsxexport"

static const VSAPI *g_vs;
static const VSVULKANAPI *g_vk;

/* ---------------- 环形队列（进程内共享） ---------------- */

static SRWLOCK g_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_cond = CONDITION_VARIABLE_INIT;
static VsxFrame g_ring[VSX_RING_CAP];
static int g_head, g_tail, g_count;
static uint64_t g_pushed, g_popped, g_dropped;
static int g_inited;
static uint64_t g_seq;

static void ring_push(const VsxFrame *f)
{
    AcquireSRWLockExclusive(&g_lock);
    // 队列满：等消费者；10 秒后放弃记录（帧仍返回，原型阶段接受）
    ULONGLONG t0 = GetTickCount64();
    while (g_count >= VSX_RING_CAP) {
        ReleaseSRWLockExclusive(&g_lock);
        if (GetTickCount64() - t0 > 10000) {
            AcquireSRWLockExclusive(&g_lock);
            g_dropped++;
            ReleaseSRWLockExclusive(&g_lock);
            return;
        }
        Sleep(1);
        AcquireSRWLockExclusive(&g_lock);
    }
    g_ring[g_tail] = *f;
    g_tail = (g_tail + 1) % VSX_RING_CAP;
    g_count++;
    g_pushed++;
    ReleaseSRWLockExclusive(&g_lock);
    WakeAllConditionVariable(&g_cond);
}

// I6/D15：core 重建（seek）时要丢掉队列里还没被消费的记录，必须先把每条记录
// 自己持有的 NT 句柄关掉——readyHandle/doneHandle/每平面内存句柄都是本模块
// DuplicateHandle/exportGPUPlane 出来的新句柄，宿主没来得及 import 就丢记录，
// 不关就是每次 seek 漏一批（实测 55 s / 11 次重建 +7489）。
// 只关本记录自己的导出句柄；VS 的平面内存本身由核心回收，这里不碰——重建瞬间
// 可能还有一帧在飞。调用者必须持有 g_lock。
static void ring_discard_locked(void)
{
    for (int i = 0; i < g_count; i++) {
        VsxFrame *f = &g_ring[(g_head + i) % VSX_RING_CAP];
        if (f->readyHandle)
            CloseHandle((HANDLE)(intptr_t)f->readyHandle);
        if (f->doneHandle)
            CloseHandle((HANDLE)(intptr_t)f->doneHandle);
        int np = f->nplanes;
        if (np < 0)
            np = 0;
        if (np > VSX_MAX_PLANES)
            np = VSX_MAX_PLANES;
        for (int p = 0; p < np; p++)
            if (f->planes[p].handle)
                CloseHandle((HANDLE)(intptr_t)f->planes[p].handle);
        memset(f, 0, sizeof(*f));
    }
    g_head = g_tail = g_count = 0;
}

VS_EXTERNAL_API(int) vsx_ring_ready(void)
{
    return g_inited;
}

VS_EXTERNAL_API(int) vsx_ring_pop(VsxFrame *out, int timeout_ms)
{
    if (!g_inited)
        return -1;
    AcquireSRWLockExclusive(&g_lock);
    ULONGLONG t0 = GetTickCount64();
    while (g_count == 0) {
        if (timeout_ms <= 0) {
            ReleaseSRWLockExclusive(&g_lock);
            return 0;
        }
        if (GetTickCount64() - t0 >= (ULONGLONG)timeout_ms) {
            ReleaseSRWLockExclusive(&g_lock);
            return 0;
        }
        ReleaseSRWLockExclusive(&g_lock);
        SleepConditionVariableSRW(&g_cond, &g_lock, 20, 0);
        AcquireSRWLockExclusive(&g_lock);
    }
    *out = g_ring[g_head];
    g_head = (g_head + 1) % VSX_RING_CAP;
    g_count--;
    g_popped++;
    ReleaseSRWLockExclusive(&g_lock);
    return 1;
}

VS_EXTERNAL_API(int) vsx_ring_drop(uint64_t seq)
{
    (void)seq;
    AcquireSRWLockExclusive(&g_lock);
    g_dropped++;
    ReleaseSRWLockExclusive(&g_lock);
    return 1;
}

VS_EXTERNAL_API(void) vsx_ring_stats(uint64_t *pushed, uint64_t *popped, uint64_t *dropped)
{
    AcquireSRWLockExclusive(&g_lock);
    if (pushed) *pushed = g_pushed;
    if (popped) *popped = g_popped;
    if (dropped) *dropped = g_dropped;
    ReleaseSRWLockExclusive(&g_lock);
}

/* ---------------- 滤镜实例 ---------------- */

struct VsxInstance {
    VSNode *src;
    VSVideoInfo vi;
    VSCore *core;
    VSGPUTimeline *done_tl;
    VkSemaphore done_sem;
    intptr_t done_handle;
    int done_type;

    /* 就绪信号量句柄缓存：按 VkSemaphore 指针复用，句柄随帧持有而有效 */
    struct {
        VkSemaphore sem;
        intptr_t handle;
        int type;
    } ready_cache[8];
    int nready;
};

static int export_ready(struct VsxInstance *ins, VkSemaphore sem, int64_t *out_handle,
                        int *out_type)
{
    if (!sem) {
        *out_handle = 0;
        *out_type = 0;
        return 1;
    }
    for (int i = 0; i < ins->nready; i++) {
        if (ins->ready_cache[i].sem == sem) {
            // 每次都给一个新句柄：消费者 import 后会 CloseHandle
            HANDLE dup = NULL;
            if (!DuplicateHandle(GetCurrentProcess(),
                                 (HANDLE)(intptr_t)ins->ready_cache[i].handle,
                                 GetCurrentProcess(), &dup, 0, FALSE,
                                 DUPLICATE_SAME_ACCESS))
                return 0;
            *out_handle = (int64_t)(intptr_t)dup;
            *out_type = ins->ready_cache[i].type;
            return 1;
        }
    }
    if (ins->nready >= 8)
        return 0;
    VSVulkanExportedSemaphore es = { 0 };
    char msg[256] = { 0 };
    if (g_vk->exportGPUSemaphore(ins->core, sem, &es, msg, sizeof msg))
        return 0;
    ins->ready_cache[ins->nready].sem = sem;
    ins->ready_cache[ins->nready].handle = es.handle;
    ins->ready_cache[ins->nready].type = es.handleType;
    ins->nready++;
    // 记录里必须是独立副本：缓存里的原始句柄归实例所有，由 vsxFree 关闭（I6/D15）。
    // 直接把 es.handle 交出去会让宿主和实例同时拥有它，宿主 close 后实例再关一次
    // 就是双重关闭（句柄值可能已被别人复用）。
    HANDLE dup = NULL;
    if (!DuplicateHandle(GetCurrentProcess(), (HANDLE)(intptr_t)es.handle,
                         GetCurrentProcess(), &dup, 0, FALSE,
                         DUPLICATE_SAME_ACCESS))
        return 0;
    *out_handle = (int64_t)(intptr_t)dup;
    *out_type = es.handleType;
    return 1;
}

static int g_debug = -1;
static volatile long g_ncreate, g_nfree;
#define PLOG(...) do { fprintf(stderr, "[vsxprobe] " __VA_ARGS__); fflush(stderr); } while (0)
#define DBG(...) do { if (g_debug < 0) g_debug = getenv("VSX_DEBUG") != NULL; \
                      if (g_debug) { fprintf(stderr, "[vsx] " __VA_ARGS__); fputc('\n', stderr); } } while (0)

static const VSFrame *VS_CC vsxGetFrame(int n, int activationReason, void *instanceData,
                                       void **frameData, VSFrameContext *frameCtx,
                                       VSCore *core, const VSAPI *vsapi)
{
    struct VsxInstance *ins = instanceData;
    (void)frameData;

    if (activationReason == arInitial) {
        vsapi->requestFrameFilter(n, ins->src, frameCtx);
        return NULL;
    }
    if (activationReason != arAllFramesReady)
        return NULL;

    char msg[512] = { 0 };
    const VSFrame *f = NULL;
    DBG("getframe n=%d: before getExportableFrameFilter", n);
    f = g_vk->getExportableFrameFilter(n, ins->src, frameCtx, msg, sizeof msg);
    DBG("getframe n=%d: after getExportableFrameFilter f=%p msg=%s", n, (void *)f, msg);
    if (!f) {
        vsapi->setFilterError(msg[0] ? msg : "getExportableFrameFilter failed", frameCtx);
        return NULL;
    }

    const VSVideoFormat *fmt = vsapi->getVideoFrameFormat(f);
    int nplanes = fmt ? fmt->numPlanes : 0;
    int chromaW = fmt ? fmt->subSamplingW : 0;
    int chromaH = fmt ? fmt->subSamplingH : 0;

    VsxFrame rec;
    memset(&rec, 0, sizeof rec);
    rec.seq = ++g_seq;
    rec.n = n;
    rec.nplanes = nplanes;
    rec.width = ins->vi.width;
    rec.height = ins->vi.height;
    rec.colorFamily = fmt ? fmt->colorFamily : 0;
    rec.bitsPerSample = fmt ? fmt->bitsPerSample : 0;
    {
        HANDLE dup = NULL;
        rec.doneHandle = 0;
        rec.doneHandleType = ins->done_type;
        if (ins->done_handle &&
            DuplicateHandle(GetCurrentProcess(), (HANDLE)(intptr_t)ins->done_handle,
                            GetCurrentProcess(), &dup, 0, FALSE,
                            DUPLICATE_SAME_ACCESS))
            rec.doneHandle = (int64_t)(intptr_t)dup;
    }
    rec.doneValue = rec.seq;

    // 第一遍：全部导出，失败就整帧放弃（不留半发布的平面）
    for (int p = 0; p < nplanes && p < VSX_MAX_PLANES; p++) {
        VSVulkanPlaneInfo pi;
        memset(&pi, 0, sizeof pi);
        if (g_vk->getGPUPlane(f, p, &pi)) {
            vsapi->setFilterError("getGPUPlane failed (frame not GPU resident?)", frameCtx);
            return NULL;
        }
        VSVulkanExportedMemory em = { 0 };
        msg[0] = 0;
        if (g_vk->exportGPUPlane(f, p, &em, msg, sizeof msg)) {
            vsapi->setFilterError(msg[0] ? msg : "exportGPUPlane failed", frameCtx);
            return NULL;
        }
        int64_t rh = 0;
        int rt = 0;
        DBG("getframe n=%d plane %d: exportGPUPlane ok id=%llu off=%llu size=%llu alloc=%llu memType=%u htype=0x%x", n, p,
            (unsigned long long)em.memoryId, (unsigned long long)em.offset, (unsigned long long)em.size,
            (unsigned long long)em.memorySize, em.memoryTypeIndex, em.handleType);
        if (!export_ready(ins, pi.readySemaphore, &rh, &rt)) {
            vsapi->setFilterError("export ready semaphore failed", frameCtx);
            return NULL;
        }
        VsxPlane *op = &rec.planes[p];
        op->plane = p;
        op->bufferSize = (uint32_t)pi.bufferSize;
        // 平面 0 全尺寸，色度平面按 log2 下采样，alpha 平面（存在时）全尺寸
        int sub = (p == 1 || p == 2) && nplanes >= 3;
        op->width = ins->vi.width >> (sub ? chromaW : 0);
        op->height = ins->vi.height >> (sub ? chromaH : 0);
        op->memoryId = em.memoryId;
        op->offset = em.offset;
        op->size = em.size;
        op->allocSize = em.memorySize;
        op->handle = (int64_t)em.handle;
        op->handleType = em.handleType;
        op->memTypeIndex = em.memoryTypeIndex;
        // 同一帧各平面共用一个 ready 信号量/值
        rec.readyHandle = rh;
        rec.readyHandleType = rt;
        rec.readyValue = pi.readyValue;
    }

    // 第二遍：把宿主的读取完成发布在“已交出”的输入帧平面上（核心据此复用内存）
    static int no_done = -1;
    if (no_done < 0) no_done = getenv("VSX_NO_DONE") != NULL;
    if (!no_done) {
        for (int p = 0; p < nplanes && p < VSX_MAX_PLANES; p++)
            g_vk->setGPUPlaneProducer(f, p, ins->done_tl, rec.seq);
    } else {
        DBG("getframe n=%d: skipping setGPUPlaneProducer (VSX_NO_DONE)", n);
    }

    DBG("getframe n=%d: pushing ring (planes=%d %ux%u seq=%llu readyValue=%llu doneValue=%llu stride0=%u)", n, nplanes,
        rec.planes[0].width, rec.planes[0].height, (unsigned long long)rec.seq,
        (unsigned long long)rec.readyValue, (unsigned long long)rec.doneValue,
        rec.planes[0].bufferSize / (rec.planes[0].height ? rec.planes[0].height : 1));
    ring_push(&rec);

    // getExportableFrameFilter 取到的帧永不再回到核心，必须返回一个新帧
    // 用输入帧做属性源，保留 _DurationNum/_DurationDen、_Matrix 等
    VSFrame *out = g_vk->newGPUVideoFrame(fmt, ins->vi.width, ins->vi.height,
                                          NULL, core);
    DBG("getframe n=%d: returning new frame %p", n, (void *)out);
    return out;
}

static void VS_CC vsxFree(void *instanceData, VSCore *core, const VSAPI *vsapi)
{
    struct VsxInstance *ins = instanceData;
    InterlockedIncrement(&g_nfree);
    PLOG("free core=%p ins=%p (ncreate=%ld nfree=%ld)", (void *)core, (void *)ins, g_ncreate, g_nfree);
    // exportGPUSemaphore 每次返回一个新 NT 句柄，所有权在本实例：不关则每次
    // core 重建都漏一套（done + ready_cache，I6/D15）。
    if (ins->done_handle)
        CloseHandle((HANDLE)(intptr_t)ins->done_handle);
    for (int i = 0; i < ins->nready; i++)
        if (ins->ready_cache[i].handle)
            CloseHandle((HANDLE)(intptr_t)ins->ready_cache[i].handle);
    if (ins->done_tl)
        g_vk->freeGPUTimeline(ins->done_tl);
    vsapi->freeNode(ins->src);
    free(ins);
}

/* 函数入口：创建滤镜节点 */
static void VS_CC vsxCreate(const VSMap *in, VSMap *out, void *userData, VSCore *core,
                            const VSAPI *vsapi)
{
    (void)userData;
    int err = 0;
    PLOG("create enter core=%p (ncreate=%ld nfree=%ld)", (void *)core, g_ncreate, g_nfree);

    // seek 后 VS core 会被重建，而本模块是常驻的（VapourSynthPluginInit2 里 PIN
    // 住，见文件末尾）。上一代 core 留在环里的记录指向已经销毁的 VkDeviceMemory
    // 和已关闭的句柄，宿主再 import 必然失败，所以每次重建都清空队列（I6/D8）；
    // 清之前先把记录自己持有的 NT 句柄关掉（I6/D15）。
    AcquireSRWLockExclusive(&g_lock);
    ring_discard_locked();
    ReleaseSRWLockExclusive(&g_lock);

    VSNode *node = vsapi->mapGetNode(in, "clip", 0, &err);
    if (!node) {
        vsapi->mapSetError(out, "vsxexport: clip is required");
        return;
    }
    const VSVideoInfo *vi = vsapi->getVideoInfo(node);

    char msg[256] = { 0 };
    VSGPUTimeline *tl = g_vk->createGPUTimeline(core, msg, sizeof msg);
    if (!tl) {
        vsapi->freeNode(node);
        vsapi->mapSetError(out, msg[0] ? msg : "createGPUTimeline failed");
        return;
    }
    VkSemaphore sem = g_vk->getGPUTimelineSemaphore(tl);
    VSVulkanExportedSemaphore es = { 0 };
    if (!sem || g_vk->exportGPUSemaphore(core, sem, &es, msg, sizeof msg)) {
        g_vk->freeGPUTimeline(tl);
        vsapi->freeNode(node);
        vsapi->mapSetError(out, msg[0] ? msg : "export done semaphore failed");
        return;
    }

    struct VsxInstance *ins = calloc(1, sizeof *ins);
    if (!ins) {
        g_vk->freeGPUTimeline(tl);
        vsapi->freeNode(node);
        vsapi->mapSetError(out, "out of memory");
        return;
    }
    ins->src = node;
    ins->vi = *vi;
    ins->core = core;
    ins->done_tl = tl;
    ins->done_sem = sem;
    ins->done_handle = es.handle;
    ins->done_type = es.handleType;
    g_inited = 1;

    static const VSFilterDependency dep_static = { NULL, rpStrictSpatial };
    (void)dep_static;
    VSFilterDependency dep = { node, rpStrictSpatial };

    vsapi->createVideoFilterEx(out, "VsxExport", &ins->vi, vsxGetFrame, vsxFree,
        fmParallel, ffGPUOutput, &dep, 1, ins, core);
    if (vsapi->mapGetError(out)) {
        vsapi->freeNode(node);
        free(ins);
        return;
    }
    InterlockedIncrement(&g_ncreate);
    PLOG("create done core=%p ins=%p", (void *)core, (void *)ins);
}

VS_EXTERNAL_API(void) VapourSynthPluginInit2(VSPlugin *plugin, const VSPLUGINAPI *vspapi)
{
    // 常驻进程：mpv 每次 seek 会重建 core，插件被 FreeLibrary 会丢环形队列与时间线
    HMODULE self = NULL;
    PLOG("plugin init (module load)");
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       (LPCWSTR)(void *)&VapourSynthPluginInit2, &self);

    g_vs = getVapourSynthAPI(VAPOURSYNTH_API_VERSION);
    g_vk = g_vs ? g_vs->getVulkanAPI() : NULL;

    int coreApi = vspapi->getAPIVersion();
    int apiVersion = coreApi < VAPOURSYNTH_API_VERSION ? coreApi : VAPOURSYNTH_API_VERSION;
    vspapi->configPlugin(VSX_IDENTIFIER, VSX_NS, "VapourSynth GPU frame exporter",
                         VS_MAKE_VERSION(0, 1), apiVersion, 0, plugin);
    vspapi->registerFunction("Export", "clip:vnode:gpu;", "clip:vnode:gpu;", vsxCreate, NULL, plugin);
}
