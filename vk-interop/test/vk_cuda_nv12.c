/* 原型 2b：nvdec 形态（线性 DEVICE 指针，NV12）→ 两张 Vulkan 平面图，零拷贝。
 *
 * 顺序很重要（实测）：必须"先建 Vulkan 图像并导出句柄，再初始化 CUDA 并导入"；
 * 反过来会在 cuExternalMemoryGetMappedMipmappedArray 收到 208 ALREADY_MAPPED。
 *
 * 平面 0：R8_UNORM 1920x816（luma）；平面 1：R8G8_UNORM 960x408（chroma）。
 * 每帧：cuMemcpy2D(device->array) ×2 + 时间线信号量 signal，随后 Vulkan 读回比对。
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <windows.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_win32.h>
#include <cuda.h>

#define W 1920
#define H 816

typedef CUresult (CUDAAPI *fn_int)(unsigned);
typedef CUresult (CUDAAPI *fn_devget)(CUdevice *, int);
typedef CUresult (CUDAAPI *fn_primctx)(CUcontext *, CUdevice);
typedef CUresult (CUDAAPI *fn_ctxset)(CUcontext);
typedef CUresult (CUDAAPI *fn_impmem)(CUexternalMemory *, const CUDA_EXTERNAL_MEMORY_HANDLE_DESC *);
typedef CUresult (CUDAAPI *fn_mapmip)(CUmipmappedArray *, CUexternalMemory, const CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC *);
typedef CUresult (CUDAAPI *fn_getlevel)(CUarray *, CUmipmappedArray, unsigned);
typedef CUresult (CUDAAPI *fn_cpy2d)(const CUDA_MEMCPY2D *);
typedef CUresult (CUDAAPI *fn_memalloc)(CUdeviceptr *, size_t);
typedef CUresult (CUDAAPI *fn_impsem)(CUexternalSemaphore *, const CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC *);
typedef CUresult (CUDAAPI *fn_sigsem)(const CUexternalSemaphore *, const CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS *, unsigned, CUstream);
typedef CUresult (CUDAAPI *fn_errstr)(CUresult, const char **);
typedef CUresult (CUDAAPI *fn_ctxsync)(void);

static fn_int pInit; static fn_devget pDevGet; static fn_primctx pPrimCtx;
static fn_ctxset pCtxSet; static fn_impmem pImpMem; static fn_mapmip pMapMip;
static fn_getlevel pGetLevel; static fn_cpy2d pCpy2D; static fn_memalloc pMemAlloc;
static fn_impsem pImpSem; static fn_sigsem pSigSem; static fn_errstr pErrStr;
static fn_ctxsync pCtxSync;

static VkDevice dev; static VkPhysicalDevice pdev; static VkQueue queue;
static uint32_t qfam;
static PFN_vkGetMemoryWin32HandleKHR pGetMemHandle;

#define CK(x) do { VkResult _r=(x); if(_r){printf("VK FAIL %s rc=%d (line %d)\n",#x,_r,__LINE__);return 1;} } while(0)
#define CC(x) do { CUresult _r=(x); if(_r){const char *_s=0;if(pErrStr)pErrStr(_r,&_s);printf("CU FAIL %s rc=%d %s\n",#x,_r,_s?_s:"");return 1;} } while(0)

// 一到两张平面图（多平面格式用多张 R8/R8G8 图，而不是一张 multiplane 图）
struct plane {
    VkFormat fmt;
    VkImage img;
    VkDeviceMemory mem;
    size_t size;
    int pw, ph, ch;
    HANDLE vk_handle;
    CUexternalMemory ext;
    CUarray arr;
};

static uint32_t mem_type_for(VkMemoryRequirements mr, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pdev, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((mr.memoryTypeBits & (1u << i)) &&
            (mp.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

// 只做 Vulkan 侧：建图、独占分配、绑定、导出 NT 句柄（此时 CUDA 还没初始化）
static int plane_create_vk(struct plane *p, VkFormat fmt, int w, int h, int ch)
{
    memset(p, 0, sizeof(*p));
    p->fmt = fmt; p->pw = w; p->ph = h; p->ch = ch;

    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                              VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                              VK_IMAGE_USAGE_SAMPLED_BIT;
    VkExternalMemoryImageCreateInfo emi = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO };
    emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkImageCreateInfo imci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    imci.pNext = &emi;
    imci.imageType = VK_IMAGE_TYPE_2D;
    imci.format = fmt;
    imci.extent = (VkExtent3D){ w, h, 1 };
    imci.mipLevels = 1; imci.arrayLayers = 1; imci.samples = VK_SAMPLE_COUNT_1_BIT;
    imci.tiling = VK_IMAGE_TILING_OPTIMAL;
    imci.usage = usage;
    imci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    CK(vkCreateImage(dev, &imci, NULL, &p->img));

    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, p->img, &mr);
    VkExportMemoryAllocateInfo exa = { VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO };
    exa.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkMemoryDedicatedAllocateInfo ded = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO };
    ded.image = p->img; exa.pNext = &ded;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.pNext = &exa; mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mem_type_for(mr, 0);
    CK(vkAllocateMemory(dev, &mai, NULL, &p->mem));
    CK(vkBindImageMemory(dev, p->img, p->mem, 0));
    p->size = mr.size;

    VkMemoryGetWin32HandleInfoKHR gi = { VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR };
    gi.memory = p->mem; gi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    CK(pGetMemHandle(dev, &gi, &p->vk_handle));
    printf("fmt=%d %dx%d ch=%d mem=%llu handle=%p\n",
           fmt, w, h, ch, (unsigned long long)mr.size, (void *)p->vk_handle);
    return 0;
}

// CUDA 侧：导入 + 映射成 CUarray（必须在 cuInit/ctxSet 之后）
static int plane_map_cu(struct plane *p)
{
    CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd = { 0 };
    hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32;
    hd.handle.win32.handle = p->vk_handle;
    hd.size = p->size;
    CC(pImpMem(&p->ext, &hd));

    CUarray_format af = (p->fmt == VK_FORMAT_R16_UNORM || p->fmt == VK_FORMAT_R16G16_UNORM)
                        ? CU_AD_FORMAT_UNSIGNED_INT16 : CU_AD_FORMAT_UNSIGNED_INT8;
    CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC mad = { 0 };
    mad.offset = 0;
    mad.arrayDesc = (CUDA_ARRAY3D_DESCRIPTOR){ p->pw, p->ph, 0, af, p->ch, 0 };
    mad.numLevels = 1;
    CUmipmappedArray mma;
    CC(pMapMip(&mma, p->ext, &mad));
    CC(pGetLevel(&p->arr, mma, 0));
    printf("  -> mapped %dx%d ch=%d\n", p->pw, p->ph, p->ch);
    return 0;
}

// 初始化 CUDA（顺序实验用：可在建图前或建图后调用）
static int cuda_boot(void)
{
    HMODULE hcu = LoadLibraryA("nvcuda.dll");
    if (!hcu) { printf("no nvcuda.dll\n"); return 1; }
    pInit = (fn_int)GetProcAddress(hcu, "cuInit");
    pDevGet = (fn_devget)GetProcAddress(hcu, "cuDeviceGet");
    pPrimCtx = (fn_primctx)GetProcAddress(hcu, "cuDevicePrimaryCtxRetain");
    pCtxSet = (fn_ctxset)GetProcAddress(hcu, "cuCtxSetCurrent");
    pImpMem = (fn_impmem)GetProcAddress(hcu, "cuImportExternalMemory");
    pMapMip = (fn_mapmip)GetProcAddress(hcu, "cuExternalMemoryGetMappedMipmappedArray");
    pGetLevel = (fn_getlevel)GetProcAddress(hcu, "cuMipmappedArrayGetLevel");
    pCpy2D = (fn_cpy2d)GetProcAddress(hcu, "cuMemcpy2D_v2");
    pMemAlloc = (fn_memalloc)GetProcAddress(hcu, "cuMemAlloc_v2");
    pImpSem = (fn_impsem)GetProcAddress(hcu, "cuImportExternalSemaphore");
    pSigSem = (fn_sigsem)GetProcAddress(hcu, "cuSignalExternalSemaphoresAsync");
    pErrStr = (fn_errstr)GetProcAddress(hcu, "cuGetErrorString");
    pCtxSync = (fn_ctxsync)GetProcAddress(hcu, "cuCtxSynchronize");
    if (!pInit || !pMapMip || !pCpy2D || !pMemAlloc || !pSigSem)
        return 1;
    CC(pInit(0));
    CUdevice cudev;
    CC(pDevGet(&cudev, 0));
    CUcontext ctx;
    CC(pPrimCtx(&ctx, cudev));
    CC(pCtxSet(ctx));
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    int one_plane = 0, cuda_first = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "1")) one_plane = 1;
        if (!strcmp(argv[i], "cudafirst")) cuda_first = 1;
        if (!strcmp(argv[i], "vkfirst")) cuda_first = 0;
    }
    printf("mode: planes=%d cuda_first=%d\n", one_plane ? 1 : 2, cuda_first);

    /* ---------- Vulkan 设备 ---------- */
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    ai.apiVersion = VK_API_VERSION_1_3;
    const char *iext[] = { VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
                           VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = 2; ici.ppEnabledExtensionNames = iext;
    VkInstance inst;
    CK(vkCreateInstance(&ici, NULL, &inst));
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(inst, &n, NULL);
    VkPhysicalDevice *pds = malloc(n * sizeof(*pds));
    vkEnumeratePhysicalDevices(inst, &n, pds);
    pdev = pds[0]; free(pds);

    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pdev, &qn, NULL);
    VkQueueFamilyProperties *qp = malloc(qn * sizeof(*qp));
    vkGetPhysicalDeviceQueueFamilyProperties(pdev, &qn, qp);
    for (uint32_t i = 0; i < qn; i++)
        if (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { qfam = i; break; }
    free(qp);

    float prio = 1.f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueFamilyIndex = qfam; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    const char *dext[] = { VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
                           VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME };
    VkPhysicalDeviceVulkan12Features v12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    v12.timelineSemaphore = VK_TRUE;
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.pNext = &v12; dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 2; dci.ppEnabledExtensionNames = dext;
    CK(vkCreateDevice(pdev, &dci, NULL, &dev));
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    pGetMemHandle = (PFN_vkGetMemoryWin32HandleKHR)vkGetDeviceProcAddr(dev, "vkGetMemoryWin32HandleKHR");
    PFN_vkGetSemaphoreWin32HandleKHR pGetSemHandle =
        (PFN_vkGetSemaphoreWin32HandleKHR)vkGetDeviceProcAddr(dev, "vkGetSemaphoreWin32HandleKHR");

    /* ---------- 先建 Vulkan 图像并导出 ---------- */
    struct plane y, uv;
    if (plane_create_vk(&y, VK_FORMAT_R8_UNORM, W, H, 1))
        return 1;
    if (!one_plane && plane_create_vk(&uv, VK_FORMAT_R8G8_UNORM, W / 2, H / 2, 2))
        return 1;

    /* 时间线信号量（Vulkan 导出，CUDA signal） */
    VkSemaphoreTypeCreateInfo stci = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
    stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE; stci.initialValue = 0;
    VkExportSemaphoreCreateInfo esci = { VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO };
    esci.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT; esci.pNext = &stci;
    VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    sci.pNext = &esci;
    VkSemaphore sem;
    CK(vkCreateSemaphore(dev, &sci, NULL, &sem));
    VkSemaphoreGetWin32HandleInfoKHR gs = { VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR };
    gs.semaphore = sem; gs.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    HANDLE semH = NULL;
    CK(pGetSemHandle(dev, &gs, &semH));

    if (cuda_first && cuda_boot()) return 1;

    /* ---------- 之后初始化 CUDA 并映射 ---------- */
    if (!cuda_first && cuda_boot()) return 1;

    if (plane_map_cu(&y)) return 1;
    if (!one_plane && plane_map_cu(&uv)) return 1;

    CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC hsd = { 0 };
    hsd.type = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_WIN32;
    hsd.handle.win32.handle = semH;
    CUexternalSemaphore csem;
    CC(pImpSem(&csem, &hsd));

    /* 伪 nvdec 帧：device 线性缓冲，pitch 2048，高度按 832 对齐 */
    int ypitch = 2048, uvpitch = 2048, yrows = 832;
    CUdeviceptr srcY, srcUV = 0;
    CC(pMemAlloc(&srcY, (size_t)ypitch * yrows));
    if (!one_plane)
        CC(pMemAlloc(&srcUV, (size_t)uvpitch * (yrows / 2)));

    uint8_t *buf = malloc((size_t)ypitch * yrows);
    CUDA_MEMCPY2D cp = { 0 };
    cp.srcMemoryType = CU_MEMORYTYPE_HOST; cp.srcHost = buf; cp.srcPitch = ypitch;
    cp.dstMemoryType = CU_MEMORYTYPE_DEVICE; cp.dstDevice = srcY; cp.dstPitch = ypitch;
    cp.WidthInBytes = ypitch; cp.Height = yrows;
    for (int r = 0; r < yrows; r++)
        for (int c = 0; c < ypitch; c++)
            buf[r * ypitch + c] = (uint8_t)((r * 3 + c * 7) & 0xff);
    CC(pCpy2D(&cp));

    if (!one_plane) {
        for (int r = 0; r < yrows / 2; r++)
            for (int c = 0; c < ypitch; c++)
                buf[r * ypitch + c] = (uint8_t)((r * 5 + c * 11) & 0xff);
        cp.dstDevice = srcUV; cp.Height = yrows / 2;
        CC(pCpy2D(&cp));
    }

    /* 每帧：device->array 拷贝 + signal（200 帧，测每帧成本） */
    LARGE_INTEGER freq, a, b;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&a);
    uint64_t seq = 0;
    int frames = 200;
    for (int i = 0; i < frames; i++) {
        CUDA_MEMCPY2D c = { 0 };
        c.srcMemoryType = CU_MEMORYTYPE_DEVICE; c.srcDevice = srcY; c.srcPitch = ypitch;
        c.dstMemoryType = CU_MEMORYTYPE_ARRAY; c.dstArray = y.arr;
        c.WidthInBytes = W; c.Height = H;
        CC(pCpy2D(&c));
        if (!one_plane) {
            c.srcDevice = srcUV; c.srcPitch = uvpitch;
            c.dstArray = uv.arr;
            c.WidthInBytes = W; c.Height = H / 2;
            CC(pCpy2D(&c));
        }
        CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS sp = { 0 };
        sp.params.fence.value = ++seq;
        CC(pSigSem(&csem, &sp, 1, 0));
    }
    CC(pCtxSync());
    QueryPerformanceCounter(&b);
    double ms = (double)(b.QuadPart - a.QuadPart) * 1000.0 / freq.QuadPart;
    printf("copy+signal %.3f ms/帧 (%d 帧)\n", ms / frames, frames);

    /* 等最后一帧写完 */
    VkSemaphoreWaitInfo wi = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
    uint64_t want = seq;
    wi.semaphoreCount = 1; wi.pSemaphores = &sem; wi.pValues = &want;
    if (vkWaitSemaphores(dev, &wi, 2000000000ull)) { printf("wait sem failed\n"); return 1; }

    /* Vulkan 读回两个平面 */
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.size = (VkDeviceSize)W * H + (VkDeviceSize)W * (H / 2);
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer rbuf;
    CK(vkCreateBuffer(dev, &bci, NULL, &rbuf));
    VkMemoryRequirements rmr;
    vkGetBufferMemoryRequirements(dev, rbuf, &rmr);
    VkMemoryAllocateInfo rmai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    rmai.allocationSize = rmr.size;
    rmai.memoryTypeIndex = mem_type_for(rmr, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkDeviceMemory rmem;
    CK(vkAllocateMemory(dev, &rmai, NULL, &rmem));
    CK(vkBindBufferMemory(dev, rbuf, rmem, 0));

    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpci.queueFamilyIndex = qfam;
    VkCommandPool pool;
    CK(vkCreateCommandPool(dev, &cpci, NULL, &pool));
    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cbai.commandPool = pool; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbai.commandBufferCount = 1;
    VkCommandBuffer cmd;
    CK(vkAllocateCommandBuffers(dev, &cbai, &cmd));

    VkCommandBufferBeginInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    CK(vkBeginCommandBuffer(cmd, &cbi));
    for (int i = 0; i < (one_plane ? 1 : 2); i++) {
        struct plane *p = i == 0 ? &y : &uv;
        VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = p->img;
        b.subresourceRange = (VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        VkBufferImageCopy reg = { 0 };
        reg.bufferOffset = i == 0 ? 0 : (VkDeviceSize)W * H;
        reg.imageSubresource = (VkImageSubresourceLayers){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        reg.imageExtent = (VkExtent3D){ p->pw, p->ph, 1 };
        vkCmdCopyImageToBuffer(cmd, p->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf, 1, &reg);
    }
    CK(vkEndCommandBuffer(cmd));
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
    CK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
    CK(vkQueueWaitIdle(queue));

    void *mapped;
    CK(vkMapMemory(dev, rmem, 0, VK_WHOLE_SIZE, 0, &mapped));
    uint8_t *m = mapped;
    int badY = 0, badUV = 0;
    // 读回缓冲按紧密排列（bufferRowLength=0），行跨度 = 平面宽
    for (int r = 0; r < H; r++)
        for (int c = 0; c < W; c++)
            if (m[r * W + c] != (uint8_t)((r * 3 + c * 7) & 0xff))
                badY++;
    if (!one_plane) {
        uint8_t *uvm = m + (VkDeviceSize)W * H;
        for (int r = 0; r < H / 2; r++)
            for (int c = 0; c < W; c++)
                if (uvm[r * W + c] != (uint8_t)((r * 5 + c * 11) & 0xff))
                    badUV++;
    }
    printf("luma mismatch=%d/%d chroma mismatch=%d/%d -> %s\n",
           badY, W * H, badUV, (one_plane ? 0 : W * H / 2),
           (badY || badUV) ? "DIFF" : "MATCH");
    return (badY || badUV) ? 1 : 0;
}
