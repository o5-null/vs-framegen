/*
 * probe-vs-core-cycle.c — 独立验证 VapourSynth「每核一个 Vulkan 设备」的生命周期。
 *
 * 背景：mpv + vsxexport 每次 seek 都重建 VSCore，vsxexport 在 vsxCreate 里调用
 * createGPUTimeline(core) 促使该 core 创建自己的 VkInstance/VkDevice。
 * 实测 mpv 在第 34~35 次重建时崩在 nvoglv64+0xb89019。
 *
 * 本探针不涉及 mpv：只做 createCore → createGPUTimeline → freeGPUTimeline → freeCore
 * 循环，打印每轮的 VkInstance/VkDevice 指针与私有内存。若在 ~35 轮崩，说明
 * 「core 释放时它的 Vulkan 设备没有被销毁」，与我们的滤镜代码无关。
 *
 * 编译（见下方注释的命令）：
 *   clang -O1 -o results/probe-vs-core-cycle.exe test/probe-vs-core-cycle.c \
 *         -lvapoursynth -lvulkan-1
 */
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <string.h>

#define VS_USE_LATEST_API
#include "VapourSynth4.h"
#include "VSVulkan4.h"

static int priv_mb(void)
{
    PROCESS_MEMORY_COUNTERS_EX pmc;
    memset(&pmc, 0, sizeof pmc);
    pmc.cb = sizeof pmc;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc,
                              sizeof pmc))
        return -1;
    return (int)(pmc.PrivateUsage / (1024 * 1024));
}

int main(int argc, char **argv)
{
    int max = argc > 1 ? atoi(argv[1]) : 80;
    /* mode: "tl" = 建 core + 时间线（默认）；"core" = 只建/销毁 core，不碰 Vulkan API */
    const char *mode = argc > 2 ? argv[2] : "tl";
    int useTl = strcmp(mode, "core") != 0;
    const VSAPI *vsapi = NULL;
    int apiUsed = 0;
    // 头文件可能比已装的 libvapoursynth 新：从最新往下试，取第一个可用的 API 版本
    for (int minor = VAPOURSYNTH_API_MINOR; minor >= 0 && !vsapi; minor--) {
        vsapi = getVapourSynthAPI(VS_MAKE_VERSION(VAPOURSYNTH_API_MAJOR, minor));
        if (vsapi)
            apiUsed = VS_MAKE_VERSION(VAPOURSYNTH_API_MAJOR, minor);
    }
    if (!vsapi) {
        printf("getVapourSynthAPI failed (header wants %d.%d)\n", VAPOURSYNTH_API_MAJOR,
               VAPOURSYNTH_API_MINOR);
        return 1;
    }
    printf("api=%d.%d\n", apiUsed >> 16, apiUsed & 0xffff);
    const VSVULKANAPI *vkapi = vsapi->getVulkanAPI();
    if (!vkapi) {
        printf("getVulkanAPI failed\n");
        return 1;
    }
    printf("start priv=%dMB\n", priv_mb());
    fflush(stdout);

    for (int i = 1; i <= max; i++) {
        char msg[256] = { 0 };
        VSCore *core = vsapi->createCore(0);
        if (!core) {
            printf("%d: createCore failed (%s)\n", i, msg);
            break;
        }
        VSGPUTimeline *tl = useTl ? vkapi->createGPUTimeline(core, msg, sizeof msg) : NULL;
        VSVulkanCoreHandles h;
        memset(&h, 0, sizeof h);
        int rc = useTl ? vkapi->getVulkanHandles(core, &h, msg, sizeof msg) : 0;
        printf("%d: tl=%p rc=%d inst=%p dev=%p priv=%dMB%s%s\n", i, (void *)tl, rc,
               (void *)h.instance, (void *)h.device, priv_mb(), msg[0] ? " msg=" : "", msg);
        fflush(stdout);
        if (tl)
            vkapi->freeGPUTimeline(tl);
        vsapi->freeCore(core);
    }
    printf("survived, priv=%dMB\n", priv_mb());
    return 0;
}
