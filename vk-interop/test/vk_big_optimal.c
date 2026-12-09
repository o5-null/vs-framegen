/* 原型：CUDA 直接写入「可导出的 Vulkan 图像」（零主机搬运）
 * 1) 建 VkImage（R8 单平面）+ 可导出内存（OPAQUE_WIN32）
 * 2) 把该内存导入 CUDA，映射成 CUarray
 * 3) CUDA 侧 cuMemcpy2D 写入图案，CUDA 时间线信号量 signal
 * 4) Vulkan 侧 vkWaitSemaphores 等待后读回校验
 * 目的是验证 nvdec(CUarray) → VkImage 的 GPU→GPU 路径可行。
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

static VkInstance inst; static VkDevice dev; static VkPhysicalDevice pdev;
static VkQueue queue; static uint32_t qfam;
static PFN_vkGetMemoryWin32HandleKHR pGetMemHandle;
static PFN_vkGetSemaphoreWin32HandleKHR pGetSemHandle;

/* CUDA 函数指针（cuda.h 里 cuXxx 多为宏别名，这里统一按符号名取） */
typedef CUresult (CUDAAPI *fn_int)(unsigned);
typedef CUresult (CUDAAPI *fn_devget)(CUdevice*, int);
typedef CUresult (CUDAAPI *fn_primctx)(CUcontext*, CUdevice);
typedef CUresult (CUDAAPI *fn_ctxset)(CUcontext);
typedef CUresult (CUDAAPI *fn_impmem)(CUexternalMemory*, const CUDA_EXTERNAL_MEMORY_HANDLE_DESC*);
typedef CUresult (CUDAAPI *fn_mapmip)(CUmipmappedArray*, CUexternalMemory, const CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC*);
typedef CUresult (CUDAAPI *fn_getlevel)(CUarray*, CUmipmappedArray, unsigned);
typedef CUresult (CUDAAPI *fn_arrcreate)(CUarray*, const CUDA_ARRAY_DESCRIPTOR*);
typedef CUresult (CUDAAPI *fn_cpy2d)(const CUDA_MEMCPY2D*);
typedef CUresult (CUDAAPI *fn_impsem)(CUexternalSemaphore*, const CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC*);
typedef CUresult (CUDAAPI *fn_sigsem)(const CUexternalSemaphore*, const CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS*, unsigned, CUstream);
typedef CUresult (CUDAAPI *fn_errstr)(CUresult, const char**);

static fn_int pInit; static fn_devget pDevGet; static fn_primctx pPrimCtx;
static fn_ctxset pCtxSet; static fn_impmem pImpMem; static fn_mapmip pMapMip;
static fn_getlevel pGetLevel; static fn_arrcreate pArrCreate; static fn_cpy2d pCpy2D;
static fn_impsem pImpSem; static fn_sigsem pSigSem; static fn_errstr pErrStr;

#define CK(x) do { VkResult _r=(x); if(_r){printf("VK FAIL %s rc=%d (line %d)\n",#x,_r,__LINE__);return 1;} } while(0)
#define CC(x) do { CUresult _r=(x); if(_r){const char*_s=0;if(pErrStr)pErrStr(_r,&_s);printf("CU FAIL %s rc=%d %s\n",#x,_r,_s?_s:"");return 1;} } while(0)

static uint32_t mem_type_for(VkMemoryRequirements mr, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pdev,&mp);
    for (uint32_t i=0;i<mp.memoryTypeCount;i++)
        if ((mr.memoryTypeBits&(1u<<i)) && (mp.memoryTypes[i].propertyFlags&want)==want) return i;
    return UINT32_MAX;
}

