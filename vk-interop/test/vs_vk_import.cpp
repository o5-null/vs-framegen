/* 验证 mpv 侧要做的事：把 VS 导出的 Vulkan 线性 plane 导入到另一个 VkDevice，
 * 用一次 GPU 拷贝转成 tiled VkImage，再取回校验。
 * 这是「VS 帧 → VO 无 CPU 回读」的最小可行证据。
 * 用法: vs_vk_import.exe
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <windows.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_win32.h>

#define VS_USE_LATEST_API
#include "VapourSynth4.h"
#include "VSVulkan4.h"

#define PKG "C:\\msys64\\clang64\\lib\\python3.14\\site-packages\\vapoursynth\\"
typedef const VSAPI *(VS_CC *GetVSAPIFn)(int);

static VkInstance inst;
static VkDevice dev;
static VkPhysicalDevice pdev;
static VkQueue queue;
static uint32_t qfam;
static PFN_vkGetMemoryWin32HandlePropertiesKHR pGetMemProps;
static PFN_vkImportSemaphoreWin32HandleKHR pImportSem;

#define CK(x) do { VkResult _r = (x); if (_r) { printf("VK FAIL %s rc=%d (%s:%d)\n", #x, _r, __FILE__, __LINE__); return 1; } } while (0)

static uint32_t mem_type_bits(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pdev, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    return UINT32_MAX;
}
static uint32_t mem_type_for(VkBuffer buf, VkMemoryPropertyFlags want) {
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, buf, &mr);
    return mem_type_bits(mr.memoryTypeBits, want);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const uint32_t W = 1920, H = 1080;

    /* ---- VS 侧：GPU 帧 + 导出 plane 0 ---- */
    HMODULE hVS = LoadLibraryA(PKG "libvapoursynth.dll");
    if (!hVS) { printf("LoadLibrary(libvapoursynth) err=%d\n", (int)GetLastError()); return 1; }
    const VSAPI *vsapi = ((GetVSAPIFn)GetProcAddress(hVS, "getVapourSynthAPI"))(VAPOURSYNTH_API_VERSION);
    const VSVULKANAPI *vkapi = vsapi->getVulkanAPI();
    VSCore *core = vsapi->createCore(0);
    VSVideoFormat fmt;
    vsapi->getVideoFormatByID(&fmt, pfYUV420P8, core);
    const VSFrame *frame = vkapi->newGPUVideoFrame(&fmt, W, H, NULL, core);
    if (!frame) { printf("newGPUVideoFrame failed\n"); return 1; }
    VSVulkanExportedMemory ex;
    memset(&ex, 0, sizeof ex);
    char err[1024] = {0};
    if (vkapi->exportGPUPlane(frame, 0, &ex, err, sizeof err)) { printf("export: %s\n", err); return 1; }
    VSVulkanCoreInfo ci;
    memset(&ci, 0, sizeof ci);
    if (vkapi->getVulkanCoreInfo(core, &ci, err, sizeof err)) { printf("getVulkanCoreInfo: %s\n", err); return 1; }
    printf("VS plane: handleType=0x%x memType=%u offset=%llu size=%llu memSize=%llu\n",
           ex.handleType, ex.memoryTypeIndex, (unsigned long long)ex.offset,
           (unsigned long long)ex.size, (unsigned long long)ex.memorySize);
    printf("VS device: %s luidValid=%d\n", ci.deviceName, ci.deviceLUIDValid);

    /* ---- 建一个「和 mpv 一样」的 VkDevice，按 LUID 选同一块 GPU ---- */
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    ai.apiVersion = VK_API_VERSION_1_3;
    const char *iext[] = { VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
                           VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = iext;
    CK(vkCreateInstance(&ici, NULL, &inst));

    uint32_t n = 0;
    vkEnumeratePhysicalDevices(inst, &n, NULL);
    VkPhysicalDevice *pds = (VkPhysicalDevice *)malloc(n * sizeof *pds);
    vkEnumeratePhysicalDevices(inst, &n, pds);
    pdev = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceIDProperties idp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
        VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
        p2.pNext = &idp;
        vkGetPhysicalDeviceProperties2(pds[i], &p2);
        if (ci.deviceLUIDValid && memcmp(idp.deviceLUID, ci.deviceLUID, VK_LUID_SIZE) == 0) { pdev = pds[i]; break; }
    }
    if (!pdev) { printf("no matching physical device\n"); return 1; }
    free(pds);

    float prio = 1.0f;
    qfam = UINT32_MAX;
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pdev, &qn, NULL);
    VkQueueFamilyProperties *qp = (VkQueueFamilyProperties *)malloc(qn * sizeof *qp);
    vkGetPhysicalDeviceQueueFamilyProperties(pdev, &qn, qp);
    for (uint32_t i = 0; i < qn; i++) if (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { qfam = i; break; }
    free(qp);
    if (qfam == UINT32_MAX) { printf("no compute queue\n"); return 1; }

    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueFamilyIndex = qfam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    const char *dext[] = { VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME };
    VkPhysicalDeviceTimelineSemaphoreFeatures tsf = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES };
    tsf.timelineSemaphore = VK_TRUE;
    VkPhysicalDeviceVulkan12Features v12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    v12.pNext = &tsf;
    v12.timelineSemaphore = VK_TRUE;
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.pNext = &v12;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 2;
    dci.ppEnabledExtensionNames = dext;
    CK(vkCreateDevice(pdev, &dci, NULL, &dev));
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    pGetMemProps = (PFN_vkGetMemoryWin32HandlePropertiesKHR)vkGetDeviceProcAddr(dev, "vkGetMemoryWin32HandlePropertiesKHR");
    pImportSem = (PFN_vkImportSemaphoreWin32HandleKHR)vkGetDeviceProcAddr(dev, "vkImportSemaphoreWin32HandleKHR");

    /* ---- 导入 VS 的 NT 句柄：必须是同一个 memoryTypeIndex + 整个 allocationSize ---- */
    {
        int types[] = { ex.handleType, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
                        VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT,
                        VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_HEAP_BIT };
        for (int i = 0; i < 4; i++) {
            VkPhysicalDeviceExternalBufferInfo ebi = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO };
            ebi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            ebi.handleType = (VkExternalMemoryHandleTypeFlagBits)types[i];
            VkExternalBufferProperties ebp = { VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES };
            vkGetPhysicalDeviceExternalBufferProperties(pdev, &ebi, &ebp);
            printf("  raw htype=0x%x: compatible=0x%x external=0x%x features=0x%x\n", types[i],
                   ebp.externalMemoryProperties.compatibleHandleTypes,
                   ebp.externalMemoryProperties.externalMemoryFeatures,
                   ebp.externalMemoryProperties.exportFromImportedHandleTypes);
            VkMemoryWin32HandlePropertiesKHR hp = { VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR };
            VkResult hr = pGetMemProps(dev, (VkExternalMemoryHandleTypeFlagBits)types[i], (HANDLE)ex.handle, &hp);
            printf("  htype=0x%x handle props rc=%d memTypeBits=0x%x\n", types[i], hr, hp.memoryTypeBits);
        }
    }
    VkImportMemoryWin32HandleInfoKHR imp = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR };
    imp.handleType = (VkExternalMemoryHandleTypeFlagBits)ex.handleType;
    imp.handle = (HANDLE)ex.handle;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.pNext = &imp;
    mai.allocationSize = ex.memorySize;
    mai.memoryTypeIndex = ex.memoryTypeIndex;
    VkDeviceMemory vmem;
    CK(vkAllocateMemory(dev, &mai, NULL, &vmem));
    CloseHandle((HANDLE)ex.handle);
    printf("imported VS memory: %llu MiB type %u\n", (unsigned long long)(ex.memorySize >> 20), ex.memoryTypeIndex);

    VkExternalMemoryBufferCreateInfo emb = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO };
    emb.handleTypes = (VkExternalMemoryHandleTypeFlagBits)ex.handleType;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.pNext = &emb;
    bci.size = ex.memorySize;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer vbuf;
    CK(vkCreateBuffer(dev, &bci, NULL, &vbuf));
    CK(vkBindBufferMemory(dev, vbuf, vmem, 0));
    printf("VS plane bound as VkBuffer (offset %llu)\n", (unsigned long long)ex.offset);

    /* ---- 同步：把 VS 的时间线信号量导入本设备，等待 plane 就绪 ---- */
    {
        VSVulkanPlaneInfo pi;
        memset(&pi, 0, sizeof pi);
        if (vkapi->getGPUPlane(frame, 0, &pi)) { printf("getGPUPlane failed\n"); return 1; }
        printf("getGPUPlane: buffer=%p size=%llu readySem=%p value=%llu\n", (void *)pi.buffer,
               (unsigned long long)pi.bufferSize, (void *)pi.readySemaphore, (unsigned long long)pi.readyValue);
        if (pi.readySemaphore) {
            VSVulkanExportedSemaphore se;
            memset(&se, 0, sizeof se);
            if (vkapi->exportGPUSemaphore(core, pi.readySemaphore, &se, err, sizeof err)) {
                printf("exportGPUSemaphore: %s\n", err); return 1;
            }
            printf("exported timeline sem handleType=0x%x\n", se.handleType);
            VkSemaphoreTypeCreateInfo stci = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
            stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            stci.initialValue = 0;
            VkImportSemaphoreWin32HandleInfoKHR ish = { VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR };
            ish.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            ish.handle = (HANDLE)se.handle;
            VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
            sci.pNext = &stci;
            VkSemaphore sem;
            CK(vkCreateSemaphore(dev, &sci, NULL, &sem));
            CK(pImportSem(dev, &ish));
            CloseHandle((HANDLE)se.handle);
            VkSemaphoreWaitInfo wi = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
            wi.semaphoreCount = 1;
            wi.pSemaphores = &sem;
            wi.pValues = &pi.readyValue;
            VkResult wr = vkWaitSemaphores(dev, &wi, 1000000000ull);
            printf("wait VS timeline value %llu: rc=%d %s\n", (unsigned long long)pi.readyValue, wr,
                   wr == VK_SUCCESS ? "ready" : "TIMEOUT/FAIL");
            vkDestroySemaphore(dev, sem, NULL);
            if (wr != VK_SUCCESS) return 1;
        } else printf("no ready semaphore (already ready)\n");
    }

    /* ---- tiled image，做一次 buffer -> image 拷贝，这是 VO 能采样的形态 ---- */
    VkImageCreateInfo imci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    imci.imageType = VK_IMAGE_TYPE_2D;
    imci.format = VK_FORMAT_R8_UNORM;
    imci.extent = (VkExtent3D){ W, H, 1 };
    imci.mipLevels = 1;
    imci.arrayLayers = 1;
    imci.samples = VK_SAMPLE_COUNT_1_BIT;
    imci.tiling = VK_IMAGE_TILING_OPTIMAL;
    imci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage img;
    CK(vkCreateImage(dev, &imci, NULL, &img));
    VkMemoryRequirements imr;
    vkGetImageMemoryRequirements(dev, img, &imr);
    VkMemoryAllocateInfo imai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    imai.allocationSize = imr.size;
    imai.memoryTypeIndex = mem_type_bits(imr.memoryTypeBits, 0);
    VkDeviceMemory imgMem;
    CK(vkAllocateMemory(dev, &imai, NULL, &imgMem));
    CK(vkBindImageMemory(dev, img, imgMem, 0));

    /* 读回用的 host visible buffer */
    VkBufferCreateInfo rb = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    rb.size = ex.size;
    rb.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer rbuf;
    CK(vkCreateBuffer(dev, &rb, NULL, &rbuf));
    VkMemoryRequirements rmr;
    vkGetBufferMemoryRequirements(dev, rbuf, &rmr);
    VkMemoryAllocateInfo rmai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    rmai.allocationSize = rmr.size;
    rmai.memoryTypeIndex = mem_type_for(rbuf, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkDeviceMemory rmem;
    CK(vkAllocateMemory(dev, &rmai, NULL, &rmem));
    CK(vkBindBufferMemory(dev, rbuf, rmem, 0));

    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpci.queueFamilyIndex = qfam;
    VkCommandPool pool;
    CK(vkCreateCommandPool(dev, &cpci, NULL, &pool));
    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cb;
    CK(vkAllocateCommandBuffers(dev, &cbai, &cb));

    VkCommandBufferBeginInfo cbbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    CK(vkBeginCommandBuffer(cb, &cbbi));
    vkCmdFillBuffer(cb, vbuf, ex.offset, ex.size, 0x5a5a5a5a);
    VkBufferMemoryBarrier bmb = { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
    bmb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bmb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    bmb.srcQueueFamilyIndex = bmb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bmb.buffer = vbuf;
    bmb.offset = ex.offset;
    bmb.size = ex.size;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1, &bmb, 0, NULL);

    VkImageMemoryBarrier imb = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    imb.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    imb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    imb.srcQueueFamilyIndex = imb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    imb.image = img;
    imb.subresourceRange = (VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    imb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &imb);

    VkBufferImageCopy bic;
    memset(&bic, 0, sizeof bic);
    bic.bufferOffset = ex.offset;
    bic.bufferRowLength = 0;   /* 紧密排布 */
    bic.bufferImageHeight = 0;
    bic.imageSubresource = (VkImageSubresourceLayers){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    bic.imageExtent = (VkExtent3D){ W, H, 1 };
    vkCmdCopyBufferToImage(cb, vbuf, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);

    imb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    imb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    imb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    imb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &imb);

    bic.bufferOffset = 0;
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf, 1, &bic);
    CK(vkEndCommandBuffer(cb));

    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    for (int rep = 0; rep < 20; rep++) {
        if (rep == 0) QueryPerformanceCounter(&t0);
        CK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
    }
    CK(vkQueueWaitIdle(queue));
    QueryPerformanceCounter(&t1);
    double ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart / 20.0;
    printf("buffer<->image copy 1920x1080: %.3f ms/次\n", ms);

    void *mp = NULL;
    CK(vkMapMemory(dev, rmem, 0, ex.size, 0, &mp));
    const unsigned char *p = (const unsigned char *)mp;
    size_t bad = 0;
    for (size_t i = 0; i < (size_t)ex.size; i++) if (p[i] != 0x5a) bad++;
    printf("readback: %s (mismatch %zu / %llu bytes, first=%02x)\n",
           bad == 0 ? "ALL 0x5a" : "MISMATCH", bad, (unsigned long long)ex.size, p[0]);
    vkUnmapMemory(dev, rmem);

    vkDestroyCommandPool(dev, pool, NULL);
    vkDestroyBuffer(dev, rbuf, NULL);
    vkFreeMemory(dev, rmem, NULL);
    vkDestroyImage(dev, img, NULL);
    vkFreeMemory(dev, imgMem, NULL);
    vkDestroyBuffer(dev, vbuf, NULL);
    vkFreeMemory(dev, vmem, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    vsapi->freeFrame(frame);
    vsapi->freeCore(core);
    return 0;
}
