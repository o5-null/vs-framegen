/*
 * probe-vs-take.c — 决定性实验：走 getExportableFrameFilter（take）路径时，
 * 128 MB 分配器块是否每次 core 重建都泄漏（复现 mpv 的 +250 MB/重建）。
 *
 * 与 probe-vs-frame-leak2.c 的区别：那边用 newGPUVideoFrame 造独立帧（core 立刻收回平面）；
 * 这里按 vsxexport.c:278 的真实做法，从「图里」take 输入帧 —— VSVulkan4.h:426-427 说
 * take 走的输入帧「for reading only, and never come back」。
 *
 * 结构（全在宿主进程内，不涉及 mpv）：
 *   src  滤镜：getFrame 返回 newGPUVideoFrame 造的 GPU 帧（图的输出，exportable）
 *   take 滤镜：arAllFramesReady 时 getExportableFrameFilter(n, src) take 一帧
 *              → getGPUPlane → exportGPUPlane → setGPUPlaneProducer(done, seq) → [signal]
 *              → 按模式 free / 挂起到下一次 / 立即 free
 *              返回一个新的 GPU 帧作为自己的输出（同 vsxexport）
 *   宿主每 core 请求 K 帧，打印 memId / alloc，然后 freeCore，重复 N 个 core。
 *
 * 用法: probe-vs-take.exe <cores> <frames_per_core> <take-nofree|take-free-late|take-free-immediate|take-nosignal>
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VS_USE_LATEST_API
#include "VapourSynth4.h"
#include "VSVulkan4.h"
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
static const VSAPI *vsapi;
static const VSVULKANAPI *vkapi;

static VSNode *g_src;
static VSVideoInfo g_vi;
static VSGPUTimeline *g_tl;
static PFN_vkSignalSemaphore g_sig;
static VkDevice g_dev;
static VkSemaphore g_sem;

static int g_mode;          /* 0=nofree 1=free-late 2=free-immediate 3=nosignal 4=import(跨 core 保活) */
static int g_do_signal;
static int g_core_idx;
static const VSFrame *g_pending; /* free-late：上一帧，等下一次 take 之前释放 */
static uint64_t g_seq;
static int64_t g_alloc_mb;

/* mode 4：把导出的内存 import 成 VkDeviceMemory，跨 core 保活（模拟 mpv 的 imports[]） */
static PFN_vkAllocateMemory g_vkAlloc;
static PFN_vkFreeMemory g_vkFree;
static VkDeviceMemory g_imports[4096];
static int g_nimports;

static int64_t allocated_mb(VSCore *core)
{
    VSVulkanCoreInfo info;
    memset(&info, 0, sizeof info);
    char msg[256] = { 0 };
    if (vkapi->getVulkanCoreInfo(core, &info, msg, sizeof msg))
        return -1;
    return (int64_t)(info.allocated / (1024 * 1024));
}

/* ---------- 源滤镜：输出 GPU 帧（图的输出，可被 take） ---------- */
static const VSFrame *VS_CC src_get(int n, int reason, void *inst, void **fd,
                                    VSFrameContext *fctx, VSCore *core, const VSAPI *a)
{
    (void)n; (void)inst; (void)fd; (void)fctx; (void)a;
    if (getenv("PROBE_DBG")) { printf("src_get n=%d reason=%d\n", n, reason); fflush(stdout); }
    /* 无依赖的源滤镜必须在 arInitial 就把帧交出来：0 依赖时 VS 不会再来一次
       arAllFramesReady（vsthreadpool.cpp 的 else 分支会 logFatal "No frame returned"）。 */
    if (reason != arInitial && reason != arAllFramesReady)
        return NULL;
    VSFrame *f;
    if (getenv("PROBE_CPU"))
        f = a->newVideoFrame(&g_vi.format, g_vi.width, g_vi.height, NULL, core);
    else
        f = vkapi->newGPUVideoFrame(&g_vi.format, g_vi.width, g_vi.height, NULL, core);
    if (!f) { printf("src_get: newGPUVideoFrame returned NULL\n"); fflush(stdout); }
    return f;
}

static void VS_CC src_free(void *inst, VSCore *core, const VSAPI *a)
{
    (void)inst; (void)core; (void)a;
}

