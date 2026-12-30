// VapourSynth R82 GPU 驻留试点插件。
//
// 事件：vsgpucopy.Copy 逐平面零拷贝复制；ToRGB 把 GPU 上的 YUV 帧转成平面 RGB（gbrp）；
// FromRGB 反向转回 YUV。三者都在 GPU 上完成，帧始终是 GPU 驻留帧（ffGPUOutput），
// 不经过 CPU 回读。
//
// Scene 是本轮新增的“切镜”GPU 驻留检测：拿相邻两帧的亮度平面跑 scene_measure
// 内核，主机只回读 88 字节的测量块，然后把 _SceneChangeNext 写进一帧
// 共享原帧平面的新帧，像素始终在显存里。它的口径与原来的插件内建检测完全一致，供 k7
// 在调用帧生成插件之前使用，插件此后只读 props（重复帧改由 k7 的节奏检测处理）。
//
// CUDA 绑定、导入缓存与 cubin 加载在 vsgpu_cu.{h,cpp}，算子在 yuv_kernels.cu。
#include <windows.h>
#include <cuda.h>
#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include "VapourSynth4.h"
#include "VSConstants4.h"
#include "VSHelper4.h"
#include "VSVulkan4.h"
#include "gpu/vsgpu_cu.h"
#include "vsgpu_detect.h"
#include "engines/vfg/vfg_session.h"
#include "common/vfg_measure.h"
#include "common/yuv.h"
#include "common/fg_log.h"

namespace {

#define PKG_NS "vsgpucopy"

enum class Mode { Copy, ToRgb, FromRgb, Interp, Scene, Cadence, Detect };

// 一个平面的导入结果：基址 + 本平面在导出块里的偏移与行跨度。
// memoryId 记录这次导入的键，供 planeRelease 归还；0 表示已归还（或还没导入）。
struct PlaneRef {
  CUdeviceptr base = 0;
  size_t offset = 0;      // 恒为 0：base 已经是平面首字节（见 planeRef）
  int pitch = 0;
  uint64_t memoryId = 0;  // 归还用的键三件套之一
  uint64_t importOffset = 0;  // 键里的平面偏移（VS 的 e.offset）
  uint64_t importSize = 0;    // 键里的平面字节数（VS 的 e.size）
};

struct Data {
  const VSAPI* vsapi = nullptr;
  const VSVULKANAPI* vk = nullptr;
  VSCore* core = nullptr;
  VSNode* src = nullptr;
  VSVideoInfo vi{};     // 输出信息
  VSVideoInfo srcVi{};  // 输入信息
  Mode mode = Mode::Copy;
  int subX = 1, subY = 1;
  int matrix = 1;  // 1=BT.709 2=BT.2020 3=BT.601

  vsgpu::Cu cu;
  CUcontext ctx = nullptr;
  CUdevice dev = -1;   // primaryCtxRetain 对应设备，freeFilter 要用它 release
  CUstream stream = nullptr;
  VSGPUTimeline* timeline = nullptr;
  CUexternalSemaphore outSem = nullptr;
  uint64_t timelineValue = 0;
  vsgpu::Imports imports;
  vsgpu::Semaphores sems;
  vsgpu::Kernels kernels;

  vfg::VfgSession* session = nullptr;
  bool eightBit = false;
  std::mutex lock;  // 插帧要在同一对源面/插值面上串行执行

  // Scene 模式：一次测量只回读一个小结构体，像素不落主机。
  float sceneThreshold = 0.12f;

  // Cadence 模式：一拍二 / 一拍三检测。边界是否重复按 pair 缓存，避免每帧重复测量。
  float cadenceThreshold = 0.005f;
  std::map<int, bool> repeatCache;
  // Detect 模式：同一次测量顺带给出切镜结果，按 pair 边界缓存
  // （pairInfo[i] 对应 i-1 -> i 这一对）。
  struct PairInfo {
    bool cut = false;
    bool fallback = false;
    float mae = 0.0f;
  };
  std::map<int, PairInfo> pairInfo;

  // Scene/Cadence 共用的单槽异步测量：GPU 写测量块 + 异步 D2H + CUDA event，
  // 下一次取该 pair 结果时再等事件，而不是每次同步 streamSynchronize。
  vsgpu::DetectAsync detect;

