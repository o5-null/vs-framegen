/*
 * probe-vs-frame-leak2.c — 验证「导出后立刻 freeFrame」是否让 128 MB 独占块停止增长
 *
 * 背景：mpv + vsxexport 每次 seek 重建 core 时显存 +250 MB/重建（第 34~35 次耗尽崩溃）。
 * 假设：vsxexport 取走的导出帧永不 freeFrame，帧的 region 不归还分配器，下一个 core
 *       只能再分配新块（vsvulkanalloc.cpp:40 blockSize = 128 MB）。
 *
 * 本探针不涉及 mpv，只按「core 重建」的结构循环：
 *   core = createCore; tl = createGPUTimeline(core);
 *   每帧: newGPUVideoFrame → getGPUPlane → exportGPUPlane → setGPUPlaneProducer(tl, seq)
 *         → [free 模式] freeFrame → 宿主侧 signal(tl, seq) 表示拷贝完成
 *   打印每帧的 memoryId 与 core 的 allocated（VSVulkanCoreInfo），最后 freeCore。
 *
 * 用法: probe-vs-frame-leak2.exe <cores> <frames_per_core> <free|nofree|hold>
 *   free   : 导出后立刻 freeFrame，并 signal done 值（模拟宿主拷完）
 *   nofree : 不 freeFrame（复现当前 vsxexport 行为）
 *   hold   : freeFrame 但**不 signal** done 值 → 断言 core 不会复用该 region
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VS_USE_LATEST_API
#include "VapourSynth4.h"
#include "VSVulkan4.h"

static const VSAPI *vsapi;
static const VSVULKANAPI *vkapi;

/* leakhandle 模式：故意保持导出句柄打开，跨 core 存活 */
static HANDLE keep_handles[8192];
static int nkeep;

static int64_t allocated_mb(VSCore *core)
{
    VSVulkanCoreInfo info;
    memset(&info, 0, sizeof info);
    char msg[256] = { 0 };
    if (vkapi->getVulkanCoreInfo(core, &info, msg, sizeof msg))
        return -1;
    return info.allocated / (1024 * 1024);
}

