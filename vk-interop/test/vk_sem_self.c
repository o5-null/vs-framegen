// 自测：同设备导出/导入 timeline 信号量（排除 VS 句柄因素）
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_win32.h>

int main(void)
{
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    ai.apiVersion = VK_API_VERSION_1_3;
    const char *iext[] = { VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME,
                           VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
                           VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = 3;
    ici.ppEnabledExtensionNames = iext;
    VkInstance inst;
    printf("create instance rc=%d\n", vkCreateInstance(&ici, NULL, &inst));

    uint32_t n = 0;
    vkEnumeratePhysicalDevices(inst, &n, NULL);
    VkPhysicalDevice *pds = (VkPhysicalDevice *)malloc(n * sizeof *pds);
    vkEnumeratePhysicalDevices(inst, &n, pds);
    VkPhysicalDevice pdev = pds[0];

    float prio = 1.0f;
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pdev, &qn, NULL);
    VkQueueFamilyProperties *qp = (VkQueueFamilyProperties *)malloc(qn * sizeof *qp);
    vkGetPhysicalDeviceQueueFamilyProperties(pdev, &qn, qp);
    uint32_t qfam = 0;
    printf("queue families=%u flags0=0x%x\n", qn, qp[0].queueFlags);

    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueFamilyIndex = qfam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkPhysicalDeviceTimelineSemaphoreFeatures tsf = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES };
    tsf.timelineSemaphore = VK_TRUE;
    VkPhysicalDeviceVulkan12Features v12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    v12.pNext = &tsf;
    v12.timelineSemaphore = VK_TRUE;
    const char *dext[] = { VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.pNext = &v12;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 2;
    dci.ppEnabledExtensionNames = dext;
    VkDevice dev;
    printf("create device rc=%d\n", vkCreateDevice(pdev, &dci, NULL, &dev));

    VkExportSemaphoreCreateInfo esc = { VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO };
    esc.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkSemaphoreTypeCreateInfo stci = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
    stci.pNext = &esc;
    stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    sci.pNext = &stci;
    VkSemaphore semA;
    printf("create sem A rc=%d\n", vkCreateSemaphore(dev, &sci, NULL, &semA));

    PFN_vkGetSemaphoreWin32HandleKHR pGet = (PFN_vkGetSemaphoreWin32HandleKHR)vkGetDeviceProcAddr(dev, "vkGetSemaphoreWin32HandleKHR");
    PFN_vkImportSemaphoreWin32HandleKHR pImp = (PFN_vkImportSemaphoreWin32HandleKHR)vkGetDeviceProcAddr(dev, "vkImportSemaphoreWin32HandleKHR");
    printf("procs get=%p imp=%p\n", (void *)pGet, (void *)pImp);

    VkSemaphoreGetWin32HandleInfoKHR ghi = { VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR };
    ghi.semaphore = semA;
    ghi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    HANDLE h = NULL;
    printf("get handle rc=%d handle=%p\n", pGet(dev, &ghi, &h), (void *)h);

    VkExportSemaphoreCreateInfo esc2 = { VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO };
    esc2.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkSemaphoreTypeCreateInfo stci2 = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
    stci2.pNext = &esc2;
    stci2.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo sci2 = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    sci2.pNext = &stci2;
    VkSemaphore semB;
    printf("create sem B rc=%d\n", vkCreateSemaphore(dev, &sci2, NULL, &semB));
    VkImportSemaphoreWin32HandleInfoKHR ish = { VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR };
    ish.semaphore = semB;
    ish.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    ish.handle = h;
    printf("import rc=%d\n", pImp(dev, &ish));
    printf("done\n");
    return 0;
}