/* ---------- take 滤镜：真实走 getExportableFrameFilter ---------- */
static const VSFrame *VS_CC take_get(int n, int reason, void *inst, void **fd,
                                     VSFrameContext *fctx, VSCore *core, const VSAPI *a)
{
    (void)inst; (void)fd; (void)a;
    if (reason == arInitial) {
        vsapi->requestFrameFilter(n, g_src, fctx);
        return NULL;
    }
    if (reason != arAllFramesReady)
        return NULL;

    /* free-late：上一帧的 done 在上一轮已发布，此时释放最多阻塞到那次拷贝结束 */
    if (g_mode == 1 && g_pending) {
        const VSFrame *old = g_pending;
        g_pending = NULL;
        vsapi->freeFrame(old);
    }

    char msg[512] = { 0 };
    const VSFrame *f = vkapi->getExportableFrameFilter(n, g_src, fctx, msg, sizeof msg);
    if (!f) {
        printf("core=%d n=%d: take FAILED (%s)\n", g_core_idx, n, msg);
        vsapi->setFilterError(msg[0] ? msg : "take failed", fctx);
        return NULL;
    }

    VSVulkanPlaneInfo pi;
    memset(&pi, 0, sizeof pi);
    int gp = vkapi->getGPUPlane(f, 0, &pi);

    VSVulkanExportedMemory em;
    memset(&em, 0, sizeof em);
    msg[0] = 0;
    int ex = gp ? -1 : vkapi->exportGPUPlane(f, 0, &em, msg, sizeof msg);
    if (ex == 0 && em.handle) {
        if (g_mode == 4 && g_vkAlloc) {
            /* 模拟 mpv：import 成自己的 VkDeviceMemory 并保活（不释放、跨 core 存活） */
            VkImportMemoryWin32HandleInfoKHR im = {
                .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
                .handleType = (VkExternalMemoryHandleTypeFlagBits)em.handleType,
                .handle = (HANDLE)(intptr_t)em.handle,
            };
            VkMemoryAllocateInfo mai = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                .pNext = &im,
                .allocationSize = em.memorySize,
                .memoryTypeIndex = em.memoryTypeIndex,
            };
            VkDeviceMemory mem = VK_NULL_HANDLE;
            VkResult irc = g_vkAlloc(g_dev, &mai, NULL, &mem);
            CloseHandle((HANDLE)(intptr_t)em.handle);
            if (irc == VK_SUCCESS) {
                if (g_nimports < (int)(sizeof g_imports / sizeof g_imports[0]))
                    g_imports[g_nimports++] = mem;
                else
                    g_vkFree(g_dev, mem, NULL);
            } else {
                printf("core=%d n=%d: import FAILED rc=%d\n", g_core_idx, n, (int)irc);
                fflush(stdout);
            }
        } else {
            CloseHandle((HANDLE)(intptr_t)em.handle); /* 模拟宿主 import 后关句柄 */
        }
    }

    uint64_t seq = ++g_seq;
    vkapi->setGPUPlaneProducer(f, 0, g_tl, seq);
    if (g_do_signal && g_sig && g_sem) {
        VkSemaphoreSignalInfo si = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
            .semaphore = g_sem,
            .value = seq,
        };
        g_sig(g_dev, &si); /* 模拟宿主：拷贝已提交，发布 done */
    }

    g_alloc_mb = allocated_mb(core);
    printf("core=%d n=%3d memId=%-4llu size=%llu off=%llu alloc=%lldMB ex=%d%s\n",
           g_core_idx, n, (unsigned long long)em.memoryId,
           (unsigned long long)em.memorySize, (unsigned long long)em.offset,
           (long long)g_alloc_mb, ex, msg[0] ? msg : "");
    fflush(stdout);

    if (g_mode == 2)
        vsapi->freeFrame(f);      /* 立即释放（signal 之后） */
    else if (g_mode == 1)
        g_pending = f;            /* 延迟到下一次 take */
    /* mode 0/3：永不释放 */

    return vkapi->newGPUVideoFrame(&g_vi.format, g_vi.width, g_vi.height, NULL, core);
}

static void VS_CC take_free(void *inst, VSCore *core, const VSAPI *a)
{
    (void)inst; (void)core; (void)a;
}

