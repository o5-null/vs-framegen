/*
 * probe-vs-frame-leak.c — 验证「VS GPU 帧不释放 → 它的 128 MB 独占显存块被钉住」
 *
 * 假设：vsxexport 用 getExportableFrameFilter() take 走的输入帧永不归还（也不 freeFrame），
 * 于是该帧平面所在的 128 MB exportable 块（vsvulkanalloc.cpp:40 blockSize=128MB）不会
 * 回到分配器的空闲表，下一个 core 只能再分配新块 → 每次 core 重建 +128~256 MB 显存。
 *
 * 用法: probe-vs-frame-leak.exe <iterations> <nofree|free>
 *   nofree: 造 1 帧 GPU 帧并 exportGPUPlane，然后 freeCore，但**不 freeFrame**
 *           （模拟"导出帧跨 core 存活"）
 *   free  : 同上，但 freeCore 之前 freeFrame（对照组）
 * 每轮打印一行，外层脚本采样该进程专用显存。
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

#define VS_USE_LATEST_API
#include "VapourSynth4.h"
#include "VSVulkan4.h"

int main(int argc, char **argv)
{
    int max = argc > 1 ? atoi(argv[1]) : 20;
    int nofree = argc > 2 ? strcmp(argv[2], "nofree") == 0 : 1;

    const VSAPI *vsapi = NULL;
    for (int minor = VAPOURSYNTH_API_MINOR; minor >= 0 && !vsapi; minor--)
        vsapi = getVapourSynthAPI(VS_MAKE_VERSION(VAPOURSYNTH_API_MAJOR, minor));
    if (!vsapi) {
        printf("getVapourSynthAPI failed\n");
        return 1;
    }
    const VSVULKANAPI *vkapi = vsapi->getVulkanAPI();
    printf("mode=%s iters=%d\n", nofree ? "nofree" : "free", max);
    fflush(stdout);

    for (int i = 1; i <= max; i++) {
        char msg[256] = { 0 };
        VSCore *core = vsapi->createCore(0);
        if (!core) {
            printf("%d: createCore failed (%s)\n", i, msg);
            break;
        }
        VSVideoFormat fmt;
        memset(&fmt, 0, sizeof fmt);
        if (!vsapi->queryVideoFormat(&fmt, cfYUV, stInteger, 8, 1, 1, core)) {
            printf("%d: queryVideoFormat failed\n", i);
            vsapi->freeCore(core);
            break;
        }
        VSFrame *f = vkapi->newGPUVideoFrame(&fmt, 1920, 816, NULL, core);
        int ex = -1;
        if (f) {
            VSVulkanPlaneInfo pi;
            memset(&pi, 0, sizeof pi);
            int gp = vkapi->getGPUPlane(f, 0, &pi);
            VSVulkanExportedMemory em;
            memset(&em, 0, sizeof em);
            msg[0] = 0;
            ex = (gp == 0) ? vkapi->exportGPUPlane(f, 0, &em, msg, sizeof msg) : -1;
            if (ex == 0 && em.handle) {
                /* 模拟宿主：import 之后 CloseHandle（VS 文档：NT 句柄由调用方关闭） */
                CloseHandle((HANDLE)(intptr_t)em.handle);
            }
        }
        printf("%d: core=%p frame=%p getPlane/export=%d memSize=%llu msg=%s\n", i, (void *)core,
               (void *)f, ex, f ? (unsigned long long)0 : 0, msg);
        fflush(stdout);
        if (nofree) {
            /* 故意不 freeFrame：帧跨 core 存活（这是 vsxexport 当前的行为） */
            vsapi->freeCore(core);
        } else {
            if (f)
                vsapi->freeFrame(f);
            vsapi->freeCore(core);
        }
        Sleep(150);
    }
    printf("done\n");
    return 0;
}
