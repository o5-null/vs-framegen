/*
 * vs_import_test.c — prove VSVULKANAPI::newGPUImportedFrame really consumes foreign memory.
 *
 * Creates a Vulkan device in this process, allocates an exportable linear buffer, fills it with
 * a pattern, signals a timeline semaphore, then hands the handles to a VapourSynth core. The
 * core wraps them as a GPU resident frame; a CPU sink filter forces the core to insert its own
 * GPUDownload, and the downloaded bytes are compared with the pattern. If they match, an
 * imported plane really was read on the GPU and came back through the core unchanged.
 *
 * Build (MSYS2 clang64):
 *   clang -O1 -o vs_import_test.exe vs_import_test.c -lvulkan-1 -L/clang64/lib -lvapoursynth
 * Run with libvapoursynth.dll on PATH.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <windows.h>

#include "VapourSynth4.h"
#include "VSVulkan4.h"

#define W 640
#define H 360
#define FAIL(...) do { fprintf(stderr, "FAIL: " __VA_ARGS__); fprintf(stderr, "\n"); return 1; } while (0)
#define VKCHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "vk error %d at %s:%d\n", r_, __FILE__, __LINE__); return 1; } } while (0)

static VkInstance inst;
static VkPhysicalDevice phys;
static VkDevice dev;
static uint32_t queueFamily;
static VkQueue queue;

static void VS_CC log_fn(int type, const char *msg, void *ud) {
    (void)type; (void)ud;
    fprintf(stderr, "[vs] %s\n", msg);
}

static int vk_setup(void) {
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app.apiVersion = VK_API_VERSION_1_3;
    const char *instExt[] = { VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
                              VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = instExt;
    VKCHECK(vkCreateInstance(&ici, NULL, &inst));

    uint32_t n = 0;
    vkEnumeratePhysicalDevices(inst, &n, NULL);
    if (!n) FAIL("no Vulkan device");
    VkPhysicalDevice *devs = calloc(n, sizeof(*devs));
    vkEnumeratePhysicalDevices(inst, &n, devs);
    phys = devs[0];
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devs[i], &p);
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) { phys = devs[i]; break; }
    }
    free(devs);

    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &qn, NULL);
    VkQueueFamilyProperties *qs = calloc(qn, sizeof(*qs));
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &qn, qs);
    queueFamily = UINT32_MAX;
    for (uint32_t i = 0; i < qn; i++)
        if (qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { queueFamily = i; break; }
    free(qs);
    if (queueFamily == UINT32_MAX) FAIL("no compute queue");

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueFamilyIndex = queueFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    const char *devExt[] = { VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
                             VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
                             VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME,
                             VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME };
    VkPhysicalDeviceTimelineSemaphoreFeatures tl = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES };
    tl.timelineSemaphore = VK_TRUE;
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.pNext = &tl;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 4;
    dci.ppEnabledExtensionNames = devExt;
    VKCHECK(vkCreateDevice(phys, &dci, NULL, &dev));
    vkGetDeviceQueue(dev, queueFamily, 0, &queue);
    printf("probe: devimport=%p devexport=%p instimport=%p loaderimport=%p\n",
        (void *)vkGetDeviceProcAddr(dev, "vkImportMemoryWin32HandleKHR"),
        (void *)vkGetDeviceProcAddr(dev, "vkGetMemoryWin32HandleKHR"),
        (void *)vkGetInstanceProcAddr(inst, "vkImportMemoryWin32HandleKHR"),
        (void *)GetProcAddress(GetModuleHandleA("vulkan-1.dll"), "vkImportMemoryWin32HandleKHR"));
    const char *names[] = { "vkImportMemoryWin32HandleKHR", "vkImportSemaphoreWin32HandleKHR",
        "vkGetSemaphoreWin32HandleKHR", "vkGetFenceWin32HandleKHR", "vkGetMemoryFdKHR" };
    for (int i = 0; i < 5; i++)
        printf("probe: %s = %p\n", names[i], (void *)vkGetDeviceProcAddr(dev, names[i]));
    char vkpath[MAX_PATH] = { 0 };
    GetModuleFileNameA(GetModuleHandleA("vulkan-1.dll"), vkpath, MAX_PATH);
    printf("probe: loader=%s importViaLoader=%p exportViaLoader=%p\n", vkpath,
        (void *)GetProcAddress(GetModuleHandleA("vulkan-1.dll"), "vkImportMemoryWin32HandleKHR"),
        (void *)GetProcAddress(GetModuleHandleA("vulkan-1.dll"), "vkGetMemoryWin32HandleKHR"));
    return 0;
}

typedef struct Src {
    const VSFrame *frame;
} Src;

static const VSFrame *VS_CC src_get(int n, int reason, void *inst_, void **frameData,
    VSFrameContext *frameCtx, VSCore *core, const VSAPI *vsapi) {
    Src *s = inst_;
    (void)n; (void)reason; (void)frameData; (void)frameCtx; (void)core; (void)vsapi;
    return s->frame;
}
static void VS_CC src_free(void *inst_, VSCore *core, const VSAPI *vsapi) { (void)inst_; (void)core; (void)vsapi; }

typedef struct Sink {
    VSNode *node;
    int w, h;
    int ok;
} Sink;

static const VSFrame *VS_CC sink_get(int n, int reason, void *inst_, void **frameData,
    VSFrameContext *frameCtx, VSCore *core, const VSAPI *vsapi) {
    Sink *s = inst_;
    (void)frameData;
    if (reason == arInitial) {
        vsapi->requestFrameFilter(n, s->node, frameCtx);
        return NULL;
    }
    if (reason != arAllFramesReady)
        return NULL;
    const VSFrame *src = vsapi->getFrameFilter(n, s->node, frameCtx);
    const VSVideoFormat *fmt = vsapi->getVideoFrameFormat(src);
    VSFrame *dst = vsapi->newVideoFrame(fmt, s->w, s->h, src, core);
    for (int p = 0; p < fmt->numPlanes; p++) {
        int pw = p ? s->w >> fmt->subSamplingW : s->w;
        int ph = p ? s->h >> fmt->subSamplingH : s->h;
        const uint8_t *in = vsapi->getReadPtr(src, p);
        uint8_t *out = vsapi->getWritePtr(dst, p);
        ptrdiff_t inStride = vsapi->getStride(src, p);
        ptrdiff_t outStride = vsapi->getStride(dst, p);
        if (!in) { fprintf(stderr, "sink: plane %d has no CPU pointer\n", p); s->ok = 0; }
        for (int y = 0; y < ph; y++)
            memcpy(out + y * outStride, in + y * inStride, (size_t)pw * fmt->bytesPerSample);
    }
    vsapi->freeFrame(src);
    return dst;
}
static void VS_CC sink_free(void *inst_, VSCore *core, const VSAPI *vsapi) { (void)inst_; (void)core; (void)vsapi; }

int main(void) {
    if (vk_setup())
        return 1;

    /* An exportable linear buffer holding the plane. */
    VkExternalMemoryBufferCreateInfo ext = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO };
    ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.pNext = &ext;
    bci.size = (VkDeviceSize)W * H;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer buf;
    VKCHECK(vkCreateBuffer(dev, &bci, NULL, &buf));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, buf, &req);

    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    uint32_t typeIdx = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((req.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            typeIdx = i;
            break;
        }
    if (typeIdx == UINT32_MAX) FAIL("no device local memory type");

    VkExportMemoryAllocateInfo exp = { VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO };
    exp.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.pNext = &exp;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = typeIdx;
    VkDeviceMemory mem;
    VKCHECK(vkAllocateMemory(dev, &mai, NULL, &mem));
    VKCHECK(vkBindBufferMemory(dev, buf, mem, 0));

    VkMemoryGetWin32HandleInfoKHR gh = { VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR };
    gh.memory = mem;
    gh.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    HANDLE memHandle = NULL;
    PFN_vkGetMemoryWin32HandleKHR getMemHandle =
        (PFN_vkGetMemoryWin32HandleKHR)vkGetDeviceProcAddr(dev, "vkGetMemoryWin32HandleKHR");
    if (!getMemHandle) FAIL("vkGetMemoryWin32HandleKHR missing");
    VKCHECK(getMemHandle(dev, &gh, &memHandle));

    /* Timeline semaphore the core will wait on before reading. */
    VkExportSemaphoreCreateInfo sexp = { VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO };
    sexp.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkSemaphoreTypeCreateInfo stype = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
    stype.pNext = &sexp;
    stype.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    stype.initialValue = 0;
    VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    sci.pNext = &stype;
    VkSemaphore sem;
    VKCHECK(vkCreateSemaphore(dev, &sci, NULL, &sem));
    VkSemaphoreGetWin32HandleInfoKHR sgh = { VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR };
    sgh.semaphore = sem;
    sgh.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    HANDLE semHandle = NULL;
    PFN_vkGetSemaphoreWin32HandleKHR getSemHandle =
        (PFN_vkGetSemaphoreWin32HandleKHR)vkGetDeviceProcAddr(dev, "vkGetSemaphoreWin32HandleKHR");
    if (!getSemHandle) FAIL("vkGetSemaphoreWin32HandleKHR missing");
    VKCHECK(getSemHandle(dev, &sgh, &semHandle));

    /* Fill the buffer through a host visible staging copy. */
    VkBufferCreateInfo stci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    stci.size = (VkDeviceSize)W * H;
    stci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    stci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer stage;
    VKCHECK(vkCreateBuffer(dev, &stci, NULL, &stage));
    VkMemoryRequirements sreq;
    vkGetBufferMemoryRequirements(dev, stage, &sreq);
    uint32_t hostType = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((sreq.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
                (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            hostType = i;
            break;
        }
    VkMemoryAllocateInfo smai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    smai.allocationSize = sreq.size;
    smai.memoryTypeIndex = hostType;
    VkDeviceMemory smem;
    VKCHECK(vkAllocateMemory(dev, &smai, NULL, &smem));
    VKCHECK(vkBindBufferMemory(dev, stage, smem, 0));
    void *mapped = NULL;
    VKCHECK(vkMapMemory(dev, smem, 0, VK_WHOLE_SIZE, 0, &mapped));
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            ((uint8_t *)mapped)[y * W + x] = (uint8_t)((x + y) & 0xff);
    vkUnmapMemory(dev, smem);

    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpci.queueFamilyIndex = queueFamily;
    VkCommandPool pool;
    VKCHECK(vkCreateCommandPool(dev, &cpci, NULL, &pool));
    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cb;
    VKCHECK(vkAllocateCommandBuffers(dev, &cbai, &cb));
    VkCommandBufferBeginInfo cbbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VKCHECK(vkBeginCommandBuffer(cb, &cbbi));
    VkBufferCopy region = { 0, 0, (VkDeviceSize)W * H };
    vkCmdCopyBuffer(cb, stage, buf, 1, &region);
    VKCHECK(vkEndCommandBuffer(cb));
    VkTimelineSemaphoreSubmitInfo tsi = { VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.pNext = &tsi;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &sem;
    tsi.signalSemaphoreValueCount = 1;
    tsi.pSignalSemaphoreValues = &(uint64_t){ 1 };
    VKCHECK(vkQueueSubmit(queue, 1, &si, NULL));

    /* ---- VapourSynth side ---- */
    /* Load the freshly built core by full path: an older libvapoursynth.dll sits in the MSYS2
       bin directory and would answer getVapourSynthAPI with its own, older API version. */
    HMODULE core_lib = LoadLibraryA(
        "C:\\msys64\\clang64\\lib\\python3.14\\site-packages\\vapoursynth\\libvapoursynth.dll");
    if (!core_lib) FAIL("load libvapoursynth.dll (error %lu)", GetLastError());
    typedef const VSAPI *(VS_CC *GetVSAPIFn)(int version);
    GetVSAPIFn get_api = (GetVSAPIFn)(void *)GetProcAddress(core_lib, "getVapourSynthAPI");
    if (!get_api) FAIL("no getVapourSynthAPI export");
    const VSAPI *vsapi = get_api(VAPOURSYNTH_API_VERSION);
    if (!vsapi) FAIL("no VSAPI (version %d)", VAPOURSYNTH_API_VERSION);
    const VSVULKANAPI *vkapi = vsapi->getVulkanAPI();
    if (!vkapi || !vkapi->newGPUImportedFrame) FAIL("core has no newGPUImportedFrame");

    VSCore *core = vsapi->createCore(0);
    if (!core) FAIL("createCore");

    vsapi->addLogHandler(log_fn, NULL, NULL, core);

    VSVideoFormat fmt;
    /* A single plane format keeps the import to one buffer; the plane is W*H bytes. */
    if (!vsapi->queryVideoFormat(&fmt, cfGray, stInteger, 8, 0, 0, core))
        FAIL("queryVideoFormat");

    /* The plane is W*H bytes laid out like a CPU plane: stride is the buffer's width. */
    VSVulkanImportedMemory im = { 0 };
    im.handle = (intptr_t)memHandle;
    im.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    im.allocationSize = req.size;
    im.offset = 0;
    im.size = (VkDeviceSize)W * H;
    im.stride = W;
    im.memoryTypeIndex = (int)typeIdx;
    im.readySemaphoreHandle = (intptr_t)semHandle;
    im.readySemaphoreHandleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    im.readyValue = 1;

    VSFrame *imported = vkapi->newGPUImportedFrame(&fmt, W, H, &im, 1, NULL, core);
    if (!imported) FAIL("newGPUImportedFrame returned null");

    VSVulkanPlaneInfo pinfo;
    if (vkapi->getGPUPlane(imported, 0, &pinfo)) FAIL("getGPUPlane says not GPU resident");
    printf("imported plane: buffer=%p size=%llu sem=%p value=%llu\n", (void *)pinfo.buffer,
        (unsigned long long)pinfo.bufferSize, (void *)pinfo.readySemaphore, (unsigned long long)pinfo.readyValue);

    VSVideoInfo vi = { 0 };
    vi.format = fmt;
    vi.width = W;
    vi.height = H;
    vi.numFrames = 1;
    vi.fpsNum = 25;
    vi.fpsDen = 1;

    Src src = { imported };
    /* ffGPUOutput marks the filter as returning GPU resident frames; the core refuses a GPU
       frame from a filter that did not say so. */
    VSNode *srcNode = vsapi->createVideoFilterEx2("ImportTestSrc", &vi, src_get, src_free, fmUnordered,
        ffGPUOutput, NULL, 0, &src, core);
    if (!srcNode) FAIL("createVideoFilter2 (source)");

    /* Auto insertion only happens for filters that declare a plugin signature, so the download
       is explicit here: invoke std.GPUDownload on the GPU node and read the CPU result. */
    VSPlugin *stdp = vsapi->getPluginByID("com.vapoursynth.std", core);
    if (!stdp) FAIL("no std plugin");
    VSMap *args = vsapi->createMap();
    vsapi->mapSetNode(args, "clip", srcNode, maReplace);
    VSMap *dl = vsapi->invoke(stdp, "GPUDownload", args);
    vsapi->freeMap(args);
    const char *dlerr = vsapi->mapGetError(dl);
    if (dlerr) FAIL("GPUDownload: %s", dlerr);
    VSNode *cpuNode = vsapi->mapGetNode(dl, "clip", 0, NULL);
    if (!cpuNode) FAIL("GPUDownload returned no clip");
    vsapi->freeMap(dl);

    Sink sink = { cpuNode, W, H, 1 };
    vi.numFrames = 1;
    VSFilterDependency dep = { cpuNode, rpGeneral };
    VSNode *sinkNode = vsapi->createVideoFilterEx2("ImportTestSink", &vi, sink_get, sink_free, fmUnordered,
        0, &dep, 1, &sink, core);
    if (!sinkNode) FAIL("createVideoFilter2 (sink)");

    char err[512] = { 0 };
    const VSFrame *out = vsapi->getFrame(0, sinkNode, err, sizeof(err));
    if (!out) FAIL("getFrame: %s", err);

    int bad = 0;
    for (int p = 0; p < fmt.numPlanes; p++) {
        int pw = p ? W >> fmt.subSamplingW : W;
        int ph = p ? H >> fmt.subSamplingH : H;
        const uint8_t *row = vsapi->getReadPtr(out, p);
        ptrdiff_t stride = vsapi->getStride(out, p);
        for (int y = 0; y < ph; y++) {
            for (int x = 0; x < pw; x++) {
                uint8_t want = p == 0 ? (uint8_t)((x + y) & 0xff) : 128;
                if (row[y * stride + x] != want) {
                    if (bad < 5)
                        printf("mismatch p%d y%d x%d got=%d want=%d\n", p, y, x, row[y * stride + x], want);
                    bad++;
                }
            }
        }
    }
    printf("byte mismatches: %d of %d\n", bad, W * H);
    vsapi->freeFrame(out);
    vsapi->freeNode(sinkNode);
    vsapi->freeFrame(imported);
    vsapi->freeCore(core);

    printf(bad ? "RESULT: FAIL\n" : "RESULT: PASS\n");
    return bad ? 1 : 0;
}