  bool ready = false;
  char initError[512] = {};
};

HMODULE g_self = nullptr;

bool cudaDeviceFor(Data& d, VkPhysicalDevice phys, CUdevice& out, std::string& error) {
  VkPhysicalDeviceIDProperties ids{};
  ids.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
  VkPhysicalDeviceProperties2 props{};
  props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  props.pNext = &ids;
  vkGetPhysicalDeviceProperties2(phys, &props);

  int count = 0;
  if (d.cu.deviceGetCount(&count) != CUDA_SUCCESS || count <= 0) {
    error = "cuDeviceGetCount failed";
    return false;
  }
  for (int i = 0; i < count; i++) {
    CUdevice dev{};
    CUuuid uuid{};
    if (d.cu.deviceGet(&dev, i) != CUDA_SUCCESS) continue;
    if (d.cu.deviceGetUuid(&uuid, dev) != CUDA_SUCCESS) continue;
    if (memcmp(uuid.bytes, ids.deviceUUID, 16) == 0) {
      out = dev;
      return true;
    }
  }
  error = "no CUDA device matches the Vulkan device UUID";
  return false;
}

/* 失败回滚：把 initCuda 已经拿到的 CUDA 对象按逆序还回去。
 * 2026-12-11 修：原来任何一步失败都直接 return，primaryCtxRetain 的引用计数留在那儿，
 * 每次重建 VS core 都会多钉一份上下文——显存账目随 seek 次数虚高。 */
static void undoInitCuda(Data& d, CUdevice dev, bool ctxRetained) {
  d.detect.destroy(d.cu, d.imports, d.vsapi);
  if (d.kernels.module) d.kernels.unload(d.cu);
  if (d.outSem) {
    d.cu.destroyExternalSemaphore(d.outSem);
    d.outSem = nullptr;
  }
  if (d.timeline) {
    d.vk->freeGPUTimeline(d.timeline);
    d.timeline = nullptr;
  }
  if (d.stream) {
    d.cu.streamDestroy(d.stream);
    d.stream = nullptr;
  }
  if (ctxRetained) {
    d.cu.ctxSetCurrent(nullptr);
    d.cu.primaryCtxRelease(dev);
    d.ctx = nullptr;
  }
}

bool initCuda(Data& d, std::string& error) {
  if (!d.cu.load()) {
    error = "nvcuda.dll not loadable";
    return false;
  }
  if (d.cu.init(0) != CUDA_SUCCESS) {
    error = "cuInit failed";
    return false;
  }
  VSVulkanCoreHandles handles{};
  char msg[512] = {};
  if (d.vk->getVulkanHandles(d.core, &handles, msg, sizeof msg)) {
    error = std::string("getVulkanHandles: ") + msg;
    return false;
  }
  CUdevice dev{};
  if (!cudaDeviceFor(d, handles.physicalDevice, dev, error)) return false;
  if (d.cu.primaryCtxRetain(&d.ctx, dev) != CUDA_SUCCESS) {
    error = "cuDevicePrimaryCtxRetain failed";
    return false;
  }
  d.dev = dev;  // 记下来，freeFilter 退出时按它 release
  // 从这里开始每一步失败都要回滚（上下文引用已经拿到）。
  if (d.cu.ctxSetCurrent(d.ctx) != CUDA_SUCCESS) {
    error = "cuCtxSetCurrent failed";
    undoInitCuda(d, dev, true);
    return false;
  }
  if (d.cu.streamCreate(&d.stream, CU_STREAM_NON_BLOCKING) != CUDA_SUCCESS) {
    error = "cuStreamCreate failed";
    undoInitCuda(d, dev, true);
    return false;
  }
  d.timeline = d.vk->createGPUTimeline(d.core, msg, sizeof msg);
  if (!d.timeline) {
    error = msg[0] ? msg : "createGPUTimeline failed";
    undoInitCuda(d, dev, true);
    return false;
  }
  VSVulkanExportedSemaphore exp{};
  if (d.vk->exportGPUSemaphore(d.core, d.vk->getGPUTimelineSemaphore(d.timeline), &exp, msg,
                               sizeof msg)) {
    error = msg[0] ? msg : "exportGPUSemaphore(timeline) failed";
    undoInitCuda(d, dev, true);
    return false;
  }
  CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC hd{};
  hd.type = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_WIN32;
  hd.handle.win32.handle = reinterpret_cast<void*>(exp.handle);
  hd.flags = 0;
  CUresult rc = d.cu.importExternalSemaphore(&d.outSem, &hd);
  CloseHandle(reinterpret_cast<HANDLE>(exp.handle));
  if (rc != CUDA_SUCCESS) {
    error = std::string("import timeline semaphore: ") + d.cu.err(rc);
    undoInitCuda(d, dev, true);
    return false;
  }
  if (d.mode != Mode::Copy) {
    if (!d.kernels.load(d.cu, vsgpu::moduleDirectory(g_self) + L"\\vsgpu_kernels.cubin", error)) {
      undoInitCuda(d, dev, true);
      return false;
    }
  }
  if (d.mode == Mode::Scene || d.mode == Mode::Cadence || d.mode == Mode::Detect) {
    // The cubin's scene_measure is optional for the other modes; these two cannot run without it.
    if (!d.kernels.sceneMeasure) {
      error = "cubin carries no scene_measure kernel (rebuild vsgpu_kernels.cubin)";
      undoInitCuda(d, dev, true);
      return false;
    }
    if (!d.detect.init(d.cu, d.imports, d.sems, d.kernels, d.stream, d.vsapi, d.vk, d.core,
                       d.srcVi, d.sceneThreshold, d.cadenceThreshold, error)) {
      undoInitCuda(d, dev, true);
      return false;
    }
  }
  d.ready = true;
  return true;
}

/* 导入一个导出的平面，并按平面高度反推行跨度（导出尺寸即本平面大小）。
 * 映射基址已按 e.offset 落定（见 vsgpu_cu.cpp 的 bd.offset = e.offset），所以 out.base 就是
 * 平面首字节，out.offset 恒为 0 —— 调用点若再加一次 offset 会多跳一段。
 * 导入本身由 planeRelease 在核/拷贝提交之后归还，这里只取地址。 */
bool planeRef(Data& d, const VSVulkanExportedMemory& e, int planeHeight, PlaneRef& out,
              std::string& error) {
  vsgpu::PlaneImport pi{};
  const bool trace = std::getenv("VSGPU_IMPORT_TRACE") != nullptr;
  if (trace)
    FGLOG_I("vsgpu", "planeRef enter memId=%llu off=%llu size=%llu",
                 (unsigned long long)e.memoryId, (unsigned long long)e.offset,
                 (unsigned long long)e.size);
  if (!d.imports.get(d.cu, e, pi, error)) {
    if (trace)
      FGLOG_E("vsgpu", "planeRef get FAILED: %s", error.c_str());
    return false;
  }
  if (trace)
    FGLOG_I("vsgpu", "planeRef get ok ptr=%llx", (unsigned long long)pi.ptr);
  /* 映射从分配起点开始（见 vsgpu_cu.cpp 的 bd.offset=0 注释），平面偏移在这里加一次。
     out.offset 必须保持 0：调用点普遍用 base + offset，这里再写回 e.offset 会算两次。 */
  out.base = pi.ptr + static_cast<CUdeviceptr>(e.offset);
  out.offset = 0;
  out.memoryId = e.memoryId;
  out.importOffset = e.offset;
  out.importSize = e.size;
  out.pitch = planeHeight > 0 ? static_cast<int>(e.size / planeHeight) : 0;
  return true;
}

/* 归还 planeRef 那一刀的导入。
 * 保守策略：先排空这条流（核与拷贝都排在 d.stream 上），再拆映射 —— 这样才能保证
 * cuMemFree 时没有在飞访问。每刀一次主机同步，换来"导入表恒为空、显存随刀归还"。
 * 顺序与 destroyStage 一致：sync → release。
 * 2026-12-11 实测：这里把导入拆得太勤，同一块内存一帧内反复 import/export，
 * 第 4 帧就撞上 cuImportExternalMemory: CUDA_ERROR_OPERATING_SYSTEM（驱动对同一
 * 共享分配的重复导入有配额）。所以改成按帧释放 —— 见 frameReleaseAll。 */
void planeRelease(Data& d, PlaneRef& p) {
  if (!p.memoryId) return;
  if (d.cu.streamSynchronize && d.stream) d.cu.streamSynchronize(d.stream);
  d.imports.releaseOne(d.cu, p.memoryId, p.importOffset, p.importSize);
  p.memoryId = 0;
}

/* 一帧的所有平面导入一起归还：一帧一次同步、一帧一次拆。
 * 把 release 粒度从「每刀」放宽到「每帧」，既保住「断开式归还」，又不至于把
 * 同一块共享分配在一帧里反复导入导出（那样驱动会拒）。 */
/* 指针版：refs 指向调用点真正的 PlaneRef，归还后把 memoryId 清零（副本版做不到）。 */
void frameReleaseAllRef(Data& d, PlaneRef** refs, int count) {
  bool any = false;
  for (int i = 0; i < count; i++)
    if (refs[i] && refs[i]->memoryId) any = true;
  if (!any) return;
  if (d.cu.streamSynchronize && d.stream) d.cu.streamSynchronize(d.stream);
  for (int i = 0; i < count; i++) {
    if (!refs[i] || !refs[i]->memoryId) continue;
    const uint64_t id = refs[i]->memoryId;
    const uint64_t off = refs[i]->importOffset;
    const uint64_t sz = refs[i]->importSize;
    refs[i]->memoryId = 0;
    d.imports.releaseOne(d.cu, id, off, sz);
  }
}

void frameReleaseAll(Data& d, PlaneRef* refs, int count) {
  bool any = false;
  for (int i = 0; i < count; i++)
    if (refs[i].memoryId) any = true;
  if (!any) return;
  if (d.cu.streamSynchronize && d.stream) d.cu.streamSynchronize(d.stream);
  for (int i = 0; i < count; i++) {
    // 只拆真句柄：releaseOne 自己解引用 map 条目，空 id 会走到 releaseEntry(空) →
    // cuMemFree(0) / cuDestroyExternalMemory(nullptr)，驱动直接报 INVALID_VALUE，
    // 后续 releaseEntry 里 pi = PlaneImport{} 又把条目清掉，map 里出现 null 键。
    if (!refs[i].memoryId) continue;
    d.imports.releaseOne(d.cu, refs[i].memoryId, refs[i].importOffset, refs[i].importSize);
    refs[i].memoryId = 0;
  }
}

/* 等输入帧的每个平面就绪（VS 用时间线信号量发布 readyValue）。 */
bool waitInput(Data& d, const VSFrame* in, int planes, std::string& error) {
  for (int p = 0; p < planes; p++) {
    VSVulkanPlaneInfo pi{};
    if (d.vk->getGPUPlane(in, p, &pi)) {
      error = "getGPUPlane(input) failed";
      return false;
    }
    if (!pi.readySemaphore) continue;
    CUexternalSemaphore sem = nullptr;
    if (!d.sems.get(d.cu, d.vk, d.core, pi.readySemaphore, sem, error)) return false;
    CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS wp{};
    wp.params.fence.value = pi.readyValue;
    wp.flags = 0;
    CUexternalSemaphore list[1] = {sem};
    const CUresult rc = d.cu.waitExternalSemaphoresAsync(list, &wp, 1, d.stream);
    if (rc != CUDA_SUCCESS) {
      error = std::string("cuWaitExternalSemaphoresAsync: ") + d.cu.err(rc);
      return false;
    }
  }
  return true;
}

/* 流上 signal 一次，再把这个值发布给输出帧的所有平面。 */
bool publishOutput(Data& d, VSFrame* out, int planes, std::string& error) {
  const uint64_t value = ++d.timelineValue;
  CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS sp{};
  sp.params.fence.value = value;
  sp.flags = 0;
  CUexternalSemaphore list[1] = {d.outSem};
  const CUresult rc = d.cu.signalExternalSemaphoresAsync(list, &sp, 1, d.stream);
  if (rc != CUDA_SUCCESS) {
    error = std::string("cuSignalExternalSemaphoresAsync: ") + d.cu.err(rc);
    return false;
  }
  for (int p = 0; p < planes; p++) d.vk->setGPUPlaneProducer(out, p, d.timeline, value);
  return true;
}

/* 逐平面拷贝（Copy 模式）。
 * 导入在循环里只取地址，循环结束后由 frameReleaseAll 一次性归还（见 planeRelease 的注释：
 * 同一共享分配在一帧内反复 import 会被驱动拒）。
 *
 * 2026-12-11：不要在这里 `newGPUVideoFrame(..., in, ...)` 之后长期持有 out 帧再拷贝 ——
 * 那块内存是 VS 池里给别人切出来的（导出时 offset 466944 这类），我们每帧整帧 import 一次
 * 就会把驱动对「进程内同时存在的共享分配导入」的配额吃光，第 20 多帧起
 * cuImportExternalMemory 直接 CUDA_ERROR_OPERATING_SYSTEM。拷贝本身必须走一次导入、
 * 立即归还（见下面 release）。 */
bool copyPlanes(Data& d, const VSFrame* in, VSFrame* out, std::string& error) {
  const VSVideoInfo& vi = d.vi;
  char msg[512] = {};
  PlaneRef all[6]{};
  int used = 0;
  auto release = [&](int count) { frameReleaseAll(d, all, count); };
  for (int p = 0; p < vi.format.numPlanes; p++) {
    VSVulkanExportedMemory ein{}, eout{};
    if (d.vk->exportGPUPlane(in, p, &ein, msg, sizeof msg)) {
      error = msg[0] ? msg : "exportGPUPlane(input) failed";
      release(used);
      return false;
    }
    if (d.vk->exportGPUPlane(out, p, &eout, msg, sizeof msg)) {
      error = msg[0] ? msg : "exportGPUPlane(output) failed";
      release(used);
      return false;
    }
    const int h = p == 0 ? vi.height : (vi.height + 1) / 2;
    PlaneRef& pin = all[used];
    PlaneRef& pout = all[used + 1];
    used += 2;
    const bool ok = planeRef(d, ein, h, pin, error) && planeRef(d, eout, h, pout, error);
    if (!ok) {
      release(used);
      return false;
    }

    CUDA_MEMCPY2D cp{};
    cp.srcMemoryType = CU_MEMORYTYPE_DEVICE;
    cp.srcDevice = pin.base;
    cp.srcPitch = pin.pitch;
    cp.dstMemoryType = CU_MEMORYTYPE_DEVICE;
    cp.dstDevice = pout.base;
    cp.dstPitch = pout.pitch;
    cp.WidthInBytes = pin.pitch < pout.pitch ? pin.pitch : pout.pitch;
    cp.Height = static_cast<size_t>(h);
    if (d.cu.memcpy2DAsync(&cp, d.stream) != CUDA_SUCCESS) {
      error = std::string("cuMemcpy2DAsync: ") + d.cu.err(CUDA_ERROR_UNKNOWN);
      release(used);
      return false;
    }
  }
  release(used);
  return true;
}

/* 颜色系数：1=BT.709 2=BT.2020 3=BT.601。 */
void matrixCoef(int matrix, float& kr, float& kb) {
  switch (matrix) {
    case 2:
      kr = 0.2627f;
      kb = 0.0593f;
      break;
    case 3:
      kr = 0.299f;
      kb = 0.114f;
      break;
    default:
      kr = 0.2126f;
      kb = 0.0722f;
      break;
  }
  if (kr < 0.0f) kr = 0.2126f;
  if (kb < 0.0f) kb = 0.0722f;
}

bool launchConvert(Data& d, const VSFrame* in, VSFrame* out, std::string& error) {
  const VSVideoInfo& svi = d.srcVi;
  const VSVideoInfo& ovi = d.vi;
  char msg[512] = {};

  const int inPlanes = svi.format.numPlanes;
  const int outPlanes = ovi.format.numPlanes;
  if (inPlanes < 3 || outPlanes < 3) {
    error = "convert needs a 3-plane source and output";
    return false;
  }

  PlaneRef pin[3]{}, pout[3]{};
  auto releaseAll = [&] {
    PlaneRef* all[6] = {&pin[0], &pin[1], &pin[2], &pout[0], &pout[1], &pout[2]};
    frameReleaseAllRef(d, all, 6);
  };
  for (int p = 0; p < 3; p++) {
    VSVulkanExportedMemory e{};
    if (d.vk->exportGPUPlane(in, p, &e, msg, sizeof msg)) {
      error = msg[0] ? msg : "exportGPUPlane(input) failed";
      releaseAll();
      return false;
    }
    if (std::getenv("VSGPU_DEBUG"))
      FGLOG_I("vsgpu", "in p%d off=%llu size=%llu mem=%llu pitch=%llu", p,
              (unsigned long long)e.offset, (unsigned long long)e.size,
              (unsigned long long)e.memorySize, (unsigned long long)(e.size / svi.height));
    const int h = svi.format.colorFamily == cfRGB
                      ? svi.height
                      : (p == 0 ? svi.height : (svi.height + (1 << d.subY) - 1) >> d.subY);
    const bool ok = planeRef(d, e, h, pin[p], error);
    if (!ok) {
      releaseAll();
      return false;
    }
  }
  for (int p = 0; p < 3; p++) {
    VSVulkanExportedMemory e{};
    if (d.vk->exportGPUPlane(out, p, &e, msg, sizeof msg)) {
      error = msg[0] ? msg : "exportGPUPlane(output) failed";
      releaseAll();
      return false;
    }

    if (std::getenv("VSGPU_DEBUG"))
      FGLOG_I("vsgpu", "out p%d off=%llu size=%llu mem=%llu pitch=%llu", p,
              (unsigned long long)e.offset, (unsigned long long)e.size,
              (unsigned long long)e.memorySize, (unsigned long long)(e.size / ovi.height));
    const int h = ovi.format.colorFamily == cfRGB
                      ? ovi.height
                      : (p == 0 ? ovi.height : (ovi.height + (1 << d.subY) - 1) >> d.subY);
    const bool ok = planeRef(d, e, h, pout[p], error);
    if (!ok) {
      releaseAll();
      return false;
    }
  }

  // 8 bit 容器之外都按 16 bit 容器存放，实际数值范围是 2^bits-1；浮点平面是 0..1。
  const int inBytesPer = svi.format.bytesPerSample;
  const int outBytesPer = ovi.format.bytesPerSample;
  const int64_t inMax = inBytesPer == 1 ? 255 : ((int64_t)1 << svi.format.bitsPerSample) - 1;
  const int64_t outMax = outBytesPer == 1 ? 255 : ((int64_t)1 << ovi.format.bitsPerSample) - 1;
  const float inTo8 = inBytesPer == 4 ? 1.0f
                      : inBytesPer == 1 ? 1.0f
                                       : 255.0f / static_cast<float>(inMax);
  const float outFrom8 = outBytesPer == 4 ? 1.0f
                         : outBytesPer == 1 ? 1.0f
                                           : static_cast<float>(outMax) / 255.0f;

  float kr = 0.2126f, kb = 0.0722f;
  matrixCoef(d.matrix, kr, kb);
  const float kg = 1.0f - kr - kb;

  const int w = ovi.width, h = ovi.height;
  const unsigned bx = 32, by = 8;
  const unsigned gx = (static_cast<unsigned>(w) + bx - 1) / bx;
  const unsigned gy = (static_cast<unsigned>(h) + by - 1) / by;

  int rc = 0;
  // 平面基址已经是本平面首字节（planeRef 的 out.offset 恒为 0），核里直接用。
  if (d.mode == Mode::ToRgb) {
    const bool limited = true;
    const float yOff = limited ? 16.0f : 0.0f;
    const float yScale = limited ? 1.0f / 219.0f : 1.0f / 255.0f;
    const float cOff = 128.0f;
    const float cScale = limited ? 1.0f / 224.0f : 1.0f / 255.0f;
    const float rv = 2.0f * (1.0f - kr);
    const float bu = 2.0f * (1.0f - kb);
    // G 的 Cb 系数跟 kb 走、Cr 系数跟 kr 走（写反会让绿色整体偏掉）
    const float gu = -2.0f * kb * (1.0f - kb) / kg;
    const float gv = -2.0f * kr * (1.0f - kr) / kg;
    void* args[] = {(void*)&pin[0].base, (void*)&pin[0].pitch, (void*)&pin[1].base,
                    (void*)&pin[1].pitch, (void*)&pin[2].base, (void*)&pin[2].pitch,
                    (void*)&pout[2].base, (void*)&pout[2].pitch,  // R
                    (void*)&pout[0].base, (void*)&pout[0].pitch,  // G
                    (void*)&pout[1].base, (void*)&pout[1].pitch,  // B
                    (void*)&w, (void*)&h, (void*)&d.subX, (void*)&d.subY,
                    (void*)&svi.format.bytesPerSample, (void*)&ovi.format.bytesPerSample,
                    (void*)&inTo8, (void*)&outFrom8, (void*)&yOff, (void*)&yScale, (void*)&cOff,
                    (void*)&cScale, (void*)&rv, (void*)&gu, (void*)&gv, (void*)&bu};
    rc = static_cast<int>(d.cu.launchKernel(d.kernels.yuvToRgb, gx, gy, 1, bx, by, 1, 0, d.stream,
                                            args, nullptr));
  } else {
    const bool limited = true;
    const float yGain = limited ? 219.0f : 255.0f;
    const float yOff = limited ? 16.0f : 0.0f;
    const float cGain = limited ? 224.0f : 255.0f;
    void* args[] = {(void*)&pin[2].base, (void*)&pin[2].pitch,  // R
                    (void*)&pin[0].base, (void*)&pin[0].pitch,  // G
                    (void*)&pin[1].base, (void*)&pin[1].pitch,  // B
                    (void*)&pout[0].base, (void*)&pout[0].pitch,
                    (void*)&pout[1].base, (void*)&pout[1].pitch,
                    (void*)&pout[2].base, (void*)&pout[2].pitch, (void*)&w, (void*)&h,
                    (void*)&d.subX, (void*)&d.subY, (void*)&svi.format.bytesPerSample,
                    (void*)&ovi.format.bytesPerSample, (void*)&inTo8, (void*)&outFrom8, (void*)&kr,
                    (void*)&kb, (void*)&yGain, (void*)&yOff, (void*)&cGain};
    rc = static_cast<int>(d.cu.launchKernel(d.kernels.rgbToYuv, gx, gy, 1, bx, by, 1, 0, d.stream,
                                            args, nullptr));
  }
  if (rc != 0) {
    error = std::string("cuLaunchKernel: ") + d.cu.err(static_cast<CUresult>(rc));
    releaseAll();
    return false;
  }
  // 保守释放：核排在 d.stream 上，先排空这条流再拆导入。
  releaseAll();
  return true;
}

/* 把一帧 YUV（GPU）转成 VFG 的打包 RGBA 源面。 */
bool toSessionSlot(Data& d, const VSFrame* f, int slot, std::string& error) {
  const VSVideoInfo& svi = d.srcVi;
  // 会话可能在本线程上换过当前上下文，核要用自己的上下文和流。
  if (d.cu.ctxSetCurrent(d.ctx) != CUDA_SUCCESS) {
    error = "cuCtxSetCurrent failed";
    return false;
  }
  char msg[512] = {};
  PlaneRef pin[3]{};
  auto releaseAll = [&] { frameReleaseAll(d, pin, 3); };
  for (int p = 0; p < 3; p++) {
    VSVulkanExportedMemory e{};
    if (d.vk->exportGPUPlane(f, p, &e, msg, sizeof msg)) {
      error = msg[0] ? msg : "exportGPUPlane(input) failed";
      releaseAll();
      return false;
    }
    const int h = p == 0 ? svi.height : (svi.height + (1 << d.subY) - 1) >> d.subY;
    const bool ok = planeRef(d, e, h, pin[p], error);
    if (!ok) {
      releaseAll();
      return false;
    }
  }

  float kr = 0.2126f, kb = 0.0722f;
  matrixCoef(d.matrix, kr, kb);
  const float kg = 1.0f - kr - kb;
  int inBytes = svi.format.bytesPerSample;
  const int64_t inMax = inBytes == 1 ? 255 : ((int64_t)1 << svi.format.bitsPerSample) - 1;
  float inTo8 = inBytes == 1 || inBytes == 4 ? 1.0f : 255.0f / static_cast<float>(inMax);
  float yOff = 16.0f, yScale = 1.0f / 219.0f, cOff = 128.0f, cScale = 1.0f / 224.0f;
  const float rv = 2.0f * (1.0f - kr);
  const float bu = 2.0f * (1.0f - kb);
  const float gu = -2.0f * kb * (1.0f - kb) / kg;
  const float gv = -2.0f * kr * (1.0f - kr) / kg;

  CUdeviceptr out = static_cast<CUdeviceptr>(d.session->deviceSrcSlot(slot));
  if (std::getenv("VSGPU_DEBUG"))
    FGLOG_I("vsgpu", "srcSlot(%d)=0x%llx size=%dx%d", slot,
            static_cast<unsigned long long>(out), svi.width, svi.height);
  if (!out) {
    error = "VFG source slot is null (session not prepared)";
    return false;
  }
  int outPitch = static_cast<int>(svi.width);  // 像素数：frameBytes = w*h*4
  int w = svi.width, h = svi.height, subX = d.subX, subY = d.subY;
  int eight = d.eightBit ? 1 : 0;
  const unsigned bx = 32, by = 8;
  void* args[] = {&pin[0].base, &pin[0].pitch, &pin[1].base, &pin[1].pitch, &pin[2].base,
                  &pin[2].pitch, &out, &outPitch, &w, &h, &subX, &subY, &inBytes, &inTo8,
                  &yOff, &yScale, &cOff, &cScale, (void*)&rv, (void*)&gu, (void*)&gv, (void*)&bu,
                  &eight};
  const CUresult rc = d.cu.launchKernel(d.kernels.yuvToRgba,
                                        (static_cast<unsigned>(w) + bx - 1) / bx,
                                        (static_cast<unsigned>(h) + by - 1) / by, 1, bx, by, 1, 0,
                                        d.stream, args, nullptr);
  if (rc != CUDA_SUCCESS) {
    error = std::string("cuLaunchKernel(yuv_to_rgba): ") + d.cu.err(rc);
    releaseAll();
    return false;
  }
  if (d.cu.streamSynchronize(d.stream) != CUDA_SUCCESS) {
    releaseAll();
    error = "cuStreamSynchronize failed";
    return false;
  }
  releaseAll();
  return true;
}

/* 把 VFG 的一帧输出面转回 YUV，写进新的 GPU 帧。 */
bool fromSessionSlot(Data& d, VSFrame* out, int slot, std::string& error) {
  const VSVideoInfo& ovi = d.vi;
  if (d.cu.ctxSetCurrent(d.ctx) != CUDA_SUCCESS) {
    error = "cuCtxSetCurrent failed";
    return false;
  }
  char msg[512] = {};
  PlaneRef pout[3]{};
  auto releaseAll = [&] { frameReleaseAll(d, pout, 3); };
  for (int p = 0; p < 3; p++) {
    VSVulkanExportedMemory e{};
    if (d.vk->exportGPUPlane(out, p, &e, msg, sizeof msg)) {
      error = msg[0] ? msg : "exportGPUPlane(output) failed";
      releaseAll();
      return false;
    }
    const int h = p == 0 ? ovi.height : (ovi.height + (1 << d.subY) - 1) >> d.subY;
    const bool ok = planeRef(d, e, h, pout[p], error);
    if (!ok) {
      releaseAll();
      return false;
    }
  }

  float kr = 0.2126f, kb = 0.0722f;
  matrixCoef(d.matrix, kr, kb);
  int outBytes = ovi.format.bytesPerSample;
  const int64_t outMax = outBytes == 1 ? 255 : ((int64_t)1 << ovi.format.bitsPerSample) - 1;
  float outFrom8 = outBytes == 1 ? 1.0f : static_cast<float>(outMax) / 255.0f;
  float yGain = 219.0f, yOffset = 16.0f, cGain = 224.0f, cOutOffset = 128.0f;

  CUdeviceptr in = static_cast<CUdeviceptr>(d.session->deviceDstSlot(slot));
  int inPitch = static_cast<int>(ovi.width);
  int w = ovi.width, h = ovi.height, subX = d.subX, subY = d.subY;
  int eight = d.eightBit ? 1 : 0;
  const unsigned bx = 32, by = 8;
  void* args[] = {&in, &inPitch, &pout[0].base, &pout[0].pitch, &pout[1].base, &pout[1].pitch,
                  &pout[2].base, &pout[2].pitch, &w, &h, &subX, &subY, &outBytes, &outFrom8,
                  (void*)&kr, (void*)&kb, (void*)&yGain, (void*)&yOffset, (void*)&cGain,
                  (void*)&cOutOffset, &eight};
  const CUresult rc = d.cu.launchKernel(d.kernels.rgbaToYuv,
                                        (static_cast<unsigned>(w) + bx - 1) / bx,
                                        (static_cast<unsigned>(h) + by - 1) / by, 1, bx, by, 1, 0,
                                        d.stream, args, nullptr);
  if (rc != CUDA_SUCCESS) {
    error = std::string("cuLaunchKernel(rgba_to_yuv): ") + d.cu.err(rc);
    releaseAll();
    return false;
  }
  releaseAll();
  return true;
}

const VSFrame* VS_CC getFrame(int n, int activationReason, void* instanceData, void** frameData,
                              VSFrameContext* frameCtx, VSCore* core, const VSAPI* vsapi) {
  auto* d = static_cast<Data*>(instanceData);
  (void)frameData;
  (void)core;

  if (activationReason == arInitial) {
    if (std::getenv("VSGPU_FREE_TRACE"))
      FGLOG_I("vsgpu", "vsgpucopy: arInitial n=%d instance=%p", n, instanceData);
    vsapi->requestFrameFilter(n, d->src, frameCtx);
    return nullptr;
  }
  if (activationReason != arAllFramesReady) return nullptr;
  if (!d->ready) {
    vsapi->setFilterError(d->initError, frameCtx);
    return nullptr;
  }
  // CUDA 上下文是线程局部的：VS 工作线程不固定，每次取帧都要绑一次。
  if (d->cu.ctxSetCurrent(d->ctx) != CUDA_SUCCESS) {
    vsapi->setFilterError("cuCtxSetCurrent failed", frameCtx);
    return nullptr;
  }

  char msg[512] = {};
  if (std::getenv("VSGPU_FREE_TRACE"))
    FGLOG_I("vsgpu", "vsgpucopy: arAllFramesReady n=%d src=%p", n, (void *)d->src);
  const VSFrame* in = d->vk->getExportableFrameFilter(n, d->src, frameCtx, msg, sizeof msg);
  if (!in) {
    vsapi->setFilterError(msg[0] ? msg : "getExportableFrameFilter failed", frameCtx);
    return nullptr;
  }
  VSFrame* out = d->vk->newGPUVideoFrame(&d->vi.format, d->vi.width, d->vi.height, in, core);
  if (!out) {
    vsapi->setFilterError("newGPUVideoFrame failed", frameCtx);
    return nullptr;
  }

  std::string error;
  if (!waitInput(*d, in, d->srcVi.format.numPlanes, error) ||
      (d->mode == Mode::Copy ? !copyPlanes(*d, in, out, error)
                             : !launchConvert(*d, in, out, error)) ||
      !publishOutput(*d, out, d->vi.format.numPlanes, error)) {
    vsapi->freeFrame(out);
    vsapi->setFilterError(error.c_str(), frameCtx);
    return nullptr;
  }
  return out;
}

/* 插帧：偶数帧原样拷贝，奇数帧用 VFG 在两帧之间插一张。 */
const VSFrame* VS_CC getFrameInterp(int n, int activationReason, void* instanceData, void** frameData,
                                    VSFrameContext* frameCtx, VSCore* core, const VSAPI* vsapi) {
  auto* d = static_cast<Data*>(instanceData);
  (void)frameData;
  (void)core;

  if (activationReason == arInitial) {
    const int k = n / 2;
    vsapi->requestFrameFilter(k, d->src, frameCtx);
    if (n % 2 == 1) vsapi->requestFrameFilter(k + 1, d->src, frameCtx);
    return nullptr;
  }
  if (activationReason != arAllFramesReady) return nullptr;
  if (!d->ready) {
    vsapi->setFilterError(d->initError, frameCtx);
    return nullptr;
  }
  if (d->cu.ctxSetCurrent(d->ctx) != CUDA_SUCCESS) {
    vsapi->setFilterError("cuCtxSetCurrent failed", frameCtx);
    return nullptr;
  }

  char msg[512] = {};
  const int k = n / 2;
  // 会话的两张源面与插值面只有一份，同一时刻只能有一帧在用。
  std::lock_guard<std::mutex> guard(d->lock);

  const VSFrame* a = d->vk->getExportableFrameFilter(k, d->src, frameCtx, msg, sizeof msg);
  if (!a) {
    vsapi->setFilterError(msg[0] ? msg : "getExportableFrameFilter(k) failed", frameCtx);
    return nullptr;
  }
  VSFrame* out = d->vk->newGPUVideoFrame(&d->vi.format, d->vi.width, d->vi.height, a, core);
  if (!out) {
    vsapi->setFilterError("newGPUVideoFrame failed", frameCtx);
    return nullptr;
  }

  std::string error;
  if (n % 2 == 0) {
    if (!waitInput(*d, a, d->srcVi.format.numPlanes, error) || !copyPlanes(*d, a, out, error) ||
        !publishOutput(*d, out, d->vi.format.numPlanes, error)) {
      vsapi->freeFrame(out);
      vsapi->setFilterError(error.c_str(), frameCtx);
      return nullptr;
    }
    return out;
  }

  const VSFrame* b = d->vk->getExportableFrameFilter(k + 1, d->src, frameCtx, msg, sizeof msg);
  if (!b) {
    vsapi->freeFrame(out);
    vsapi->setFilterError(msg[0] ? msg : "getExportableFrameFilter(k+1) failed", frameCtx);
    return nullptr;
  }
  if (!waitInput(*d, a, d->srcVi.format.numPlanes, error) ||
      !waitInput(*d, b, d->srcVi.format.numPlanes, error) ||
      !toSessionSlot(*d, a, 0, error) || !toSessionSlot(*d, b, 1, error) ||
      !d->session->generateDevice(1, error)) {
    vsapi->freeFrame(out);
    vsapi->setFilterError(error.c_str(), frameCtx);
    return nullptr;
  }
  // generateDevice 在会话自己的上下文里跑，回来要重新绑本线程的上下文。
  if (d->cu.ctxSetCurrent(d->ctx) != CUDA_SUCCESS ||
      !fromSessionSlot(*d, out, 0, error) ||
      !publishOutput(*d, out, d->vi.format.numPlanes, error)) {
    vsapi->freeFrame(out);
    vsapi->setFilterError(error.empty() ? "cuCtxSetCurrent failed" : error.c_str(), frameCtx);
    return nullptr;
  }
  return out;
}

/* 切镜/重复帧检测：相邻两帧在 GPU 上测一次，把 flags 写进一帧共享原帧平面的新帧。
   测量走单槽异步流水：本帧先取回上一帧提交的 pair 结果，再提交下一 pair 的 GPU 测量，
   让 D2H 回读与下一帧的上游上传/CPU 调度重叠。 */
const VSFrame* VS_CC getFrameScene(int n, int activationReason, void* instanceData, void** frameData,
                                   VSFrameContext* frameCtx, VSCore* core, const VSAPI* vsapi) {
  auto* d = static_cast<Data*>(instanceData);
  (void)frameData;
  const int last = d->srcVi.numFrames > 0 ? d->srcVi.numFrames - 1 : -1;
  const bool wantNext = last < 0 || n + 1 <= last;
  const bool wantPrefetch = last < 0 || n + 2 <= last;
  auto requestN = [&](int idx, int count) {
    if (idx < 0 || (last >= 0 && idx > last)) return;
    for (int i = 0; i < count; ++i) vsapi->requestFrameFilter(idx, d->src, frameCtx);
  };

  if (activationReason == arInitial) {
    // 每个被 getExportableFrameFilter 取走的帧都必须还剩另一条 request 记录；
    // 否则 VS 会把源帧原地交权（HandOff::Input），上游缓存就无法再复用它。
    // 因此 N 次导出需要 N+1 条请求记录（输出帧自身持有的引用可充当一条）。
    requestN(n, 2);  // 输出原帧 + 本帧同步回退导出
    if (wantNext) requestN(n + 1, 3);  // 回退 pair n + 预取 pair n+1 各一次导出
    if (wantPrefetch) requestN(n + 2, 2);  // 预取 pair n+1 的第二次导出
    return nullptr;
  }
  if (activationReason != arAllFramesReady) return nullptr;
  if (!d->ready) {
    vsapi->setFilterError(d->initError, frameCtx);
    return nullptr;
  }
  if (d->cu.ctxSetCurrent(d->ctx) != CUDA_SUCCESS) {
    vsapi->setFilterError("cuCtxSetCurrent failed", frameCtx);
    return nullptr;
  }
  // 测量缓冲与流是每个实例一份，而节点是 fmUnordered：同一对帧的请求不能并发进同一个
  // 缓冲/流。加锁串行化（与 Interp 同一做法）。
  std::lock_guard<std::mutex> guard(d->lock);

  const VSFrame* a = vsapi->getFrameFilter(n, d->src, frameCtx);
  if (!a) {
    vsapi->setFilterError("getFrameFilter(n) failed", frameCtx);
    return nullptr;
  }

  bool cut = false;
  std::string error;
  bool ok = true;
  if (wantNext) {
    // 首次调用/随机 seek/乱序请求：pair n 尚未提交时先补测它，保证它在流里的顺序。
    if (!d->detect.hasOutcome(n) && !d->detect.hasPendingFor(n)) {
      char msg[512] = {};
      const VSFrame* ea = d->vk->getExportableFrameFilter(n, d->src, frameCtx, msg, sizeof msg);
      const VSFrame* eb = nullptr;
      if (!ea) {
        error = msg[0] ? msg : "getExportableFrameFilter(n) failed";
        ok = false;
      } else {
        eb = d->vk->getExportableFrameFilter(n + 1, d->src, frameCtx, msg, sizeof msg);
        if (!eb) {
          error = msg[0] ? msg : "getExportableFrameFilter(n+1) failed";
          ok = false;
        }
      }
      if (ok && !d->detect.launch(n, ea, eb, error)) ok = false;
      if (eb) vsapi->freeFrame(eb);
      if (ea) vsapi->freeFrame(ea);
    }

    // 双槽：先把下一对 n+1 排进另一个槽（排在 pair n 之后的同一流上），再去等 pair n；
    // 失败只放弃预取，本帧结果仍然有效。
    if (ok && wantPrefetch && !d->detect.hasOutcome(n + 1) && !d->detect.hasPendingFor(n + 1)) {
      char pmsg[512] = {};
      const VSFrame* p1 =
          d->vk->getExportableFrameFilter(n + 1, d->src, frameCtx, pmsg, sizeof pmsg);
      if (p1) {
        const VSFrame* p2 =
            d->vk->getExportableFrameFilter(n + 2, d->src, frameCtx, pmsg, sizeof pmsg);
        if (p2) {
          std::string perr;
          d->detect.launch(n + 1, p1, p2, perr);
          vsapi->freeFrame(p2);
        }
        vsapi->freeFrame(p1);
      }
    }

    vsgpu::DetectOutcome outcome{};
    if (ok && !d->detect.getOutcome(n, outcome)) {
      if (!d->detect.finishIndex(n, error)) {
        ok = false;
      } else if (!d->detect.getOutcome(n, outcome)) {
        error = "scene measure outcome missing";
        ok = false;
      }
    }
    if (!ok) {
      vsapi->freeFrame(a);
      vsapi->setFilterError(error.c_str(), frameCtx);
      return nullptr;
    }
    cut = outcome.cut;
  }

  // 共享原帧平面、只换属性：像素零拷贝，帧仍是 GPU 驻留帧（与 vfg_gpu_filter 的 repeatSource 同法）。
  const VSFrame* planes[3] = {a, a, a};
  const int indices[3] = {0, 1, 2};
  VSFrame* out = vsapi->newVideoFrame2(vsapi->getVideoFrameFormat(a), vsapi->getFrameWidth(a, 0),
                                       vsapi->getFrameHeight(a, 0), planes, indices, a, core);
  if (!out) {
    vsapi->freeFrame(a);
    vsapi->setFilterError("newVideoFrame2 failed", frameCtx);
    return nullptr;
  }
  VSMap* props = vsapi->getFramePropertiesRW(out);
  // 每帧都写（含 0）：“有 props 就说明由外部检测接管”，插件据此不再自己测切镜。
  vsapi->mapSetInt(props, "_SceneChangeNext", cut ? 1 : 0, maReplace);
  d->detect.pruneBefore(n - 8);
  vsapi->freeFrame(a);
  return out;
}

/* 一拍二 / 一拍三检测：找出本帧所在重复组 [g, g+k-1]，写 _CadenceStart / _CadenceRun。

   判据与重复帧阈值同口径（blockMax < cadenceThreshold），但结果按"组"表达，插件据此
   跳过整组、拿组首与组后的真正下一张做插值。边界是否重复按对缓存；热稳态下每帧只等
   上一帧预取的边界结果，并异步提交再下一条边界。
*/
const VSFrame* VS_CC getFrameCadence(int n, int activationReason, void* instanceData,
                                     void** frameData, VSFrameContext* frameCtx, VSCore* core,
                                     const VSAPI* vsapi) {
  auto* d = static_cast<Data*>(instanceData);
  (void)frameData;
  const int last = d->srcVi.numFrames > 0 ? d->srcVi.numFrames - 1 : -1;
  const int maxRun = 3;
  int w0 = n - (maxRun - 1);
  if (w0 < 0) w0 = 0;
  int w1 = n + (maxRun - 1);
  if (last >= 0 && w1 > last) w1 = last;
  auto valid = [&](int idx) { return idx >= 0 && (last < 0 || idx <= last); };

  if (activationReason == arInitial) {
    // 最坏情况下本帧要同步补测 w0..w1 的所有缺失边界，再预取 p=n+3：
    // 每条边界消耗两个导出帧，所以逐帧统计可能被 getExportableFrameFilter 取走的次数，
    // 并按「对方仍需要一条请求记录防止原地交权」准备 N+1 条请求。
    const int p = n + 3;
    for (int f = n - 3; f <= n + 3; ++f) {
      if (!valid(f)) continue;
      int takes = 0;
      for (int i = w0; i <= w1; ++i) {
        if (i <= 0) continue;
        if (f == i - 1 || f == i) ++takes;
      }
      if (valid(p) && p > 0 && (f == p - 1 || f == p)) ++takes;
      // 输出帧 n 的普通引用在导出期间仍活着，可作为最后一条 keep-alive 记录。
      int entries = takes + (f == n ? 0 : 1);
      if (entries == 0) entries = 1;  // 至少请求一次（例如单帧片源）
      for (int k = 0; k < entries; ++k) vsapi->requestFrameFilter(f, d->src, frameCtx);
    }
    return nullptr;
  }
  if (activationReason != arAllFramesReady) return nullptr;
  if (!d->ready) {
    vsapi->setFilterError(d->initError, frameCtx);
    return nullptr;
  }
  if (d->cu.ctxSetCurrent(d->ctx) != CUDA_SUCCESS) {
    vsapi->setFilterError("cuCtxSetCurrent failed", frameCtx);
    return nullptr;
  }
  std::lock_guard<std::mutex> guard(d->lock);

  const VSFrame* a = vsapi->getFrameFilter(n, d->src, frameCtx);
  if (!a) {
    vsapi->setFilterError("getFrameFilter(n) failed", frameCtx);
    return nullptr;
  }

  std::map<int, const VSFrame*> exported;
  auto getExp = [&](int idx) -> const VSFrame* {
    auto it = exported.find(idx);
    if (it != exported.end()) return it->second;
    char msg[512] = {};
    const VSFrame* f = d->vk->getExportableFrameFilter(idx, d->src, frameCtx, msg, sizeof msg);
    if (f) exported[idx] = f;
    return f;
  };

  bool ok = true;
  std::string error;

  // 阶段 1：先把窗口中尚未缓存/结果/在飞的边界提交进槽位（冷启动或 seek 时可能多条）。
  for (int i = w0; i <= w1 && ok; ++i) {
    if (i <= 0) {
      d->repeatCache[i] = false;
      continue;
    }
    if (d->repeatCache.find(i) != d->repeatCache.end()) continue;
    if (d->detect.hasOutcome(i) || d->detect.hasPendingFor(i)) continue;
    const VSFrame* pa = getExp(i - 1);
    if (!pa) {
      error = "getExportableFrameFilter(cadence i-1) failed";
      ok = false;
      break;
    }
    const VSFrame* pb = getExp(i);
    if (!pb) {
      error = "getExportableFrameFilter(cadence i) failed";
      ok = false;
      break;
    }
    if (!d->detect.launch(i, pa, pb, error)) {
      ok = false;
      break;
    }
  }

  // 阶段 2：在等待窗口内待决边界之前先提交下一条预取边界（n+3），让它排在后面同一流上。
  const int p = n + 3;
  if (ok && valid(p) && p > 0 && d->repeatCache.find(p) == d->repeatCache.end() &&
      !d->detect.hasOutcome(p) && !d->detect.hasPendingFor(p)) {
    const VSFrame* pa = getExp(p - 1);
    const VSFrame* pb = getExp(p);
    if (pa && pb) {
      std::string perr;
      d->detect.launch(p, pa, pb, perr);  // 预取失败不提升为当前帧错误
    }
  }

  // 阶段 3：再按顺序解析窗口边界结果（阻塞只发生在当前帧真正需要的结果上）。
  for (int i = w0; i <= w1 && ok; ++i) {
    if (i <= 0) {
      d->repeatCache[i] = false;
      continue;
    }
    if (d->repeatCache.find(i) != d->repeatCache.end()) continue;
    vsgpu::DetectOutcome out{};
    if (!d->detect.getOutcome(i, out)) {
      if (!d->detect.finishIndex(i, error)) {
        ok = false;
        break;
      }
      if (!d->detect.getOutcome(i, out)) {
        error = "cadence measure outcome missing";
        ok = false;
        break;
      }
    }
    d->repeatCache[i] = out.blockMax < d->cadenceThreshold;
    // 同一次测量顺带给切镜结果：pairInfo[i] 表示 i-1 -> i 之间是否切镜。
    Data::PairInfo info;
    info.cut = out.cut;
    info.fallback = out.cutByFallback;
    info.mae = out.mae;
    d->pairInfo[i] = info;
  }
  for (auto& kv : exported) vsapi->freeFrame(kv.second);
  if (!ok) {
    vsapi->freeFrame(a);
    vsapi->setFilterError(error.empty() ? "cadence measure failed" : error.c_str(), frameCtx);
    return nullptr;
  }

  int g = n;
  while (g > 0 && n - g < maxRun - 1 && d->repeatCache[g]) --g;
  int k = 1;
  while (k < maxRun && (last < 0 || g + k <= last) && d->repeatCache[g + k]) ++k;

  // 缓存只留最近的窗口，避免长时间播放一直增长。
  for (auto it = d->repeatCache.begin(); it != d->repeatCache.end();) {
    if (it->first < n - 8)
      it = d->repeatCache.erase(it);
    else
      ++it;
  }
  for (auto it = d->pairInfo.begin(); it != d->pairInfo.end();) {
    if (it->first < n - 8)
      it = d->pairInfo.erase(it);
    else
      ++it;
  }
  d->detect.pruneBefore(n - 8);

  const VSFrame* planes[3] = {a, a, a};
  const int indices[3] = {0, 1, 2};
  VSFrame* out = vsapi->newVideoFrame2(vsapi->getVideoFrameFormat(a), vsapi->getFrameWidth(a, 0),
                                       vsapi->getFrameHeight(a, 0), planes, indices, a, core);
  if (!out) {
    vsapi->freeFrame(a);
    vsapi->setFilterError("newVideoFrame2 failed", frameCtx);
    return nullptr;
  }
  VSMap* props = vsapi->getFramePropertiesRW(out);
  vsapi->mapSetInt(props, "_CadenceStart", g, maReplace);
  vsapi->mapSetInt(props, "_CadenceRun", k, maReplace);
  if (d->mode == Mode::Detect) {
    // 切镜 pair 是 (n, n+1)，对应边界下标 n+1；末帧没有下一帧，恒为 0。
    // corr/mae 回退命中的切镜必须是孤立峰：相邻边界（n 与 n+2）的 mae 明显更小才成立，
    // 连续摇镜/动作段里 mae 相近的邻居会把它压掉。
    bool cut = false;
    if (n + 1 <= last || last < 0) {
      auto it = d->pairInfo.find(n + 1);
      if (it != d->pairInfo.end()) {
        cut = it->second.cut;
        if (cut && it->second.fallback) {
          const float curMae = it->second.mae;
          auto isolated = [&](int j) {
            auto jt = d->pairInfo.find(j);
            return jt == d->pairInfo.end() || jt->second.mae < 0.5f * curMae;
          };
          cut = isolated(n) && isolated(n + 2);
        }
      }
    }
    vsapi->mapSetInt(props, "_SceneChangeNext", cut ? 1 : 0, maReplace);
  }
  vsapi->freeFrame(a);
  return out;
}

void VS_CC freeFilter(void* instanceData, VSCore* core, const VSAPI* vsapi) {
  FGLOG_E("vsgpu", "vsgpucopy: freeFilter instance=%p", instanceData);  // 无条件打印：确认滤镜实例是否真被释放

  (void)core;
  auto* d = static_cast<Data*>(instanceData);
  if (d->cu.lib) {
    if (std::getenv("VSGPU_IMPORT_TRACE"))
      FGLOG_I("vsgpu", "freeFilter: live imports=%zu bytes=%.1f MiB",
                   d->imports.map.size(), double(d->imports.totalBytes()) / 1048576.0);
    // 保守顺序：cuMemFree 要求映射上没有在飞访问，先把这条流排空，再拆导入/信号量。
    if (d->stream) d->cu.streamSynchronize(d->stream);
    d->detect.destroy(d->cu, d->imports, d->vsapi);
    d->imports.clear(d->cu);
    d->sems.clear(d->cu);
    if (d->outSem) d->cu.destroyExternalSemaphore(d->outSem);
    if (d->stream) d->cu.streamDestroy(d->stream);
    if (d->timeline) d->vk->freeGPUTimeline(d->timeline);
    d->kernels.unload(d->cu);
  }
  if (d->ctx && d->dev >= 0) {
    // 成功路径也要归还 primary context 引用：undoInitCuda 只在失败路径做，
    // 缺了这一步，每次 seek 重建都会给 CUDA primary context 多留一个引用，
    // driver 侧的 module 缓存与工作区就永远不回收（每 seek 约 +40 MiB 的来源之一）。
    d->cu.ctxSetCurrent(nullptr);
    d->cu.primaryCtxRelease(d->dev);
    d->ctx = nullptr;
  }
  if (d->session) vfg::VfgSession::release(d->session);
  vsapi->freeNode(d->src);
  delete d;
}

int mapInt(const VSMap* in, const VSAPI* vsapi, const char* key, int def) {
  int err = 0;
  const int64_t v = vsapi->mapGetInt(in, key, 0, &err);
  return err ? def : static_cast<int>(v);
}

float mapFloat(const VSMap* in, const VSAPI* vsapi, const char* key, float def) {
  int err = 0;
  const double v = vsapi->mapGetFloat(in, key, 0, &err);
  return err ? def : static_cast<float>(v);
}

void VS_CC createCommon(const VSMap* in, VSMap* out, Mode mode, VSCore* core,
                        const VSAPI* vsapi) {
  int err = 0;
  VSNode* node = vsapi->mapGetNode(in, "clip", 0, &err);
  if (err || !node) {
    vsapi->mapSetError(out, PKG_NS ": clip is required");
    return;
  }
  const VSVideoInfo& svi = *vsapi->getVideoInfo(node);
  if (svi.format.colorFamily == cfUndefined || svi.width <= 0 || svi.height <= 0) {
    vsapi->freeNode(node);
    vsapi->mapSetError(out, PKG_NS ": constant format required");
    return;
  }

  auto* d = new Data();
  d->vsapi = vsapi;
  d->vk = vsapi->getVulkanAPI();
  d->core = core;
  d->src = node;
  d->srcVi = svi;
  d->vi = svi;
  d->mode = mode;
  d->matrix = mapInt(in, vsapi, "matrix", 1);

  if (mode == Mode::Copy) {
    d->subX = svi.format.subSamplingW;
    d->subY = svi.format.subSamplingH;
  } else if (mode == Mode::ToRgb) {
    if (svi.format.colorFamily != cfYUV || svi.format.numPlanes != 3) {
      vsapi->freeNode(node);
      delete d;
      vsapi->mapSetError(out, PKG_NS ": ToRGB needs a 3-plane YUV source");
      return;
    }
    d->subX = svi.format.subSamplingW;
    d->subY = svi.format.subSamplingH;
    // 输出用 VS 的浮点 RGB（RGBS）：VS 没有整数平面 RGB，浮点平面正好也是 VFG 内部用的量纲。
    d->vi.format = {};
    d->vi.format.colorFamily = cfRGB;
    d->vi.format.sampleType = stFloat;
    d->vi.format.bitsPerSample = 32;
    d->vi.format.bytesPerSample = 4;
    d->vi.format.numPlanes = 3;
    d->vi.width = svi.width;
    d->vi.height = svi.height;
    d->vi.numFrames = svi.numFrames;
    d->vi.fpsNum = svi.fpsNum;
    d->vi.fpsDen = svi.fpsDen;
  } else if (mode == Mode::FromRgb) {
    if (svi.format.colorFamily != cfRGB || svi.format.numPlanes != 3) {
      vsapi->freeNode(node);
      delete d;
      vsapi->mapSetError(out, PKG_NS ": FromRGB needs a 3-plane RGB source");
      return;
    }
    // subsampling: 1=4:2:0 2=4:2:2 0=4:4:4
    const int ss = mapInt(in, vsapi, "subsampling", 1);
    const int depth = mapInt(in, vsapi, "depth", 8);
    d->subX = ss == 0 ? 0 : 1;
    d->subY = ss == 1 ? 1 : 0;
    d->vi.format = {};
    d->vi.format.colorFamily = cfYUV;
    d->vi.format.sampleType = stInteger;
    d->vi.format.bitsPerSample = depth;
    d->vi.format.bytesPerSample = depth > 8 ? 2 : 1;
    d->vi.format.subSamplingW = d->subX;
    d->vi.format.subSamplingH = d->subY;
    d->vi.format.numPlanes = 3;
    d->vi.width = svi.width;
    d->vi.height = svi.height;
    d->vi.numFrames = svi.numFrames;
    d->vi.fpsNum = svi.fpsNum;
    d->vi.fpsDen = svi.fpsDen;
  } else if (mode == Mode::Scene) {
    // 切镜/重复帧检测只吃平面 YUV：scene_measure 读亮度平面，RGB 源请先转 YUV。
    if (svi.format.colorFamily != cfYUV || svi.format.numPlanes != 3) {
      vsapi->freeNode(node);
      delete d;
      vsapi->mapSetError(out, PKG_NS ": Scene needs a 3-plane YUV source");
      return;
    }
    d->subX = svi.format.subSamplingW;
    d->subY = svi.format.subSamplingH;
    d->vi = svi;  // 帧数与格式都不变，只加属性
    d->sceneThreshold = mapFloat(in, vsapi, "scene_threshold", 0.12f);
  } else if (mode == Mode::Cadence || mode == Mode::Detect) {
    // 一拍二 / 一拍三检测（Detect 同时写切镜属性）同样只吃平面 YUV。
    if (svi.format.colorFamily != cfYUV || svi.format.numPlanes != 3) {
      vsapi->freeNode(node);
      delete d;
      vsapi->mapSetError(out, mode == Mode::Detect ? PKG_NS ": Detect needs a 3-plane YUV source"
                                                    : PKG_NS ": Cadence needs a 3-plane YUV source");
      return;
    }
    d->subX = svi.format.subSamplingW;
    d->subY = svi.format.subSamplingH;
    d->vi = svi;
    d->cadenceThreshold = mapFloat(in, vsapi, "cadence_threshold", 0.005f);
    if (d->cadenceThreshold < 0.0f) d->cadenceThreshold = 0.0f;
    if (d->cadenceThreshold > 1.0f) d->cadenceThreshold = 1.0f;
    if (mode == Mode::Detect) d->sceneThreshold = mapFloat(in, vsapi, "scene_threshold", 0.12f);
  } else {
    if (svi.format.colorFamily != cfYUV || svi.format.numPlanes != 3) {
      vsapi->freeNode(node);
      delete d;
      vsapi->mapSetError(out, PKG_NS ": Interp needs a 3-plane YUV source");
      return;
    }
    d->subX = svi.format.subSamplingW;
    d->subY = svi.format.subSamplingH;
    d->vi = svi;
    if (svi.numFrames > 0) d->vi.numFrames = svi.numFrames * 2 - 1;

    fg::Config cfg;
    cfg.width = svi.width;
    cfg.height = svi.height;
    cfg.engine = fg::Engine::Vfg;
    cfg.proxyDir = vsgpu::moduleDirectory(g_self) + L"\\vfg";
    cfg.log = std::getenv("VSGPU_DEBUG") != nullptr;
    std::string serr;
    d->session = vfg::VfgSession::acquire(cfg, serr);
    if (!d->session) {
      vsapi->freeNode(node);
      delete d;
      vsapi->mapSetError(out, (std::string(PKG_NS ": ") + serr).c_str());
      return;
    }
    if (!d->session->prepare(serr)) {
      vsapi->freeNode(node);
      delete d;
      vsapi->mapSetError(out, (std::string(PKG_NS ": prepare failed: ") + serr).c_str());
      return;
    }
    d->eightBit = d->session->eightBit();
  }

  std::string error;
  if (!initCuda(*d, error))
    snprintf(d->initError, sizeof d->initError, PKG_NS ": %s", error.c_str());

  VSFilterDependency deps[1] = {
      {node, (mode == Mode::Scene || mode == Mode::Cadence || mode == Mode::Detect) ? rpGeneral
                                                                                     : rpStrictSpatial}};
  const char* name = mode == Mode::Copy     ? PKG_NS ".Copy"
                     : mode == Mode::ToRgb  ? PKG_NS ".ToRGB"
                     : mode == Mode::FromRgb ? PKG_NS ".FromRGB"
                     : mode == Mode::Scene  ? PKG_NS ".Scene"
                     : mode == Mode::Cadence ? PKG_NS ".Cadence"
                     : mode == Mode::Detect  ? PKG_NS ".Detect"
                                             : PKG_NS ".Interp";
  VSFilterGetFrame get = mode == Mode::Interp ? getFrameInterp
                          : mode == Mode::Scene ? getFrameScene
                          : (mode == Mode::Cadence || mode == Mode::Detect) ? getFrameCadence
                                                                           : getFrame;
  const VSFilterMode filterMode =
      (mode == Mode::Scene || mode == Mode::Cadence || mode == Mode::Detect) ? fmUnordered
                                                                             : fmParallel;
  VSNode* outNode = vsapi->createVideoFilterEx2(name, &d->vi, get, freeFilter, filterMode,
                                                ffGPUOutput, deps, 1, d, core);

  if (!outNode) {
    vsapi->freeNode(node);
    delete d;
    vsapi->mapSetError(out, PKG_NS ": createVideoFilterEx2 failed");
    return;
  }
  vsapi->mapSetNode(out, "clip", outNode, 0);
}

void VS_CC createCopy(const VSMap* in, VSMap* out, void*, VSCore* core, const VSAPI* vsapi) {
  createCommon(in, out, Mode::Copy, core, vsapi);
}

void VS_CC createToRgb(const VSMap* in, VSMap* out, void*, VSCore* core, const VSAPI* vsapi) {
  createCommon(in, out, Mode::ToRgb, core, vsapi);
}

void VS_CC createFromRgb(const VSMap* in, VSMap* out, void*, VSCore* core, const VSAPI* vsapi) {
  createCommon(in, out, Mode::FromRgb, core, vsapi);
}

void VS_CC createInterp(const VSMap* in, VSMap* out, void*, VSCore* core, const VSAPI* vsapi) {
  createCommon(in, out, Mode::Interp, core, vsapi);
}

void VS_CC createScene(const VSMap* in, VSMap* out, void*, VSCore* core, const VSAPI* vsapi) {
  createCommon(in, out, Mode::Scene, core, vsapi);
}

void VS_CC createCadence(const VSMap* in, VSMap* out, void*, VSCore* core, const VSAPI* vsapi) {
  createCommon(in, out, Mode::Cadence, core, vsapi);
}

void VS_CC createDetect(const VSMap* in, VSMap* out, void*, VSCore* core, const VSAPI* vsapi) {
  createCommon(in, out, Mode::Detect, core, vsapi);
}

}  // namespace

