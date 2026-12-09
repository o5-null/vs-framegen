/*****
 * vk_sem_leak.c — 最小独立实验：判断「每帧 vkImportSemaphoreWin32HandleKHR」
 * 是否会让驱动每次漏一个内核对象。
 *
 * 用法: vk_sem_leak.exe [import|noimport] [iterations]
 *   import   : DuplicateHandle -> 建 timeline 信号量 -> import -> 销毁 -> CloseHandle
 *   noimport : DuplicateHandle -> 建 timeline 信号量 ->          销毁 -> CloseHandle（对照）
 * 每 200 次打印一次 GetProcessHandleCount。
 *****/
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#define LOG(...) do { printf(__VA_ARGS__); fflush(stdout); } while (0)

static VkInstance inst;
static VkDevice dev;
static PFN_vkGetSemaphoreWin32HandleKHR pGetWin32;
static PFN_vkImportSemaphoreWin32HandleKHR pImportWin32;

static int setup(void)
{
    VkApplicationInfo ai = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                             .apiVersion = VK_API_VERSION_1_2 };
    const char *iext[] = { "VK_KHR_external_semaphore_capabilities",
                           "VK_KHR_get_physical_device_properties2" };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                 .pApplicationInfo = &ai,
                                 .enabledExtensionCount = 2,
                                 .ppEnabledExtensionNames = iext };
    if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS) {
        LOG("vkCreateInstance failed\n");
        return -1;
    }
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(inst, &n, NULL);
    VkPhysicalDevice *pds = calloc(n, sizeof(*pds));
    vkEnumeratePhysicalDevices(inst, &n, pds);
    VkPhysicalDevice pd = pds[0];
    free(pds);

    uint32_t nqf = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nqf, NULL);
    VkQueueFamilyProperties *qf = calloc(nqf, sizeof(*qf));
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nqf, qf);
    uint32_t fam = 0;
    for (uint32_t i = 0; i < nqf; i++)
        if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { fam = i; break; }
    free(qf);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                    .queueFamilyIndex = fam, .queueCount = 1,
                                    .pQueuePriorities = &prio };
    VkPhysicalDeviceTimelineSemaphoreFeatures tsf = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
        .timelineSemaphore = VK_TRUE };
    const char *dext = "VK_KHR_external_semaphore_win32";
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                               .pNext = &tsf,
                               .queueCreateInfoCount = 1,
                               .pQueueCreateInfos = &qci,
                               .enabledExtensionCount = 1,
                               .ppEnabledExtensionNames = &dext };
    if (vkCreateDevice(pd, &dci, NULL, &dev) != VK_SUCCESS) {
        LOG("vkCreateDevice failed (no external_semaphore_win32?)\n");
        return -1;
    }
    pGetWin32 = (void *)vkGetDeviceProcAddr(dev, "vkGetSemaphoreWin32HandleKHR");
    pImportWin32 = (void *)vkGetDeviceProcAddr(dev, "vkImportSemaphoreWin32HandleKHR");
    if (!pGetWin32 || !pImportWin32) {
        LOG("win32 semaphore procs missing\n");
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    int do_import = !(argc > 1 && !strcmp(argv[1], "noimport"));
    int iters = argc > 2 ? atoi(argv[2]) : 2000;
    if (setup())
        return 1;

    VkSemaphoreTypeCreateInfo tci = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE };
    VkExportSemaphoreCreateInfo exp = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .pNext = &tci,
        .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT };
    // 生产者必须声明可导出，否则 vkGetSemaphoreWin32HandleKHR 会失败
    VkSemaphoreCreateInfo sci_exp = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                                      .pNext = &exp };
    VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                                  .pNext = &tci };
    VkSemaphore producer;
    if (vkCreateSemaphore(dev, &sci_exp, NULL, &producer) != VK_SUCCESS) {
        LOG("create producer failed\n");
        return 1;
    }
    VkSemaphoreGetWin32HandleInfoKHR gi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR,
        .semaphore = producer,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT };
    HANDLE base = NULL;
    if (pGetWin32(dev, &gi, &base) != VK_SUCCESS || !base) {
        LOG("export handle failed\n");
        return 1;
    }
    DWORD h0 = 0;
    GetProcessHandleCount(GetCurrentProcess(), &h0);
    LOG("mode=%s iters=%d start_handles=%lu\n", do_import ? "import" : "noimport",
        iters, (unsigned long)h0);

    int failures = 0;
    for (int i = 1; i <= iters; i++) {
        HANDLE dup = NULL;
        if (!DuplicateHandle(GetCurrentProcess(), base, GetCurrentProcess(), &dup,
                             0, FALSE, DUPLICATE_SAME_ACCESS)) {
            LOG("DuplicateHandle failed %lu\n", GetLastError());
            return 1;
        }
        VkSemaphore cons;
        if (vkCreateSemaphore(dev, &sci, NULL, &cons) != VK_SUCCESS) {
            CloseHandle(dup);
            LOG("create consumer failed\n");
            return 1;
        }
        if (do_import) {
            VkImportSemaphoreWin32HandleInfoKHR ii = {
                .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR,
                .semaphore = cons,
                .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT,
                .handle = dup };
            if (pImportWin32(dev, &ii) != VK_SUCCESS)
                failures++;
        }
        vkDestroySemaphore(dev, cons, NULL);
        CloseHandle(dup);
        if (i % 200 == 0) {
            DWORD h = 0;
            GetProcessHandleCount(GetCurrentProcess(), &h);
            LOG("  iter=%4d handles=%lu delta=%ld\n", i, (unsigned long)h,
                (long)h - (long)h0);
        }
    }
    vkDestroySemaphore(dev, producer, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    LOG("done failures=%d\n", failures);
    return 0;
}
