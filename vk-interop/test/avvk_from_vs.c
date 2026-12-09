// avvk_from_vs.c — 验证 ffmpeg 的 Vulkan hwframe 能否作为 VS GPU 平面的落地容器
// VS 导出线性 plane -> 导入到 ffmpeg 的 VkDevice -> 拷进 av_hwframe_get_buffer() 的 AVVkFrame
// -> 时间线同步 -> av_hwframe_transfer_data 读回校验
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <windows.h>

#include <libavutil/avutil.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_win32.h>

#define VS_USE_LATEST_API
#include "VapourSynth4.h"
#include "VSVulkan4.h"

#include "../vs-plugin/vsx_ring.h"

#define PKG "C:\\msys64\\clang64\\lib\\python3.14\\site-packages\\vapoursynth\\"
#define PLUGIN_DIR "E:\\code\\dlssg-vfi\\work\\vk-interop\\vs-plugin"

typedef const VSAPI *(VS_CC *GetVSAPIFn)(int);
static int (*p_ring_pop)(VsxFrame *, int);

// ---- VS 取帧（同步化）----
static HANDLE g_ev;
static const VSFrame *g_frame;
static char g_err[512];

static void VS_CC frame_cb(void *ud, const VSFrame *f, int n, VSNode *node, const char *msg)
{
    if (msg) snprintf(g_err, sizeof g_err, "%s", msg);
    g_frame = f;
    SetEvent(g_ev);
}

