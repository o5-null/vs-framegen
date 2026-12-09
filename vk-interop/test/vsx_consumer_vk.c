// vsx_consumer_vk.c — M1 消费端（Vulkan 版）
// 图：BlankClip(YUV420P8) -> std.GPUUpload -> vsxexport.Export
// 宿主用独立 VkDevice 导入 VS 导出的线性 plane，等待 ready 时间线，拷到 staging 校验，
// 再在 done 时间线上发信号。与 mpv VO 侧走的是同一条 Vulkan 路径。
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

#include "../vs-plugin/vsx_ring.h"

#define PKG "C:\\msys64\\clang64\\lib\\python3.14\\site-packages\\vapoursynth\\"
#define PLUGIN_DIR "E:\\code\\dlssg-vfi\\work\\vk-interop\\vs-plugin"

typedef const VSAPI *(VS_CC *GetVSAPIFn)(int);

static VkInstance inst;
static VkDevice dev;
static VkPhysicalDevice pdev;
static VkQueue queue;
static uint32_t qfam;
static PFN_vkImportSemaphoreWin32HandleKHR pImportSem;

static int (*p_ring_ready)(void);
static int (*p_ring_pop)(VsxFrame *, int);

#define CK(x) do { VkResult _r = (x); if (_r) { printf("VK FAIL %s rc=%d (%s:%d)\n", #x, _r, __FILE__, __LINE__); return 1; } } while (0)