int main(int argc, char **argv)
{
    int ncores = argc > 1 ? atoi(argv[1]) : 6;
    int nframes = argc > 2 ? atoi(argv[2]) : 20;
    const char *mode = argc > 3 ? argv[3] : "free";
    /* leakhandle: 不关导出句柄、不 freeFrame（验证「OS 引用计数把块钉住」这条假设） */
    int leak_handle = strcmp(mode, "leakhandle") == 0;
    int do_free = strcmp(mode, "nofree") != 0 && !leak_handle;
    int do_signal = strcmp(mode, "hold") != 0;

    for (int minor = VAPOURSYNTH_API_MINOR; minor >= 0 && !vsapi; minor--)
        vsapi = getVapourSynthAPI(VS_MAKE_VERSION(VAPOURSYNTH_API_MAJOR, minor));
    if (!vsapi) {
        printf("getVapourSynthAPI failed\n");
        return 1;
    }
    vkapi = vsapi->getVulkanAPI();
    printf("mode=%s cores=%d frames/core=%d free=%d signal=%d\n", mode, ncores, nframes, do_free,
           do_signal);
    fflush(stdout);

    uint64_t last_memid = 0;
    int memid_changes = 0;

    for (int c = 1; c <= ncores; c++) {
        char msg[256] = { 0 };
        VSCore *core = vsapi->createCore(0);
        if (!core) {
            printf("core %d: createCore failed (%s)\n", c, msg);
            break;
        }
        VSGPUTimeline *tl = vkapi->createGPUTimeline(core, msg, sizeof msg);
        if (!tl) {
            printf("core %d: createGPUTimeline failed (%s)\n", c, msg);
            vsapi->freeCore(core);
            break;
        }
        VkSemaphore sem = vkapi->getGPUTimelineSemaphore(tl);

        /* 解析 vkSignalSemaphore（宿主拷贝完成后 signal done 值） */
        VSVulkanCoreHandles h;
        memset(&h, 0, sizeof h);
        vkapi->getVulkanHandles(core, &h, msg, sizeof msg);
        PFN_vkSignalSemaphore sig = NULL;
        if (h.getInstanceProcAddr && h.instance && h.device) {
            PFN_vkGetDeviceProcAddr gdpa =
                (PFN_vkGetDeviceProcAddr)h.getInstanceProcAddr(h.instance, "vkGetDeviceProcAddr");
            if (gdpa)
                sig = (PFN_vkSignalSemaphore)gdpa(h.device, "vkSignalSemaphore");
        }

        VSVideoFormat fmt;
        memset(&fmt, 0, sizeof fmt);
        if (!vsapi->queryVideoFormat(&fmt, cfYUV, stInteger, 8, 1, 1, core)) {
            printf("core %d: queryVideoFormat failed\n", c);
            vkapi->freeGPUTimeline(tl);
            vsapi->freeCore(core);
            break;
        }

        int64_t alloc_before = allocated_mb(core);
        uint64_t seq = 0;
        for (int n = 0; n < nframes; n++) {
            VSFrame *f = vkapi->newGPUVideoFrame(&fmt, 1920, 816, NULL, core);
            if (!f) {
                printf("core %d frame %d: newGPUVideoFrame failed\n", c, n);
                break;
            }
            VSVulkanPlaneInfo pi;
            memset(&pi, 0, sizeof pi);
            VSVulkanExportedMemory em;
            memset(&em, 0, sizeof em);
            msg[0] = 0;
            int gp = vkapi->getGPUPlane(f, 0, &pi);
            int ex = gp ? -1 : vkapi->exportGPUPlane(f, 0, &em, msg, sizeof msg);
            if (ex == 0 && em.handle) {
                if (leak_handle) {
                    if (nkeep < (int)(sizeof keep_handles / sizeof keep_handles[0]))
                        keep_handles[nkeep++] = (HANDLE)(intptr_t)em.handle; /* 故意不关 */
                } else {
                    CloseHandle((HANDLE)(intptr_t)em.handle); /* 宿主 import 后关闭 NT 句柄 */
                }
            }
            seq++;
            vkapi->setGPUPlaneProducer(f, 0, tl, seq);
            /* 顺序：先把 done 值发出去（宿主拷完），再 freeFrame 把平面还给 core。
               反过来做若 freeFrame 内部要等 producer 对，就会自锁。 */
            if (do_signal && sig && sem) {
                if (getenv("VSL_DEBUG")) { printf("  signal seq=%llu\n", (unsigned long long)seq); fflush(stdout); }
                sig(h.device, &(VkSemaphoreSignalInfo){
                                   .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
                                   .semaphore = sem,
                                   .value = seq,
                               });
                if (getenv("VSL_DEBUG")) { printf("  signal done\n"); fflush(stdout); }
            }
            if (do_free) {
                if (getenv("VSL_DEBUG")) { printf("  before freeFrame\n"); fflush(stdout); }
                vsapi->freeFrame(f);
                if (getenv("VSL_DEBUG")) { printf("  after freeFrame\n"); fflush(stdout); }
            }
            if (last_memid && em.memoryId != last_memid)
                memid_changes++;
            last_memid = em.memoryId;
            printf("core=%d n=%2d memId=%-3llu alloc=%lldMB export=%d%s\n", c, n,
                   (unsigned long long)em.memoryId, (long long)allocated_mb(core), ex,
                   msg[0] ? msg : "");
            fflush(stdout);
        }
        printf("core=%d done: alloc %lld -> %lld MB, memId changes so far=%d\n", c,
               (long long)alloc_before, (long long)allocated_mb(core), memid_changes);
        fflush(stdout);
        vkapi->freeGPUTimeline(tl);
        vsapi->freeCore(core);
        Sleep(120);
    }
    printf("SUMMARY mode=%s memId changes=%d final alloc=%lldMB\n", mode, memid_changes,
           (long long)-1);
    return 0;
}