static VkSemaphore import_timeline_sem(VkDevice dev, PFN_vkImportSemaphoreWin32HandleKHR imp, int64_t handle)
{
    VkSemaphoreTypeCreateInfo stci = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
    stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    stci.initialValue = 0;
    VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    sci.pNext = &stci;
    VkSemaphore sem;
    if (vkCreateSemaphore(dev, &sci, NULL, &sem)) return VK_NULL_HANDLE;
    VkImportSemaphoreWin32HandleInfoKHR ish = { VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR };
    ish.semaphore = sem;
    ish.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    ish.handle = (HANDLE)(uintptr_t)handle;
    if (imp(dev, &ish)) { printf("import sem failed\n"); vkDestroySemaphore(dev, sem, NULL); return VK_NULL_HANDLE; }
    CloseHandle((HANDLE)(uintptr_t)handle);
    return sem;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    g_ev = CreateEventA(NULL, TRUE, FALSE, NULL);

    // ---- VS ----
    HMODULE hVS = LoadLibraryA(PKG "libvapoursynth.dll");
    const VSAPI *vsapi = ((GetVSAPIFn)GetProcAddress(hVS, "getVapourSynthAPI"))(VAPOURSYNTH_API_VERSION);
    const VSVULKANAPI *vkapi = vsapi->getVulkanAPI();
    SetEnvironmentVariableA("VAPOURSYNTH_EXTRA_PLUGIN_PATH", PLUGIN_DIR);
    VSCore *core = vsapi->createCore(0);

    char err[1024] = { 0 };
    VSVulkanCoreInfo ci;
    memset(&ci, 0, sizeof ci);
    if (vkapi->getVulkanCoreInfo(core, &ci, err, sizeof err)) { printf("coreinfo: %s\n", err); return 1; }
    printf("VS device: %s export=0x%x\n", ci.deviceName, ci.exportHandleType);

    VSPlugin *stdp = vsapi->getPluginByNamespace("std", core);
    VSPlugin *vsx = vsapi->getPluginByNamespace("vsxexport", core);
    if (!stdp || !vsx) { printf("plugins missing\n"); return 1; }

    int e = 0;
    VSMap *a = vsapi->createMap();
    vsapi->mapSetInt(a, "format", pfYUV420P8, 0);
    vsapi->mapSetInt(a, "width", 640, 0);
    vsapi->mapSetInt(a, "height", 360, 0);
    vsapi->mapSetInt(a, "length", 4, 0);
    vsapi->mapSetFloat(a, "color", 100.0f, 0);
    vsapi->mapSetFloat(a, "color", 128.0f, 1);
    vsapi->mapSetFloat(a, "color", 128.0f, 1);
    VSMap *r = vsapi->invoke(stdp, "BlankClip", a);
    VSNode *clip = vsapi->mapGetNode(r, "clip", 0, &e);
    vsapi->freeMap(r); vsapi->freeMap(a);

    a = vsapi->createMap();
    vsapi->mapSetNode(a, "clip", clip, 0);
    r = vsapi->invoke(stdp, "GPUUpload", a);
    VSNode *gpu = vsapi->mapGetNode(r, "clip", 0, &e);
    vsapi->freeMap(r); vsapi->freeMap(a);

    a = vsapi->createMap();
    vsapi->mapSetNode(a, "clip", gpu, 0);
    r = vsapi->invoke(vsx, "Export", a);
    VSNode *out = vsapi->mapGetNode(r, "clip", 0, &e);
    printf("Export node=%p msg=%s\n", (void *)out, vsapi->mapGetError(r));
    vsapi->freeMap(r); vsapi->freeMap(a);
    if (!out) return 1;

    HMODULE hPlug = LoadLibraryA(PLUGIN_DIR "\\vsxexport.dll");
    p_ring_pop = (int (*)(VsxFrame *, int))GetProcAddress(hPlug, "vsx_ring_pop");

    vsapi->getFrameAsync(0, out, frame_cb, NULL);
    if (WaitForSingleObject(g_ev, 5000) != WAIT_OBJECT_0) { printf("frame timeout\n"); return 1; }
    if (g_err[0]) { printf("frame error: %s\n", g_err); return 1; }
    VsxFrame rf;
    if (p_ring_pop(&rf, 2000) != 1) { printf("ring empty\n"); return 1; }
    printf("ring frame: planes=%d seq=%llu ready=%lld/%llu done=%lld/%llu\n", rf.nplanes,
           (unsigned long long)rf.seq, (long long)rf.readyHandle,
           (unsigned long long)rf.readyValue, (long long)rf.doneHandle, (unsigned long long)rf.doneValue);

    // ---- ffmpeg Vulkan 设备 ----
    AVBufferRef *dev_ref = NULL;
    int ret = av_hwdevice_ctx_create(&dev_ref, AV_HWDEVICE_TYPE_VULKAN, NULL, NULL, 0);
    if (ret < 0) { printf("av_hwdevice_ctx_create: %d\n", ret); return 1; }
    AVHWDeviceContext *devctx = (AVHWDeviceContext *)dev_ref->data;
    AVVulkanDeviceContext *vkdev = devctx->hwctx;
    printf("ffmpeg vk device=%p, nb_qf=%d\n", (void *)vkdev->act_dev, vkdev->nb_qf);

    // UUID 校验：ffmpeg 与 VS 必须同一块 GPU
    {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(vkdev->phys_dev, &props);
        printf("ffmpeg device: %s uuid=%02x%02x... vs uuid=%02x%02x...\n", props.deviceName,
               props.pipelineCacheUUID[0], props.pipelineCacheUUID[1], ci.deviceUUID[0], ci.deviceUUID[1]);
    }

    // ---- hwframes ----
    AVBufferRef *frames_ref = av_hwframe_ctx_alloc(dev_ref);
    AVHWFramesContext *fc = (AVHWFramesContext *)frames_ref->data;
    fc->format = AV_PIX_FMT_VULKAN;
    fc->sw_format = AV_PIX_FMT_YUV420P;
    fc->width = rf.width;
    fc->height = rf.height;
    fc->initial_pool_size = 0;
    ret = av_hwframe_ctx_init(frames_ref);
    if (ret < 0) { printf("av_hwframe_ctx_init: %d\n", ret); return 1; }

    AVFrame *fr = av_frame_alloc();
    ret = av_hwframe_get_buffer(frames_ref, fr, 0);
    if (ret < 0) { printf("av_hwframe_get_buffer: %d\n", ret); return 1; }
    AVVkFrame *vkf = (AVVkFrame *)fr->data[0];
    printf("AVVkFrame img0=%p sem0=%p sem_value0=%llu\n", (void *)vkf->img[0], (void *)vkf->sem[0],
           (unsigned long long)vkf->sem_value[0]);

    VkDevice vk = vkdev->act_dev;
    PFN_vkImportSemaphoreWin32HandleKHR pImportSem =
        (PFN_vkImportSemaphoreWin32HandleKHR)vkGetDeviceProcAddr(vk, "vkImportSemaphoreWin32HandleKHR");
    PFN_vkGetDeviceQueue vkGetQueue;
    vkGetQueue = (PFN_vkGetDeviceQueue)vkGetInstanceProcAddr(vkdev->inst, "vkGetDeviceQueue");
    VkQueue queue = NULL;
    uint32_t qf = vkdev->qf[0].idx;   // 图形/计算队列族
    vkGetQueue(vk, qf, 0, &queue);
    printf("queue family=%u queue=%p\n", qf, (void *)queue);

    // ---- 导入 VS 内存（整个 allocation，按 memoryId 缓存）----
    VkDeviceMemory vmem = NULL;
    VkBuffer vbuf = NULL;
    {
        VkImportMemoryWin32HandleInfoKHR imp = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR };
        imp.handleType = (VkExternalMemoryHandleTypeFlagBits)rf.planes[0].handleType;
        imp.handle = (HANDLE)(uintptr_t)rf.planes[0].handle;
        VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        mai.pNext = &imp;
        mai.allocationSize = rf.planes[0].allocSize;
        mai.memoryTypeIndex = rf.planes[0].memTypeIndex;
        VkResult vr = vkAllocateMemory(vk, &mai, NULL, &vmem);
        printf("import memory: rc=%d\n", vr);
        if (vr) return 1;
        CloseHandle((HANDLE)(uintptr_t)rf.planes[0].handle);

        VkExternalMemoryBufferCreateInfo emb = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO };
        emb.handleTypes = (VkExternalMemoryHandleTypeFlagBits)rf.planes[0].handleType;
        VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bci.pNext = &emb;
        bci.size = rf.planes[0].allocSize;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        vr = vkCreateBuffer(vk, &bci, NULL, &vbuf);
        printf("import buffer: rc=%d\n", vr);
        if (vr) return 1;
        vr = vkBindBufferMemory(vk, vbuf, vmem, 0);
        printf("bind: rc=%d\n", vr);
    }

    VkSemaphore vs_ready = import_timeline_sem(vk, pImportSem, rf.readyHandle);
    VkSemaphore vs_done = import_timeline_sem(vk, pImportSem, rf.doneHandle);
    printf("vs semaphores ready=%p done=%p\n", (void *)vs_ready, (void *)vs_done);

    // ---- 命令缓冲 + 拷贝 ----
    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpci.queueFamilyIndex = qf;
    VkCommandPool pool;
    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cb;
    VkResult prc = vkCreateCommandPool(vk, &cpci, NULL, &pool);
    cbai.commandPool = pool;
    VkResult arc = vkAllocateCommandBuffers(vk, &cbai, &cb);
    VkCommandBufferBeginInfo cbbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    printf("pool=%d alloc=%d cb=%p\n", prc, arc, (void *)cb);
    printf("cb begin rc=%d\n", vkBeginCommandBuffer(cb, &cbbi));

    // ffmpeg 默认给 yuv420p 建单张 multi-plane 图像：img[1] == NULL 时按 plane aspect 拷
    int multi = rf.nplanes > 1 && vkf->img[1] == NULL;
    int nplanes_used = rf.nplanes < 3 ? rf.nplanes : 3;
    printf("multiplane=%d nplanes=%d\n", multi, nplanes_used);

    VkImage img0 = vkf->img[0];
    VkImageMemoryBarrier imb = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    imb.oldLayout = vkf->layout[0];
    imb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    imb.srcQueueFamilyIndex = imb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    imb.image = img0;
    imb.subresourceRange = (VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    imb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &imb);

    for (int p = 0; p < nplanes_used; p++) {
        VsxPlane *pl = &rf.planes[p];
        uint32_t pw = pl->width, ph = pl->height;
        uint32_t stride = pl->bufferSize / ph;   // 线性 slab 里的行距（texel）
        VkImageAspectFlags aspect = multi ? (VK_IMAGE_ASPECT_PLANE_0_BIT << p) : VK_IMAGE_ASPECT_COLOR_BIT;
        printf("plane %d: img=%p aspect=0x%x stride=%u %ux%u off=%llu size=%llu\n", p,
               (void *)(multi ? img0 : vkf->img[p]), aspect, stride, pw, ph,
               (unsigned long long)pl->offset, (unsigned long long)pl->size);

        VkBufferImageCopy bic;
        memset(&bic, 0, sizeof bic);
        bic.bufferOffset = pl->offset;
        bic.bufferRowLength = stride;
        bic.bufferImageHeight = 0;
        bic.imageSubresource = (VkImageSubresourceLayers){ aspect, 0, 0, 1 };
        bic.imageExtent = (VkExtent3D){ pw, ph, 1 };
        vkCmdCopyBufferToImage(cb, vbuf, multi ? img0 : vkf->img[p],
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    }

    imb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    imb.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    imb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    imb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 0, NULL, 0, NULL, 1, &imb);
    vkf->layout[0] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkf->access[0] = VK_ACCESS_2_SHADER_READ_BIT;
    vkEndCommandBuffer(cb);

    // 等待 VS ready，拷贝完成后同时给 ffmpeg 的帧信号量和 VS done 发信号
    uint64_t vs_signal = rf.doneValue;
    VkSemaphore signal_sems[4] = { 0 };
    uint64_t sig_values[4] = { 0 };
    int nsig = 0;
    for (int p = 0; p < nplanes_used; p++) {
        if (vkf->sem[p]) {
            sig_values[nsig] = vkf->sem_value[p] + 1;
            signal_sems[nsig] = vkf->sem[p];
            nsig++;
        }
    }
    signal_sems[nsig] = vs_done;
    sig_values[nsig] = vs_signal;
    nsig++;

    uint64_t wait_value = rf.readyValue;
    VkTimelineSemaphoreSubmitInfo tsi = { VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
    tsi.waitSemaphoreValueCount = 1;
    tsi.pWaitSemaphoreValues = &wait_value;
    tsi.signalSemaphoreValueCount = nsig;
    tsi.pSignalSemaphoreValues = sig_values;

    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.pNext = &tsi;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &vs_ready;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = nsig;
    si.pSignalSemaphores = signal_sems;

    VkResult vr = vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    printf("submit rc=%d (sems=%d)\n", vr, nsig);
    vr = vkQueueWaitIdle(queue);
    printf("queue idle rc=%d\n", vr);

    for (int p = 0; p < nplanes_used; p++) vkf->sem_value[p] = sig_values[p];

    // ---- 读回校验 ----
    AVFrame *cpu = av_frame_alloc();
    ret = av_hwframe_transfer_data(cpu, fr, 0);
    printf("transfer_data rc=%d\n", ret);
    if (ret >= 0) {
        printf("cpu: %dx%d fmt=%d Y[0]=%u Y[last]=%u U[0]=%u\n", cpu->width, cpu->height, cpu->format,
               cpu->data[0][0], cpu->data[0][cpu->linesize[0] * (cpu->height - 1) + cpu->width - 1],
               cpu->data[1][0]);
    }

    vkDestroyCommandPool(vk, pool, NULL);
    vkDestroyBuffer(vk, vbuf, NULL);
    vkFreeMemory(vk, vmem, NULL);
    av_frame_free(&cpu);
    av_frame_free(&fr);
    av_buffer_unref(&frames_ref);
    av_buffer_unref(&dev_ref);
    return 0;
}