VS_EXTERNAL_API(void) VapourSynthPluginInit2(VSPlugin* plugin, const VSPLUGINAPI* vspapi) {
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                     reinterpret_cast<LPCWSTR>(&VapourSynthPluginInit2), &g_self);
  const int coreApi = vspapi->getAPIVersion();
  const int apiVersion =
      coreApi < VAPOURSYNTH_API_VERSION ? coreApi : VAPOURSYNTH_API_VERSION;
  vspapi->configPlugin("com.example.vsgpucopy", PKG_NS, "VS R82 GPU zero-copy pilot",
                       VS_MAKE_VERSION(1, 1), apiVersion, 0, plugin);
  vspapi->registerFunction("Copy", "clip:vnode:gpu;", "clip:vnode:gpu;", createCopy, nullptr,
                           plugin);
  vspapi->registerFunction("ToRGB", "clip:vnode:gpu;matrix:int:opt;", "clip:vnode:gpu;", createToRgb,
                           nullptr, plugin);
  vspapi->registerFunction("Interp", "clip:vnode:gpu;", "clip:vnode:gpu;", createInterp, nullptr,
                           plugin);
  vspapi->registerFunction("FromRGB",
                           "clip:vnode:gpu;subsampling:int:opt;depth:int:opt;matrix:int:opt;",
                           "clip:vnode:gpu;", createFromRgb, nullptr, plugin);
  // 切镜检测：不改帧数与格式，只往帧属性写 _SceneChangeNext。
  vspapi->registerFunction("Scene", "clip:vnode:gpu;scene_threshold:float:opt;",
                           "clip:vnode:gpu;", createScene, nullptr, plugin);
  // 一拍二 / 一拍三检测：只写 _CadenceStart / _CadenceRun，帧数与像素不变。
  vspapi->registerFunction("Cadence", "clip:vnode:gpu;cadence_threshold:float:opt;",
                           "clip:vnode:gpu;", createCadence, nullptr, plugin);
  // 合并检测：一次测量同时写切镜与节奏属性，替代 Scene + Cadence 两个节点。
  vspapi->registerFunction("Detect",
                           "clip:vnode:gpu;scene_threshold:float:opt;cadence_threshold:float:opt;",
                           "clip:vnode:gpu;", createDetect, nullptr, plugin);
}