static uint32_t mem_type_bits(uint32_t bits, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pdev, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

#define MAX_IMPORTS 8
typedef struct { uint64_t id; VkDeviceMemory mem; VkBuffer buf; } Imported;
static Imported g_imports[MAX_IMPORTS];
static int g_nimports;

#define MAX_SEMS 8
typedef struct { int64_t handle; VkSemaphore sem; } SemEntry;
static SemEntry g_sems[MAX_SEMS];
static int g_nsems;

static VkSemaphore get_sem(int64_t handle)
{
    if (!handle) return VK_NULL_HANDLE;
    if (!pImportSem) { printf("pImportSem is NULL\n"); return VK_NULL_HANDLE; }
    for (int i = 0; i < g_nsems; i++) if (g_sems[i].handle == handle) return g_sems[i].sem;
    if (g_nsems >= MAX_SEMS) return VK_NULL_HANDLE;
    VkSemaphoreTypeCreateInfo stci = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
    stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    stci.initialValue = 0;
    VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    sci.pNext = &stci;
    VkSemaphore sem;
    printf("get_sem: creating sem for handle %lld\n", (long long)handle);
    if (vkCreateSemaphore(dev, &sci, NULL, &sem)) return VK_NULL_HANDLE;
    printf("get_sem: importing handle\n");
    VkImportSemaphoreWin32HandleInfoKHR ish = { VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR };
    ish.semaphore = sem;
    ish.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    ish.handle = (HANDLE)(uintptr_t)handle;
    VkResult ir = pImportSem(dev, &ish);
    printf("get_sem: import rc=%d\n", ir);
    if (ir) { vkDestroySemaphore(dev, sem, NULL); return VK_NULL_HANDLE; }
    CloseHandle((HANDLE)(uintptr_t)handle);
    g_sems[g_nsems].handle = handle;
    g_sems[g_nsems].sem = sem;
    g_nsems++;
    return sem;
}

// 按 memoryId 缓存导入的分配；整个 allocation 只导入一次
static VkBuffer get_plane_buffer(VsxPlane *pl, uint64_t *out_offset, uint64_t *out_size)
{
    for (int i = 0; i < g_nimports; i++) {
        if (g_imports[i].id == pl->memoryId) {
            *out_offset = pl->offset; *out_size = pl->size;
            return g_imports[i].buf;
        }
    }
    if (g_nimports >= MAX_IMPORTS) return VK_NULL_HANDLE;

    VkImportMemoryWin32HandleInfoKHR imp = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR };
    imp.handleType = (VkExternalMemoryHandleTypeFlagBits)pl->handleType;
    imp.handle = (HANDLE)(uintptr_t)pl->handle;

    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.pNext = &imp;
    mai.allocationSize = pl->allocSize;
    mai.memoryTypeIndex = pl->memTypeIndex;
    VkDeviceMemory vmem;
    if (vkAllocateMemory(dev, &mai, NULL, &vmem)) { printf("vkAllocateMemory(import) failed\n"); return VK_NULL_HANDLE; }
    CloseHandle((HANDLE)(uintptr_t)pl->handle);

    VkExternalMemoryBufferCreateInfo emb = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO };
    emb.handleTypes = (VkExternalMemoryHandleTypeFlagBits)pl->handleType;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.pNext = &emb;
    bci.size = pl->allocSize;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer buf;
    if (vkCreateBuffer(dev, &bci, NULL, &buf)) { printf("vkCreateBuffer failed\n"); return VK_NULL_HANDLE; }
    if (vkBindBufferMemory(dev, buf, vmem, 0)) { printf("vkBindBufferMemory failed\n"); return VK_NULL_HANDLE; }

    g_imports[g_nimports].id = pl->memoryId;
    g_imports[g_nimports].mem = vmem;
    g_imports[g_nimports].buf = buf;
    g_nimports++;
    *out_offset = pl->offset; *out_size = pl->size;
    return buf;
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
    c->f = f; c->n = n; c->ok = 1;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    HMODULE hVS = LoadLibraryA(PKG "libvapoursynth.dll");
    if (!hVS) { printf("LoadLibrary(vs) failed %lu\n", GetLastError()); return 1; }
    const VSAPI *vsapi = ((GetVSAPIFn)GetProcAddress(hVS, "getVapourSynthAPI"))(VAPOURSYNTH_API_VERSION);
    if (!vsapi) { printf("getVapourSynthAPI failed\n"); return 1; }
    const VSVULKANAPI *vkapi = vsapi->getVulkanAPI();

    SetEnvironmentVariableA("VAPOURSYNTH_EXTRA_PLUGIN_PATH", PLUGIN_DIR);
    VSCore *core = vsapi->createCore(0);
    if (!core) { printf("createCore failed\n"); return 1; }

    char err[1024] = { 0 };
    VSVulkanCoreInfo ci;
    memset(&ci, 0, sizeof ci);
    if (vkapi->getVulkanCoreInfo(core, &ci, err, sizeof err)) { printf("getVulkanCoreInfo: %s\n", err); return 1; }
    printf("VS device: %s luidValid=%d export=0x%x\n", ci.deviceName, ci.deviceLUIDValid, ci.exportHandleType);

    // ---- 独立 VkDevice（按 LUID 选同一块 GPU，与 mpv VO 相同用法）----
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    ai.apiVersion = VK_API_VERSION_1_3;
    const char *iext[] = { VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
                           VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME,
                           VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME };
    VkInstanceCreateInfo icic = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    icic.pApplicationInfo = &ai;
    icic.enabledExtensionCount = 3;
    icic.ppEnabledExtensionNames = iext;
    CK(vkCreateInstance(&icic, NULL, &inst));

    uint32_t npd = 0;
    vkEnumeratePhysicalDevices(inst, &npd, NULL);
    VkPhysicalDevice *pds = (VkPhysicalDevice *)malloc(npd * sizeof *pds);
    vkEnumeratePhysicalDevices(inst, &npd, pds);
    pdev = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < npd; i++) {
        VkPhysicalDeviceIDProperties idp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
        VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
        p2.pNext = &idp;
        vkGetPhysicalDeviceProperties2(pds[i], &p2);
        if (ci.deviceLUIDValid && memcmp(idp.deviceLUID, ci.deviceLUID, VK_LUID_SIZE) == 0) { pdev = pds[i]; break; }
    }
    free(pds);
    if (!pdev) { printf("no matching physical device\n"); return 1; }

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
    pImportSem = (PFN_vkImportSemaphoreWin32HandleKHR)vkGetDeviceProcAddr(dev, "vkImportSemaphoreWin32HandleKHR");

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

    // staging：一次分配，每帧拷一个 plane 进去
    const VkDeviceSize STAGE = 8u << 20;
    VkBufferCreateInfo rb = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    rb.size = STAGE;
    rb.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer sbuf;
    CK(vkCreateBuffer(dev, &rb, NULL, &sbuf));
    VkMemoryRequirements rmr;
    vkGetBufferMemoryRequirements(dev, sbuf, &rmr);
    VkMemoryAllocateInfo rmai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    rmai.allocationSize = rmr.size;
    rmai.memoryTypeIndex = mem_type_bits(rmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkDeviceMemory smem;
    CK(vkAllocateMemory(dev, &rmai, NULL, &smem));
    CK(vkBindBufferMemory(dev, sbuf, smem, 0));

    ring_setup:;
    HMODULE hPlug = LoadLibraryA(PLUGIN_DIR "\\vsxexport.dll");
    if (!hPlug) { printf("LoadLibrary(plugin) failed %lu\n", GetLastError()); return 1; }
    p_ring_ready = (int (*)(void))GetProcAddress(hPlug, "vsx_ring_ready");
    p_ring_pop = (int (*)(VsxFrame *, int))GetProcAddress(hPlug, "vsx_ring_pop");
    if (!p_ring_ready || !p_ring_pop) { printf("ring symbols missing\n"); return 1; }

    // ---- 建图 ----
    VSPlugin *stdp = vsapi->getPluginByNamespace("std", core);
    VSPlugin *vsx = vsapi->getPluginByNamespace("vsxexport", core);
    printf("core=%p std=%p vsx=%p\n", (void *)core, (void *)stdp, (void *)vsx);
    if (!stdp || !vsx) return 1;

    int e = 0;
    VSMap *args = vsapi->createMap();
    vsapi->mapSetInt(args, "format", pfYUV420P8, 0);
    vsapi->mapSetInt(args, "width", 640, 0);
    vsapi->mapSetInt(args, "height", 360, 0);
    vsapi->mapSetInt(args, "length", 10, 0);
    vsapi->mapSetFloat(args, "color", 100.0f, 0);
    vsapi->mapSetFloat(args, "color", 128.0f, 1);
    vsapi->mapSetFloat(args, "color", 128.0f, 1);
    VSMap *r = vsapi->invoke(stdp, "BlankClip", args);
    VSNode *clip = vsapi->mapGetNode(r, "clip", 0, &e);
    printf("BlankClip err=%d clip=%p msg=%s\n", e, (void *)clip, vsapi->mapGetError(r));
    vsapi->freeMap(r); vsapi->freeMap(args);
    if (!clip) return 1;

    args = vsapi->createMap();
    vsapi->mapSetNode(args, "clip", clip, 0);
    r = vsapi->invoke(stdp, "GPUUpload", args);
    VSNode *gpu = vsapi->mapGetNode(r, "clip", 0, &e);
    printf("GPUUpload err=%d node=%p msg=%s\n", e, (void *)gpu, vsapi->mapGetError(r));
    vsapi->freeMap(r); vsapi->freeMap(args);
    if (!gpu) return 1;

    args = vsapi->createMap();
    vsapi->mapSetNode(args, "clip", gpu, 0);
    r = vsapi->invoke(vsx, "Export", args);
    VSNode *out = vsapi->mapGetNode(r, "clip", 0, &e);
    printf("Export err=%d node=%p msg=%s\n", e, (void *)out, vsapi->mapGetError(r));
    vsapi->freeMap(r); vsapi->freeMap(args);
    if (!out) return 1;
    printf("ring ready=%d\n", p_ring_ready());

    Ctx c;
    memset(&c, 0, sizeof c);
    c.vsapi = vsapi;
    c.total = 10;
    for (int n = 0; n < c.total; n++) {
        c.ok = 0; c.f = NULL;
        vsapi->getFrameAsync(n, out, frame_done, &c);
        while (!c.ok) Sleep(1);
        if (c.err[0]) { printf("frame %d error: %s\n", c.n, c.err); c.err[0] = 0; c.vsapi->freeFrame(c.f); c.mismatches++; continue; }

        VsxFrame rf;
        if (p_ring_pop(&rf, 3000) != 1) { printf("frame %d: ring empty\n", c.n); c.vsapi->freeFrame(c.f); c.mismatches++; continue; }

        // 等 VS 的 ready 时间线
        printf("frame %d: rf seq=%llu planes=%d readyH=%lld readyV=%llu doneH=%lld doneV=%llu\n",
               c.n, (unsigned long long)rf.seq, rf.nplanes, (long long)rf.readyHandle,
               (unsigned long long)rf.readyValue, (long long)rf.doneHandle, (unsigned long long)rf.doneValue);
        if (rf.readyHandle && !getenv("VSX_NO_SEM")) {
            VkSemaphore sem = get_sem(rf.readyHandle);
            printf("frame %d: ready sem=%p\n", c.n, (void *)sem);
            if (sem) {
                VkSemaphoreWaitInfo wi = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
                wi.semaphoreCount = 1;
                wi.pSemaphores = &sem;
                wi.pValues = &rf.readyValue;
                VkResult wr = vkWaitSemaphores(dev, &wi, 2000000000ull);   // 2 s
                if (wr) printf("frame %d: wait ready rc=%d\n", c.n, wr);
            }
        }

        int bad = 0;
        for (int p = 0; p < rf.nplanes; p++) {
            if (!rf.planes[p].handle) continue;
            uint64_t off = 0, size = 0;
            VkBuffer vbuf = get_plane_buffer(&rf.planes[p], &off, &size);
            if (!vbuf) { bad++; continue; }

            VkCommandBufferBeginInfo cbbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
            cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(cb, &cbbi);
            VkBufferCopy bc = { off, 0, size };
            vkCmdCopyBuffer(cb, vbuf, sbuf, 1, &bc);
            vkEndCommandBuffer(cb);
            VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cb;
            vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
            vkQueueWaitIdle(queue);

            void *mp = NULL;
            if (vkMapMemory(dev, smem, 0, size, 0, &mp) == VK_SUCCESS) {
                const uint8_t *q = (const uint8_t *)mp;
                uint8_t expect = (p == 0) ? 100 : 128;
                if (q[0] != expect || q[size - 1] != expect) {
                    printf("frame %d plane %d: %u/%u expect %u (w=%u h=%u)\n",
                           c.n, p, q[0], q[size - 1], expect, rf.planes[p].width, rf.planes[p].height);
                    bad++;
                }
                vkUnmapMemory(dev, smem);
            } else { printf("map staging failed\n"); bad++; }
        }
        printf("frame %d: planes=%d bad=%d\n", c.n, rf.nplanes, bad);
        if (bad) c.mismatches++;

        // done 时间线
        if (rf.doneHandle) {
            VkSemaphore dsem = get_sem(rf.doneHandle);
            if (dsem) {
                VkSemaphoreSignalInfo sig = { VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO };
                sig.semaphore = dsem;
                sig.value = rf.doneValue;
                VkResult sr = vkSignalSemaphore(dev, &sig);
                if (sr) printf("done signal rc=%d\n", sr);
            }
        }
        c.vsapi->freeFrame(c.f);
        c.frame++;
    }

    printf("M1(vk) done: frames=%d mismatches=%d\n", c.frame, c.mismatches);
    return c.mismatches ? 1 : 0;
}