int main(int argc, char **argv)
{
    int ncores = argc > 1 ? atoi(argv[1]) : 4;
    int nframes = argc > 2 ? atoi(argv[2]) : 40;
    const char *mode = argc > 3 ? argv[3] : "take-nofree";

    g_mode = strcmp(mode, "take-nofree") == 0 ? 0
           : strcmp(mode, "take-free-late") == 0 ? 1
           : strcmp(mode, "take-free-immediate") == 0 ? 2
           : strcmp(mode, "take-import") == 0 ? 4 : 3;
    g_do_signal = g_mode != 3;

    for (int minor = VAPOURSYNTH_API_MINOR; minor >= 0 && !vsapi; minor--)
        vsapi = getVapourSynthAPI(VS_MAKE_VERSION(VAPOURSYNTH_API_MAJOR, minor));
    if (!vsapi) {
        printf("getVapourSynthAPI failed\n");
        return 1;
    }
    vkapi = vsapi->getVulkanAPI();
    if (!vkapi) {
        printf("no Vulkan API\n");
        return 1;
    }
    printf("mode=%s cores=%d frames/core=%d signal=%d\n", mode, ncores, nframes, g_do_signal);
    fflush(stdout);

    uint64_t last_memid = 0;
    int memid_changes = 0;
    int64_t first_alloc = -1;

    for (int c = 1; c <= ncores; c++) {
        g_core_idx = c;
        g_pending = NULL;
        char msg[512] = { 0 };
        VSCore *core = vsapi->createCore(0);
        if (!core) {
            printf("core %d: createCore failed\n", c);
            break;
        }
        g_tl = vkapi->createGPUTimeline(core, msg, sizeof msg);
        if (!g_tl) {
            printf("core %d: createGPUTimeline failed (%s)\n", c, msg);
            vsapi->freeCore(core);
            break;
        }
        g_sem = vkapi->getGPUTimelineSemaphore(g_tl);

        VSVulkanCoreHandles h;
        memset(&h, 0, sizeof h);
        vkapi->getVulkanHandles(core, &h, msg, sizeof msg);
        g_sig = NULL;
        if (h.getInstanceProcAddr && h.instance && h.device) {
            g_dev = h.device;
            PFN_vkGetDeviceProcAddr gdpa =
                (PFN_vkGetDeviceProcAddr)h.getInstanceProcAddr(h.instance, "vkGetDeviceProcAddr");
            if (gdpa)
                g_sig = (PFN_vkSignalSemaphore)gdpa(h.device, "vkSignalSemaphore");
            if (gdpa) {
                g_vkAlloc = (PFN_vkAllocateMemory)gdpa(h.device, "vkAllocateMemory");
                g_vkFree = (PFN_vkFreeMemory)gdpa(h.device, "vkFreeMemory");
            }
        }

        memset(&g_vi, 0, sizeof g_vi);
        g_vi.format = (VSVideoFormat){ 0 };
        if (!vsapi->queryVideoFormat(&g_vi.format, cfYUV, stInteger, 8, 1, 1, core)) {
            printf("core %d: queryVideoFormat failed\n", c);
            vkapi->freeGPUTimeline(g_tl);
            vsapi->freeCore(core);
            break;
        }
        g_vi.width = 1920;
        g_vi.height = 816;
        g_vi.numFrames = nframes;

        VSVideoInfo svi = g_vi;
        VSNode *src = vsapi->createVideoFilterEx2("psrc", &svi, src_get, src_free,
                                                 fmParallel, ffGPUOutput, NULL, 0, NULL, core);
        if (!src) {
            printf("core %d: create src filter failed\n", c);
            vkapi->freeGPUTimeline(g_tl);
            vsapi->freeCore(core);
            break;
        }
        g_src = src;

        VSFilterDependency dep = { src, rpStrictSpatial };
        VSNode *take = vsapi->createVideoFilterEx2("ptake", &g_vi, take_get, take_free,
                                                  fmParallel, ffGPUOutput, &dep, 1, NULL, core);
        if (!take) {
            printf("core %d: create take filter failed\n", c);
            vsapi->freeNode(src);
            vkapi->freeGPUTimeline(g_tl);
            vsapi->freeCore(core);
            break;
        }

        for (int n = 0; n < nframes; n++) {
            const VSFrame *out = vsapi->getFrame(n, take, msg, sizeof msg);
            if (!out) {
                printf("core=%d n=%d: getFrame failed (%s)\n", c, n, msg);
                break;
            }
            vsapi->freeFrame(out);
        }

        int64_t a = allocated_mb(core);
        if (first_alloc < 0)
            first_alloc = a;
        printf("core=%d done: alloc=%lldMB memId=%llu (changes so far=%d)\n", c,
               (long long)a, (unsigned long long)last_memid, memid_changes);
        fflush(stdout);
        if (last_memid)
            ; /* 保持简单：memId 变化在每帧行里可见 */
        vsapi->freeNode(take);
        vsapi->freeNode(src);
        vkapi->freeGPUTimeline(g_tl);
        vsapi->freeCore(core);
    }

    printf("SUMMARY mode=%s memId=%llu alloc %lldMB -> %lldMB\n", mode,
           (unsigned long long)last_memid, (long long)first_alloc, (long long)0);
    return 0;
}
