/* 验证 VS 的 Vulkan OPAQUE_WIN32 句柄能否被 D3D12 当共享堆打开。
 * 先跑 self 模式（D3D12 自己建共享堆并打开）证明代码路径正确，再跑 vs 模式测 VS 句柄。
 * 用法: vs_d3d12_probe.exe self|vs */
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include <d3d12.h>
#include <cuda.h>

#define VS_USE_LATEST_API
#include "VapourSynth4.h"
#include "VSVulkan4.h"

#define PKG "C:\\msys64\\clang64\\lib\\python3.14\\site-packages\\vapoursynth\\"

typedef const VSAPI *(VS_CC *GetVSAPIFn)(int);

static void hx(HRESULT hr) { printf("hr=0x%08lX\n", (unsigned long)hr); }

/* 在给定堆的 offset 处放一个 buffer 资源，返回是否可用作 UAV */
static void placed_buffers(ID3D12Device *dev, ID3D12Heap *heap, UINT64 off, UINT64 size) {
    D3D12_RESOURCE_DESC rd;
    memset(&rd, 0, sizeof rd);
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = D3D12_RESOURCE_FLAG_NONE;

    ID3D12Resource *plain = NULL;
    HRESULT hr = dev->CreatePlacedResource(heap, off, &rd, D3D12_RESOURCE_STATE_COMMON,
                                           NULL, __uuidof(ID3D12Resource), (void **)&plain);
    printf("  placed buffer (plain) "); hx(hr);
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource *uav = NULL;
    hr = dev->CreatePlacedResource(heap, off, &rd, D3D12_RESOURCE_STATE_COMMON,
                                   NULL, __uuidof(ID3D12Resource), (void **)&uav);
    printf("  placed buffer (UAV)   "); hx(hr);
    if (uav) { printf("  UAV GPUVA=0x%llx\n", (unsigned long long)uav->GetGPUVirtualAddress()); uav->Release(); }
    if (plain) plain->Release();
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int self = argc > 1 && strcmp(argv[1], "self") == 0;
    printf("mode=%s\n", self ? "self" : "vs");

    ID3D12Device *dev = NULL;
    HRESULT hr = D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&dev);
    printf("D3D12CreateDevice "); hx(hr);
    if (FAILED(hr)) return 1;

    if (argc > 1 && strcmp(argv[1], "caps") == 0) {
        /* 查 Vulkan 设备对 D3D12 heap 句柄类型的支持（决定 VS 能否改成导出 D3D12_HEAP） */
        HMODULE hVS = LoadLibraryA(PKG "libvapoursynth.dll");
        const VSAPI *vsapi = ((GetVSAPIFn)GetProcAddress(hVS, "getVapourSynthAPI"))(VAPOURSYNTH_API_VERSION);
        const VSVULKANAPI *vk = vsapi->getVulkanAPI();
        VSCore *core = vsapi->createCore(0);
        char err[1024] = {0};
        VSVulkanCoreHandles h;
        memset(&h, 0, sizeof h);
        if (vk->getVulkanHandles(core, &h, err, sizeof err)) { printf("getVulkanHandles failed: %s\n", err); return 1; }
        printf("instance=%p phys=%p queueFamily=%d\n", (void *)h.instance, (void *)h.physicalDevice, h.computeQueueFamily);
        PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)h.getInstanceProcAddr;
        PFN_vkGetPhysicalDeviceExternalBufferProperties q =
            (PFN_vkGetPhysicalDeviceExternalBufferProperties)gipa(h.instance, "vkGetPhysicalDeviceExternalBufferProperties");
        if (!q) { printf("no vkGetPhysicalDeviceExternalBufferProperties\n"); return 1; }
        VkPhysicalDeviceExternalBufferInfo bi;
        memset(&bi, 0, sizeof bi);
        bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        VkExternalBufferProperties bp;
        memset(&bp, 0, sizeof bp);
        q(h.physicalDevice, &bi, &bp);
        printf("handleType=OPAQUE_WIN32: compatibleHandleTypes=0x%x externalMemoryFeatures=0x%x\n",
               bp.externalMemoryProperties.compatibleHandleTypes,
               bp.externalMemoryProperties.externalMemoryFeatures);
        bi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_HEAP_BIT;
        memset(&bp, 0, sizeof bp);
        q(h.physicalDevice, &bi, &bp);
        printf("handleType=D3D12_HEAP(0x8): compatibleHandleTypes=0x%x externalMemoryFeatures=0x%x exportFromImported=0x%x\n",
               bp.externalMemoryProperties.compatibleHandleTypes,
               bp.externalMemoryProperties.externalMemoryFeatures,
               bp.externalMemoryProperties.exportFromImportedHandleTypes);
        return 0;
    }

    if (self) {
        /* 用 committed buffer 的 CreateSharedHandle 验证调用约定（堆共享在部分驱动/头文件组合下会 E_INVALIDARG） */
        D3D12_HEAP_PROPERTIES hp;
        memset(&hp, 0, sizeof hp);
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1;
        hp.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC bd;
        memset(&bd, 0, sizeof bd);
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 1 << 16;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource *buf = NULL;
        hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &bd,
                                          D3D12_RESOURCE_STATE_COMMON, NULL,
                                          __uuidof(ID3D12Resource), (void **)&buf);
        printf("CreateCommittedResource "); hx(hr);
        if (FAILED(hr)) return 1;
        HANDLE h = NULL;
        SECURITY_ATTRIBUTES sa;
        memset(&sa, 0, sizeof sa);
        sa.nLength = sizeof sa;
        sa.bInheritHandle = FALSE;
        hr = dev->CreateSharedHandle(buf, &sa, GENERIC_ALL, NULL, &h);
        printf("CreateSharedHandle(resource) "); hx(hr);
        if (FAILED(hr)) return 1;
        ID3D12Resource *buf2 = NULL;
        hr = dev->OpenSharedHandle(h, __uuidof(ID3D12Resource), (void **)&buf2);
        printf("OpenSharedHandle(self resource) "); hx(hr);
        if (buf2) { printf("  reopened GPUVA=0x%llx\n", (unsigned long long)buf2->GetGPUVirtualAddress()); buf2->Release(); }
        CloseHandle(h);
        buf->Release();
    } else {
        /* VS 侧导出 */
        HMODULE hVS = LoadLibraryA(PKG "libvapoursynth.dll");
        if (!hVS) { printf("LoadLibrary VS failed: %lu\n", GetLastError()); return 1; }
        const VSAPI *vsapi = ((GetVSAPIFn)GetProcAddress(hVS, "getVapourSynthAPI"))(VAPOURSYNTH_API_VERSION);
        const VSVULKANAPI *vk = vsapi->getVulkanAPI();
        VSCore *core = vsapi->createCore(0);
        char err[1024] = {0};
        VSVulkanCoreInfo ci;
        memset(&ci, 0, sizeof ci);
        vk->getVulkanCoreInfo(core, &ci, err, sizeof err);
        printf("VS device=%s exportHandleType=0x%x luidValid=%d\n",
               ci.deviceName, ci.exportHandleType, ci.deviceLUIDValid);

        VSVideoFormat fmt;
        vsapi->getVideoFormatByID(&fmt, pfYUV420P8, core);
        const VSFrame *f = vk->newGPUVideoFrame(&fmt, 1920, 1080, NULL, core);
        VSVulkanExportedMemory ex;
        memset(&ex, 0, sizeof ex);
        if (vk->exportGPUPlane(f, 0, &ex, err, sizeof err)) { printf("export failed: %s\n", err); return 1; }
        printf("export handleType=0x%x off=%llu size=%llu memSize=%llu\n",
               ex.handleType, (unsigned long long)ex.offset,
               (unsigned long long)ex.size, (unsigned long long)ex.memorySize);

        if (argc > 1 && strcmp(argv[1], "vsres") == 0) {
            ID3D12Resource *rr = NULL;
            hr = dev->OpenSharedHandle((HANDLE)ex.handle, __uuidof(ID3D12Resource), (void **)&rr);
            printf("OpenSharedHandle(VS vulkan handle as RESOURCE) hr=0x%08lX res=%p\n",
                   (unsigned long)hr, (void *)rr);
            if (rr) { printf("  GPUVA=0x%llx\n", (unsigned long long)rr->GetGPUVirtualAddress()); rr->Release(); }
            CloseHandle((HANDLE)ex.handle);
            vsapi->freeFrame(f);
            vsapi->freeCore(core);
            dev->Release();
            return 0;
        }
        ID3D12Heap *heap = NULL;
        hr = dev->OpenSharedHandle((HANDLE)ex.handle, __uuidof(ID3D12Heap), (void **)&heap);
        printf("OpenSharedHandle(VS vulkan handle as heap) "); hx(hr);
        if (SUCCEEDED(hr) && heap) {
            D3D12_HEAP_DESC d = heap->GetDesc();
            printf("  heap size=%llu flags=0x%x\n", (unsigned long long)d.SizeInBytes, d.Flags);
            placed_buffers(dev, heap, ex.offset, ex.size);
            heap->Release();
        }
        CloseHandle((HANDLE)ex.handle);
        vsapi->freeFrame(f);
        vsapi->freeCore(core);
    }
    dev->Release();
    return 0;
}