int main(void) {
    setvbuf(stdout,NULL,_IONBF,0);

    /* ---------- Vulkan ---------- */
    VkApplicationInfo ai={VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.apiVersion=VK_API_VERSION_1_3;
    const char *iext[]={VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
                        VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME};
    VkInstanceCreateInfo ici={VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo=&ai; ici.enabledExtensionCount=2; ici.ppEnabledExtensionNames=iext;
    CK(vkCreateInstance(&ici,NULL,&inst));
    uint32_t n=0; vkEnumeratePhysicalDevices(inst,&n,NULL);
    VkPhysicalDevice *pds=(VkPhysicalDevice*)malloc(n*sizeof *pds);
    vkEnumeratePhysicalDevices(inst,&n,pds);
    pdev=pds[0]; free(pds);
    VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(pdev,&props);
    printf("device: %s\n", props.deviceName);

    uint32_t qn=0; vkGetPhysicalDeviceQueueFamilyProperties(pdev,&qn,NULL);
    VkQueueFamilyProperties *qp=(VkQueueFamilyProperties*)malloc(qn*sizeof *qp);
    vkGetPhysicalDeviceQueueFamilyProperties(pdev,&qn,qp);
    for (uint32_t i=0;i<qn;i++) if (qp[i].queueFlags&VK_QUEUE_COMPUTE_BIT){qfam=i;break;}
    free(qp);
    float prio=1.f;
    VkDeviceQueueCreateInfo qci={VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex=qfam; qci.queueCount=1; qci.pQueuePriorities=&prio;
    const char *dext[]={VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
                        VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME};
    VkPhysicalDeviceVulkan12Features v12={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    v12.timelineSemaphore=VK_TRUE;
    VkDeviceCreateInfo dci={VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext=&v12; dci.queueCreateInfoCount=1; dci.pQueueCreateInfos=&qci;
    dci.enabledExtensionCount=2; dci.ppEnabledExtensionNames=dext;
    CK(vkCreateDevice(pdev,&dci,NULL,&dev));
    vkGetDeviceQueue(dev,qfam,0,&queue);
    pGetMemHandle=(PFN_vkGetMemoryWin32HandleKHR)vkGetDeviceProcAddr(dev,"vkGetMemoryWin32HandleKHR");
    pGetSemHandle=(PFN_vkGetSemaphoreWin32HandleKHR)vkGetDeviceProcAddr(dev,"vkGetSemaphoreWin32HandleKHR");

    /* ---------- 可导出 VkImage ---------- */
    VkExternalMemoryImageCreateInfo emi={VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    emi.handleTypes=VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkImageCreateInfo imci={VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imci.pNext=&emi; imci.imageType=VK_IMAGE_TYPE_2D;
    imci.format=VK_FORMAT_R8_UNORM;
    imci.extent=(VkExtent3D){W,H,1};
    imci.mipLevels=1; imci.arrayLayers=1; imci.samples=VK_SAMPLE_COUNT_1_BIT;
    imci.tiling=VK_IMAGE_TILING_OPTIMAL;
    imci.usage=VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT;
    imci.initialLayout=VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage img; CK(vkCreateImage(dev,&imci,NULL,&img));
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(dev,img,&mr);
    VkExportMemoryAllocateInfo exa={VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
    exa.handleTypes=VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkMemoryDedicatedAllocateInfo ded={VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    ded.image=img; exa.pNext=&ded;
    VkMemoryAllocateInfo mai={VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.pNext=&exa; mai.allocationSize=mr.size;
    mai.memoryTypeIndex=mem_type_for(mr,0);
    VkDeviceMemory mem; CK(vkAllocateMemory(dev,&mai,NULL,&mem));
    CK(vkBindImageMemory(dev,img,mem,0));
    VkMemoryGetWin32HandleInfoKHR gi={VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR};
    gi.memory=mem; gi.handleType=VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    HANDLE vkH=NULL; CK(pGetMemHandle(dev,&gi,&vkH));
    printf("VkImage %dx%d mem=%llu bytes, export handle ok\n",W,H,(unsigned long long)mr.size);

    /* ---------- CUDA ---------- */
    HMODULE hcu=LoadLibraryA("nvcuda.dll");
    if(!hcu){printf("no nvcuda.dll\n");return 1;}
    pInit=(fn_int)GetProcAddress(hcu,"cuInit");
    pDevGet=(fn_devget)GetProcAddress(hcu,"cuDeviceGet");
    pPrimCtx=(fn_primctx)GetProcAddress(hcu,"cuDevicePrimaryCtxRetain");
    pCtxSet=(fn_ctxset)GetProcAddress(hcu,"cuCtxSetCurrent");
    pImpMem=(fn_impmem)GetProcAddress(hcu,"cuImportExternalMemory");
    pMapMip=(fn_mapmip)GetProcAddress(hcu,"cuExternalMemoryGetMappedMipmappedArray");
    pGetLevel=(fn_getlevel)GetProcAddress(hcu,"cuMipmappedArrayGetLevel");
    pArrCreate=(fn_arrcreate)GetProcAddress(hcu,"cuArrayCreate_v2");
    pCpy2D=(fn_cpy2d)GetProcAddress(hcu,"cuMemcpy2D_v2");
    pImpSem=(fn_impsem)GetProcAddress(hcu,"cuImportExternalSemaphore");
    pSigSem=(fn_sigsem)GetProcAddress(hcu,"cuSignalExternalSemaphoresAsync");
    pErrStr=(fn_errstr)GetProcAddress(hcu,"cuGetErrorString");
    if(!pInit||!pDevGet||!pPrimCtx||!pCtxSet||!pImpMem||!pMapMip||!pGetLevel||
       !pArrCreate||!pCpy2D||!pImpSem||!pSigSem){
        printf("missing cuda symbols\n"); return 1;
    }

    CC(pInit(0));
    CUdevice cudev; CC(pDevGet(&cudev,0));
    CUcontext ctx; CC(pPrimCtx(&ctx,cudev));
    CC(pCtxSet(ctx));

    CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd={0};
    hd.type=CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32;
    hd.handle.win32.handle=vkH;
    hd.size=mr.size;
    CUexternalMemory ext; CC(pImpMem(&ext,&hd));
    printf("cuImportExternalMemory ok\n");

    CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC mad={0};
    mad.offset=0;
    mad.arrayDesc=(CUDA_ARRAY3D_DESCRIPTOR){W,H,0,CU_AD_FORMAT_UNSIGNED_INT8,1,0};
    mad.numLevels=1;
    CUmipmappedArray mma; CC(pMapMip(&mma,ext,&mad));
    CUarray dstA; CC(pGetLevel(&dstA,mma,0));
    printf("mapped VkImage memory as CUarray %dx%d U8\n",W,H);

    CUarray srcA; CUDA_ARRAY_DESCRIPTOR ad={W,H,CU_AD_FORMAT_UNSIGNED_INT8,1};
    CC(pArrCreate(&srcA,&ad));
    uint8_t *host=(uint8_t*)malloc((size_t)W*H);
    for(int y=0;y<H;y++) for(int x=0;x<W;x++) host[y*W+x]=(uint8_t)((x*7+y*13)&0xff);
    CUDA_MEMCPY2D c2d={0};
    c2d.srcMemoryType=CU_MEMORYTYPE_HOST; c2d.srcHost=host; c2d.srcPitch=W;
    c2d.dstMemoryType=CU_MEMORYTYPE_ARRAY; c2d.dstArray=srcA;
    c2d.WidthInBytes=W; c2d.Height=H;
    CC(pCpy2D(&c2d));
    c2d.srcMemoryType=CU_MEMORYTYPE_ARRAY; c2d.srcArray=srcA; c2d.srcHost=NULL; c2d.srcPitch=0;
    c2d.dstMemoryType=CU_MEMORYTYPE_ARRAY; c2d.dstArray=dstA;
    CC(pCpy2D(&c2d));
    printf("cuMemcpy2D array->array done\n");

    /* ---------- Vulkan 读回 ---------- */
    VkBufferCreateInfo bci={VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size=(VkDeviceSize)W*H; bci.usage=VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer rbuf; CK(vkCreateBuffer(dev,&bci,NULL,&rbuf));
    VkMemoryRequirements rmr; vkGetBufferMemoryRequirements(dev,rbuf,&rmr);
    VkMemoryAllocateInfo rmai={VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    rmai.allocationSize=rmr.size;
    rmai.memoryTypeIndex=mem_type_for(rmr,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkDeviceMemory rmem; CK(vkAllocateMemory(dev,&rmai,NULL,&rmem));
    CK(vkBindBufferMemory(dev,rbuf,rmem,0));

    VkCommandPoolCreateInfo cpci={VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.queueFamilyIndex=qfam;
    VkCommandPool pool; CK(vkCreateCommandPool(dev,&cpci,NULL,&pool));
    VkCommandBufferAllocateInfo cbai={VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool=pool; cbai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbai.commandBufferCount=1;
    VkCommandBuffer cmd; CK(vkAllocateCommandBuffers(dev,&cbai,&cmd));
    VkCommandBufferBeginInfo cbi={VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CK(vkBeginCommandBuffer(cmd,&cbi));
    VkImageMemoryBarrier b={VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
    b.image=img; b.subresourceRange=(VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    b.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,NULL,0,NULL,1,&b);
    VkBufferImageCopy reg={0};
    reg.imageSubresource=(VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
    reg.imageExtent=(VkExtent3D){W,H,1};
    vkCmdCopyImageToBuffer(cmd,img,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,rbuf,1,&reg);
    CK(vkEndCommandBuffer(cmd));
    VkSubmitInfo si={VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount=1; si.pCommandBuffers=&cmd;
    CK(vkQueueSubmit(queue,1,&si,VK_NULL_HANDLE));
    CK(vkQueueWaitIdle(queue));

    void *mapped; CK(vkMapMemory(dev,rmem,0,VK_WHOLE_SIZE,0,&mapped));
    int bad=0;
    for(int y=0;y<H;y++) for(int x=0;x<W;x++)
        if(((uint8_t*)mapped)[y*W+x]!=host[y*W+x]) bad++;
    printf("readback compare: %s (mismatch=%d/%d)\n", bad?"DIFF":"MATCH", bad, W*H);

    /* ---------- 时间线信号量跨 API ---------- */
    VkSemaphoreTypeCreateInfo stci={VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    stci.semaphoreType=VK_SEMAPHORE_TYPE_TIMELINE; stci.initialValue=0;
    VkExportSemaphoreCreateInfo esci={VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO};
    esci.handleTypes=VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    esci.pNext=&stci;
    VkSemaphoreCreateInfo sci={VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    sci.pNext=&esci;
    VkSemaphore sem; CK(vkCreateSemaphore(dev,&sci,NULL,&sem));
    VkSemaphoreGetWin32HandleInfoKHR gs={VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR};
    gs.semaphore=sem; gs.handleType=VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    HANDLE semH=NULL; CK(pGetSemHandle(dev,&gs,&semH));

    CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC hsd={0};
    hsd.type=CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_WIN32;
    hsd.handle.win32.handle=semH;
    CUexternalSemaphore csem; CC(pImpSem(&csem,&hsd));
    CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS sp={0};
    sp.params.fence.value=1;
    CC(pSigSem(&csem,&sp,1,0));
    VkSemaphoreWaitInfo wi={VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    uint64_t want=1;
    wi.semaphoreCount=1; wi.pSemaphores=&sem; wi.pValues=&want;
    VkResult wr=vkWaitSemaphores(dev,&wi,2000000000ull);
    printf("vkWaitSemaphores(value=1) rc=%d %s\n",wr,wr==VK_SUCCESS?"SIGNAL OK":"FAIL");
    return (bad||wr) ? 1 : 0;
}
