// NVIDIA Video Frame Generation (Video Effects SDK 1.3) as a VapourSynth frame-interpolation backend.
//
// Three pieces live here:
//   1. a minimal CUDA *driver API* loader (nvcuda.dll via GetProcAddress, so the build needs no CUDA SDK),
//   2. the sm_89 -> sm_86 unlock: the model DLL's own IAT is rewritten so it asks the driver for the wrong
//      architecture (8.6 reported as 8.9) and loads Ada SASS on Ampere,
//   3. the effect's session: two source surfaces, one destination surface, a pinned staging buffer, and a
//      time position per run.
//
// Everything CPU-side is packed R10G10B10A2, matching what the effect likes (RGBA8 is the other accepted
// format; 10 bits keeps the float input from quantising to 8).

#include "common/fg_debug_log.h"
#include "common/cpu_schedule.h"
#include "engines/vfg/vfg_session.h"
#include "common/row_pack.h"
#include "common/yuv.h"
#include "engines/vfg/vfg_internal.h"
#include "common/fg_log.h"

#include <windows.h>
#include <dxgi.h>

#include <immintrin.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

// ---------------------------------------------------------------- CUDA driver API (subset)
namespace vfg {
namespace {

// The VFG effect operates in the code-value domain (PQ stays PQ); linearising here makes the
// generated frame come out too dark. The linear-light path is DLSS-only until the effect exposes
// a linear input mode.

using CUresult = int;
using CUdevice = int;
using CUcontext = void*;
using CUmodule = void*;
using CUstream = void*;
using CUevent = void*;
using CUdeviceptr = unsigned long long;

// The descriptor NVCVImage.dll fills in for one image (64 bytes, pixels at offset 32). Field for field what
// Video Effects 1.3 expects; see NativeNvVfx / nvvfg in SmoothMyVideo for the same layout.
struct VfgImage {
  unsigned width, height;
  int pitch;
  int pixelFormat, componentType;
  unsigned char pixelBytes, componentBytes, numComponents, planar, gpuMem, colorspace, reserved[2];
  void* pixels;
  void* deletePtr;
  void (*deleteProc)(void*);
  unsigned long long bufferBytes;
};
static_assert(sizeof(VfgImage) == 64 && offsetof(VfgImage, pixels) == 32, "NVCVImage image descriptor");

constexpr int kVfgRgba = 6, kVfgU8 = 1, kVfgRgb10a2 = 13, kVfgP32 = 11;
constexpr unsigned kVfgInterleaved = 0, kVfgCuda = 1;
// The model ships two weights sets: the high tier and a smaller one (the DLL calls it small/medium) that
// also has fp8 kernels. Mode picks the tier: 0 low, 1 medium, 2 high. Medium is the SDK's own default.
constexpr unsigned kVfgModeMedium = 1;
constexpr unsigned kVfgModeHigh = 2;
// Free VRAM left untouched before another lane is added (measured lane costs are 546 MiB at 1080p
// medium and 1574 MiB at 4K, so this is a safety margin only).
constexpr size_t kLaneVramMargin = 256ull * 1024 * 1024;

// NvCVImage.dll's descriptor setup: 9 arguments, no explicit component count (the DLL derives it).
using PfnImageInit = int (*)(VfgImage*, unsigned, unsigned, int, void*, int, int, unsigned, unsigned);
using PfnErrorString = const char* (*)(int);
using PfnCreate = int (*)(const char*, void**);
using PfnDestroy = void (*)(void*);
using PfnSetU32 = int (*)(void*, const char*, unsigned);
using PfnSetF32 = int (*)(void*, const char*, float);
using PfnSetImage = int (*)(void*, const char*, VfgImage*);
using PfnSetStream = int (*)(void*, const char*, CUstream);
using PfnLoad = int (*)(void*);
using PfnRun = int (*)(void*, int);

struct CudaApi {
  HMODULE lib = nullptr;

  // "_v2" is the symbol every driver since CUDA 4 exports; fall back to the unversioned name just in case.
  template <typename T>
  bool get(T& fn, const char* name, const char* alt = nullptr) {
    const FARPROC p = GetProcAddress(lib, name);
    fn = reinterpret_cast<T>(p ? p : (alt ? GetProcAddress(lib, alt) : nullptr));
    return fn != nullptr;
  }

  int (*init_)(unsigned) = nullptr;
  int (*deviceGetCount)(int*) = nullptr;
  int (*deviceGet)(CUdevice*, int) = nullptr;
  int (*deviceGetName)(char*, int, CUdevice) = nullptr;
  int (*deviceGetLuid)(char*, unsigned*, CUdevice) = nullptr;
  int (*ctxCreate)(CUcontext*, unsigned, CUdevice) = nullptr;
  // Interop lane (the native-filter bridge): a context bound to the bridge's D3D11 device, which is what
  // cuGraphicsD3D11RegisterResource requires. Plain cuCtxCreate rejects every texture with
  // CUDA_ERROR_INVALID_HANDLE (test/probe/vfgintexop.cpp).
  int (*d3d11CtxCreate)(CUcontext*, CUdevice, unsigned, void*) = nullptr;
  int (*ctxDestroy)(CUcontext) = nullptr;
  int (*ctxPushCurrent)(CUcontext) = nullptr;
  int (*ctxPopCurrent)(CUcontext*) = nullptr;
  int (*memAlloc)(CUdeviceptr*, size_t) = nullptr;
  int (*memFree)(CUdeviceptr) = nullptr;
  int (*memAllocHost)(void**, size_t) = nullptr;
  int (*memFreeHost)(void*) = nullptr;
  int (*memcpyHtoDAsync)(CUdeviceptr, const void*, size_t, CUstream) = nullptr;
  int (*memcpyDtoHAsync)(void*, CUdeviceptr, size_t, CUstream) = nullptr;
  int (*streamCreate)(CUstream*, unsigned) = nullptr;
  int (*streamDestroy)(CUstream) = nullptr;
  int (*streamSynchronize)(CUstream) = nullptr;
  int (*streamWaitEvent)(CUstream, CUevent, unsigned) = nullptr;
  int (*eventCreate)(CUevent*, unsigned) = nullptr;
  int (*eventRecord)(CUevent, CUstream) = nullptr;
  int (*eventSynchronize)(CUevent) = nullptr;
  int (*eventDestroy)(CUevent) = nullptr;
  int (*memGetInfo)(size_t*, size_t*) = nullptr;
  int (*getErrorName)(int, const char**) = nullptr;
  int (*deviceGetAttribute)(int*, int, CUdevice) = nullptr;
  // Cross-context sharing of one device allocation (the two source surfaces every lane reads). CUDA IPC is not
  // usable here: on Windows/WDDM cuIpcOpenMemHandle fails with CUDA_ERROR_INVALID_VALUE even in the context that
  // exported the handle, so the pair is allocated as managed memory instead, which any context on the device can
  // address. Managed memory is opt-in only: see createLane() for why the default is now plain device memory.
  int (*memAllocManaged)(CUdeviceptr*, size_t, unsigned) = nullptr;

  bool load(std::string& error) {
    if (lib)
      return true;
    lib = LoadLibraryW(L"nvcuda.dll");
    if (!lib) {
      error = "nvcuda.dll did not load (is the NVIDIA driver installed?)";
      return false;
    }
    bool ok = true;
    ok &= get(init_, "cuInit");
    ok &= get(deviceGetCount, "cuDeviceGetCount");
    ok &= get(deviceGet, "cuDeviceGet");
    ok &= get(deviceGetName, "cuDeviceGetName");
    ok &= get(deviceGetLuid, "cuDeviceGetLuid");
    ok &= get(ctxCreate, "cuCtxCreate_v2", "cuCtxCreate");
    get(d3d11CtxCreate, "cuD3D11CtxCreate_v2", "cuD3D11CtxCreate");  // only the bridge lane needs it
    ok &= get(ctxDestroy, "cuCtxDestroy_v2", "cuCtxDestroy");
    ok &= get(ctxPushCurrent, "cuCtxPushCurrent_v2", "cuCtxPushCurrent");
    ok &= get(ctxPopCurrent, "cuCtxPopCurrent_v2", "cuCtxPopCurrent");
    ok &= get(memAlloc, "cuMemAlloc_v2", "cuMemAlloc");
    ok &= get(memFree, "cuMemFree_v2", "cuMemFree");
    ok &= get(memAllocHost, "cuMemAllocHost_v2", "cuMemAllocHost");
    ok &= get(memFreeHost, "cuMemFreeHost");
    ok &= get(memcpyHtoDAsync, "cuMemcpyHtoDAsync_v2", "cuMemcpyHtoDAsync");
    ok &= get(memcpyDtoHAsync, "cuMemcpyDtoHAsync_v2", "cuMemcpyDtoHAsync");
    ok &= get(streamCreate, "cuStreamCreate");
    ok &= get(streamDestroy, "cuStreamDestroy_v2", "cuStreamDestroy");
    ok &= get(streamSynchronize, "cuStreamSynchronize");
    ok &= get(streamWaitEvent, "cuStreamWaitEvent");
    ok &= get(eventCreate, "cuEventCreate");
    ok &= get(eventRecord, "cuEventRecord");
    ok &= get(eventSynchronize, "cuEventSynchronize");
    ok &= get(eventDestroy, "cuEventDestroy_v2", "cuEventDestroy");
    ok &= get(memGetInfo, "cuMemGetInfo_v2", "cuMemGetInfo");
    ok &= get(getErrorName, "cuGetErrorName");
    // Optional: only consulted when the managed-memory path is asked for. A driver without it simply
    // reports 0 (no concurrent managed access) rather than failing to load.
    get(deviceGetAttribute, "cuDeviceGetAttribute");
    if (!ok) {
      error = "nvcuda.dll is missing one of the driver entry points this plugin needs";
      return false;
    }
    return true;
  }

  const char* errorName(int rc) {
    const char* name = nullptr;
    return (getErrorName && getErrorName(rc, &name) == 0 && name) ? name : "CUDA error";
  }
};

// ---------------------------------------------------------------- the effect's DLLs
struct NvVfxApi {
  HMODULE image = nullptr, effects = nullptr, model = nullptr;
  PfnImageInit imageInit = nullptr;
  PfnErrorString errorString = nullptr;
  PfnCreate create = nullptr;
  PfnDestroy destroy = nullptr;
  PfnSetU32 setU32 = nullptr;
  PfnSetF32 setF32 = nullptr;
  int (*getF32)(void*, const char*, float*) = nullptr;
  PfnSetImage setImage = nullptr;
  PfnSetStream setStream = nullptr;
  PfnLoad load = nullptr;
  PfnRun run = nullptr;

  // The three DLLs come from one folder and must resolve each other from there, hence ALTERED_SEARCH_PATH.
  // The model is instrumented as soon as it is mapped, i.e. before NvVFX_Load touches a kernel.
  bool open(const std::wstring& dir, std::string& error) {
    if (effects)
      return true;
    struct Item {
      const wchar_t* name;
      HMODULE* out;
    } items[] = {{L"NVCVImage.dll", &image},
                 {L"NVVideoEffects.dll", &effects},
                 {L"nvVFXVideoFrameGeneration.dll", &model}};
    for (const Item& item : items) {
      const std::wstring path = dir + L"\\" + item.name;
      *item.out = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
      if (!*item.out) {
        error = "NVIDIA Video Frame Generation: ";
        error += "a DLL did not load from the engine folder (error " + std::to_string(GetLastError()) + ")";
        return false;
      }
    }
    if (patchIat(model) == 0) {
      error = "NVIDIA Video Frame Generation: the model DLL does not import nvcuda.dll as expected";
      return false;
    }
    imageInit = reinterpret_cast<PfnImageInit>(GetProcAddress(image, "NvCVImage_Init"));
    errorString = reinterpret_cast<PfnErrorString>(GetProcAddress(image, "NvCV_GetErrorStringFromCode"));
    create = reinterpret_cast<PfnCreate>(GetProcAddress(effects, "NvVFX_CreateEffect"));
    destroy = reinterpret_cast<PfnDestroy>(GetProcAddress(effects, "NvVFX_DestroyEffect"));
    setU32 = reinterpret_cast<PfnSetU32>(GetProcAddress(effects, "NvVFX_SetU32"));
    setF32 = reinterpret_cast<PfnSetF32>(GetProcAddress(effects, "NvVFX_SetF32"));
    getF32 = reinterpret_cast<int (*)(void*, const char*, float*)>(GetProcAddress(effects, "NvVFX_GetF32"));
    setImage = reinterpret_cast<PfnSetImage>(GetProcAddress(effects, "NvVFX_SetImage"));
    setStream = reinterpret_cast<PfnSetStream>(GetProcAddress(effects, "NvVFX_SetCudaStream"));
    load = reinterpret_cast<PfnLoad>(GetProcAddress(effects, "NvVFX_Load"));
    run = reinterpret_cast<PfnRun>(GetProcAddress(effects, "NvVFX_Run"));
    if (!imageInit || !errorString || !create || !destroy || !setU32 || !setF32 || !setImage || !setStream ||
        !load || !run) {
      error = "NVIDIA Video Frame Generation: NVVideoEffects.dll is missing an entry point";
      return false;
    }
    return true;
  }

  const char* why(int rc) const { return errorString ? errorString(rc) : "unknown status"; }
};

double nowMs() {
  using clock = std::chrono::steady_clock;
  static const clock::time_point start = clock::now();
  return std::chrono::duration<double, std::milli>(clock::now() - start).count();
}

// ---------------------------------------------------------------- one context, one effect
struct Effect {
  NvVfxApi& api;
  void* handle = nullptr;

  bool step(int rc, const char* what, std::string& error) const {
    if (rc == 0)
      return true;
    error = std::string("NVIDIA Video Frame Generation: ") + what + " (" + api.why(rc) + ", status " +
            std::to_string(rc) + ")";
    return false;
  }
};

// DXGI adapter LUID for index, so gpu= picks the same card as the NGX-backed plugins do.
bool adapterLuid(int index, unsigned char luid[8]) {
  HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
  if (!dxgi)
    return false;
  using CreateFn = HRESULT(WINAPI*)(REFIID, void**);
  auto create = reinterpret_cast<CreateFn>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
  if (!create)
    return false;
  IDXGIFactory1* factory = nullptr;
  bool ok = false;
  if (SUCCEEDED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) && factory) {
    IDXGIAdapter1* adapter = nullptr;
    if (SUCCEEDED(factory->EnumAdapters1(static_cast<UINT>(index), &adapter)) && adapter) {
      DXGI_ADAPTER_DESC1 desc{};
      if (SUCCEEDED(adapter->GetDesc1(&desc))) {
        memcpy(luid, &desc.AdapterLuid, 8);
        ok = true;
      }
      adapter->Release();
    }
    factory->Release();
  }
  return ok;
}

}  // namespace

// ---------------------------------------------------------------- session
struct VfgSession::Impl : fg::HostSession {
  Config config;
  CudaApi cuda;
  NvVfxApi nvf;

  // One context, one stream and one effect for the whole session. The SDK decides that a pair is new
  // from the source images being re-bound, not from the context: bind SrcImage0/SrcImage1 once per pair,
  // then pick each in-between with FrameIndex (FrameMultiplier = count+1). The old design re-bound the
  // images on every run, which the SDK read as a new pair, so it needed one context per in-between.
  // Measured with test/probe/vfgctxprobe.cpp: the two paths give bit-identical frames; see
  // docs/benchmark/vfg-single-context-2026-12-02.md.
  struct Lane {
    CUcontext ctx = nullptr;
    CUstream stream = nullptr;
    // CPU batch path copies finished outputs back on this stream instead of `stream`: run + copy back on
    // one stream serialised the 33 MB DtoH against the next run. `runDone[i]` is recorded on `stream`
    // after run i, the copy stream waits for it, copies dst[i] and records `done[i]` there.
    CUstream copyStream = nullptr;
    void* effect = nullptr;
    EffectReuse* reuse = nullptr;  // prefix-reuse state for this effect (vfg_reuse.cpp)
    CUdeviceptr src[2] = {};    // this lane's source surfaces (device memory; see createLane)
    CUdeviceptr dst[8] = {};    // one output surface per in-between (count is at most 7)
    CUevent done[8] = {};       // one event per in-between: serve i waits for frame i, not for the whole stream
    CUevent runDone[8] = {};    // run i finished on `stream`, its copy on `copyStream` may start
    // 设备路径自己的一套事件，不与 done[] 混用：done[i] 在 CPU batch 路径里是"run + D2H 拷回"完成后记的
    // （issue() 在 memcpyDtoHAsync 之后 record，tween() 再 eventSynchronize 它才 unpack），设备路径只在 run
    // 之后记，两套语义共用一个数组会互相把对方的完成点提前。outDone[i] = 设备路径 dst[i] 的 run 完成；
    // outRead[i] = 消费方读完 dst[i]（滤镜的拷贝内核之后在自己的流上 record），重写该槽前的排序依据。
    CUevent outDone[8] = {};
    CUevent outRead[8] = {};
    bool outDoneKnown[8] = {};  // outDone[i] 是否已被 record 过（同上：未记录的事件不拿去等）
    bool outReadKnown[8] = {};  // 同上，消费方的读事件
    unsigned outCount = 0;      // 最近一次设备提交用掉的槽数（0 表示还没提交过）
    VfgImage imgSrc[2], imgDst[8];  // descriptors stay alive for as long as the effect can read them

    // ---- per-lane host/upload state (multi-lane: each lane uploads into its own src[2]) ----
    // Both sources are read by the same context, so a plain device allocation is what createLane() makes.
    // (They were CU_MEM_ATTACH_GLOBAL managed memory, which freezes a WDDM desktop that lacks concurrent
    // managed access; VFG_MANAGED=1 restores that allocation for A/B runs.)
    int64_t sharedIndex[2] = {-1, -1};  // frame currently held by src[0] / src[1]
    int sharedNext = 0;
    // One event per session-shared packed host slot: the end of THIS lane's HtoD that read that slot.
    // upload() leaves its copy in flight (the run reads the surface on the same stream); the shared
    // packed slot (Impl::packed) is only overwritten once every lane that read it has recorded its
    // event and that event has been synchronized (see obtainPacked()).
    CUevent packedDone[2] = {};
    bool packedDoneKnown[2] = {};
    unsigned* hostOut = nullptr;
    // The in-betweens of a pair are issued as a pipeline: the first call of a pair binds it once and starts
    // the first in-between; every later call waits for its own frame's event, issues the next one and then
    // unpacks. That overlap measured 26% on medium and 7% on high at 1080p (docs/engines.md). VFG_BATCH=0
    // turns it off for A/B runs.
    int64_t batchPair = -1;
    unsigned batchCount = 0;
    unsigned pairCount = 0;             // count of the pair currently bound to the effect
    std::vector<unsigned*> batchHost;   // one pinned frameBytes slot per in-between, allocated on first use
    int batchA = -1;                    // source slots of the pair in this lane's cache
    int batchB = -1;
    // Multi-lane (impl->lanes > 1, CPU path only): which in-between indices (0-based counting order) this
    // lane serves, and how many of them it has issued so far. The batch pipeline above stays the
    // single-lane (lanes == 1) path; lanes > 1 uses this queue instead.
    std::vector<unsigned> queue;
    unsigned nextIssue = 0;
  };

  // laneList[0] is the lane every device/resident path uses; lanes > 1 only adds streams for the CPU
  // generate()/tween() path (lanes <= impl->lanes is created lazily: 1 for the default, impl->lanes
  // when lanes > 1 so the first pair already runs all of them).
  std::vector<std::unique_ptr<Lane>> laneList;
  bool lanesBuilt = false;
  size_t frameBytes = 0;  // w*h*4; kept on the session since allocate() computes it once
  // ---- session-shared packed host buffers: one 2 x frameBytes pinned pair for every lane ----
  // The RGB10A2 packing (parallelRows: YUV->RGB->10-bit pack) is the most expensive host-side step of
  // bindPair(); sharing the packed bytes means a pair is packed once and every lane only copies it to
  // its own src[slot] with cuMemcpyHtoDAsync. The cache key is the frame index plus its ColorFormat.
  unsigned* packed = nullptr;       // 2 x frameBytes, pinned by ensureLane(), freed by ~Impl
  int64_t packedIndex[2] = {-1, -1};
  fg::ColorFormat packedFormat[2] = {};
  int packedNext = 0;
  // The two shared source surfaces used to live on Impl; in multi-lane they belong to each lane
  // (Lane::src / sharedIndex / batchHost ...), while the packed host bytes are session-shared here.
  // Everything below this point is session-wide.
  Lane& lane0() { return *laneList[0]; }
  bool batch = true;  // VFG_BATCH=0 turns the pair pipeline off for A/B runs (acquire reads it)
  // Single-lane batch CPU path goes through the shared host scheduler (common/cpu_schedule.h):
  // HostScheduler splits pair prepare / submit / wait / unpack across two in-flight slots. The
  // scheduler owns its ring state; hostCount/hostSlotPending map the slots onto lane0's
  // dst[slot]/batchHost[slot]/done[slot]. cpuHostTouched is set once the scheduler has used lane0
  // and is cleared by hostDrain, so teardown/newStream/tweenDevice only drain when needed.
  fg::HostScheduler scheduler;
  unsigned hostCount = 0;
  bool hostSlotPending[fg::kHostSlots] = {};
  bool cpuHostTouched = false;
  // Set for the native-filter bridge: the lane's context is a D3D11 interop one
  CUdevice device = 0;
  void* d3d11Device = nullptr;

  std::mutex lock;
  std::atomic<uint64_t> nextStream{1};
  bool verbose = false;
  bool eightBit = false;  // RGBA8 instead of RGB10A2 (the SDR path SmoothMyVideo uses for file renders)
  unsigned mode = kVfgModeMedium;  // model tier: 0 low, 1 medium, 2 high (mode= and VFG_MODE override)
  // Lanes on the CPU interpolation path (lanes= and VFG_LANES override). 1 = the single-lane default;
  // lanes > 1 runs the pair's in-betweens across that many lanes (see tweenMulti).
  // Kept apart from config.lanes: acquire() compares the caller's config for reuse, and an env
  // override must not make the same caller look like a different shape on every seek.
  int lanes = 1;
  bool timing = false;           // print a per-in-between breakdown on stderr (VFG_TIMING)
  bool diag = false;             // also unpack twice, to separate the kernel from a cold frame buffer (VFG_DIAG)

  ~Impl() {
    // A scheduler pass may still hold prefetched work on lane 0; retire it before the lanes are torn down.
    if (cpuHostTouched)
      scheduler.reset(*this);
    // Every lane created gets its own context/stream/effect/allocation torn down here, in creation order.
    for (size_t li = 0; li < laneList.size(); li++) {
      auto& lp = laneList[li];
      if (!lp)
        continue;
      Lane& l = *lp;
      CUcontext prev = nullptr;
      cuda.ctxPushCurrent(l.ctx);
      // cuMemFree wants no access in flight and cuStreamDestroy silently drops pending work, so both
      // streams are drained first: a batched pair can still have its last runs and copies queued here.
      // The effect and events are destroyed only after the drain: copyStream may still be waiting on a
      // runDone event and runs may still be reading the effect.
      if (l.stream)
        cuda.streamSynchronize(l.stream);
      if (l.copyStream)
        cuda.streamSynchronize(l.copyStream);
      if (l.effect && nvf.destroy)
        nvf.destroy(l.effect);
      // Prefix-reuse shadow buffer: the streams are drained and the effect is gone, the lane's
      // context is still current, so freeing it here is safe.
      if (l.reuse) {
        reuseDestroy(l.reuse);
        l.reuse = nullptr;
      }
      for (auto& ev : l.done)
        if (ev)
          cuda.eventDestroy(ev);
      for (auto& ev : l.runDone)
        if (ev)
          cuda.eventDestroy(ev);
      for (auto& ev : l.outDone)
        if (ev)
          cuda.eventDestroy(ev);
      for (auto& ev : l.outRead)
        if (ev)
          cuda.eventDestroy(ev);
      if (l.stream)
        cuda.streamDestroy(l.stream);
      if (l.copyStream)
        cuda.streamDestroy(l.copyStream);
      for (auto d : l.dst)
        if (d)
          cuda.memFree(d);
      // The source surfaces and the pinned staging were allocated in this lane's context.
      for (auto& s : l.src)
        if (s)
          cuda.memFree(s);
      // The session-shared packed host buffer was pinned in lane 0's context (see ensureLane()).
      if (li == 0 && packed) {
        cuda.memFreeHost(packed);
        packed = nullptr;
      }
      if (l.hostOut)
        cuda.memFreeHost(l.hostOut);
      for (auto& slot : l.batchHost)
        if (slot)
          cuda.memFreeHost(slot);
      for (auto& ev : l.packedDone)
        if (ev)
          cuda.eventDestroy(ev);
      cuda.ctxPopCurrent(&prev);
      cuda.ctxDestroy(l.ctx);
    }
    laneList.clear();
  }

  // Pick the CUDA device behind the requested DXGI adapter; fall back to the first one.
  bool makeContext(std::string& error) {
    unsigned char want[8] = {};
    const bool haveLuid = adapterLuid(config.adapterIndex, want);
    int count = 0;
    if (cuda.init_(0) != 0 || cuda.deviceGetCount(&count) != 0 || count <= 0) {
      error = "NVIDIA Video Frame Generation: no CUDA device";
      return false;
    }
    int chosen = 0;
    for (int i = 0; i < count && haveLuid; i++) {
      CUdevice dev = 0;
      char luid[8] = {};
      unsigned nodeMask = 0;
      if (cuda.deviceGet(&dev, i) != 0)
        continue;
      if (cuda.deviceGetLuid(luid, &nodeMask, dev) != 0)
        continue;
      if (memcmp(luid, want, 8) == 0) {
        chosen = i;
        break;
      }
    }
    CUdevice dev = 0;
    if (cuda.deviceGet(&dev, chosen) != 0) {
      error = "NVIDIA Video Frame Generation: CUDA device enumeration failed";
      return false;
    }
    device = dev;
    if (verbose) {
      char name[256] = {};
      cuda.deviceGetName(name, sizeof(name), dev);
      FGLOG_I("vvfg", "cuda device %d: %s", chosen, name);
    }
    return true;
  }

  // One lane = one context, one stream, one effect and its own source/output surfaces. Created
  // lazily and kept for the session's life. FrameMultiplier and FrameIndex are set per pair/frame
  // by bindPair() and issue(), not here.
  bool createLane(Lane& l, std::string& error) {
    const double t0 = nowMs();
    const auto lap = [&](const char* what) {
      if (timing)
        FGLOG_I("vvfg", "load %-11s %6.1f ms", what, nowMs() - t0);
    };
    if (d3d11Device) {
      if (!cuda.d3d11CtxCreate) {
        error = "NVIDIA Video Frame Generation: this driver has no CUDA/D3D11 interop";
        return false;
      }
      if (cuda.d3d11CtxCreate(&l.ctx, device, 0, d3d11Device) != 0) {
        error = "NVIDIA Video Frame Generation: could not create the CUDA/D3D11 interop context";
        return false;
      }
    } else if (cuda.ctxCreate(&l.ctx, 0, device) != 0) {
      error = "NVIDIA Video Frame Generation: could not create a CUDA context";
      return false;
    }
    lap("context");
    // ctxCreate leaves the new context current, so everything below lands in it.
    // failPop puts the thread's current context back when something below fails: acquire() only sees
    // false and destroys the Impl, which would otherwise leave this thread pointing at a context it
    // no longer owns (harmless on the plain CUDA path, a dangling push in the bridge one).
    const auto failPop = [&](const char* why) {
      error = why;
      CUcontext popped = nullptr;
      cuda.ctxPopCurrent(&popped);
      return false;
    };
    if (cuda.streamCreate(&l.stream, 0) != 0)
      return failPop("NVIDIA Video Frame Generation: a CUDA stream could not be created");
    if (cuda.streamCreate(&l.copyStream, 0) != 0)
      return failPop("NVIDIA Video Frame Generation: a CUDA copy stream could not be created");
    for (auto& ev : l.runDone)
      if (cuda.eventCreate(&ev, 0) != 0)
        return failPop("NVIDIA Video Frame Generation: a run-completion event could not be created");
    if (cuda.memAllocHost(reinterpret_cast<void**>(&l.hostOut), frameBytes) != 0)
      return failPop("NVIDIA Video Frame Generation: could not pin host memory");
    for (int i = 0; i < 2; i++) {
      if (cuda.eventCreate(&l.packedDone[i], 0) != 0)
        return failPop("NVIDIA Video Frame Generation: could not create a packed-buffer event");
    }
    lap("pinned");
    Effect eff{nvf};
    if (!eff.step(nvf.create("VideoFrameGeneration", &l.effect), "the effect's create", error)) {
      l.effect = nullptr;
      return false;
    }
    lap("create");
    const unsigned w = config.width, h = config.height;
    // Prefix reuse state: created before the load so the load bracket can record the model's
    // scratch allocations (vfg_reuse.cpp).
    l.reuse = reuseCreate(mode, w, h);
    bool loaded = eff.step(nvf.setStream(l.effect, "CudaStream", l.stream), "the stream", error) &&
                  eff.step(nvf.setU32(l.effect, "InputWidth", w), "the width", error) &&
                  eff.step(nvf.setU32(l.effect, "InputHeight", h), "the height", error) &&
                  eff.step(nvf.setU32(l.effect, "Mode", mode), "the quality mode", error) &&
                  eff.step(nvf.setU32(l.effect, "AutomaticShotChangeDetectionEnabled", 0),
                           "the shot-change switch", error);
    if (loaded) {
      reuseBeginLoad(l.reuse);
      const int rc = nvf.load(l.effect);
      reuseEndLoad(l.reuse);
      loaded = eff.step(rc, "the model's load", error);
    }
    if (!loaded)
      return false;
    lap("model load");
    // The two source surfaces are written by GPU work only (the CPU lane uploads into them with
    // cuMemcpyHtoDAsync, the bridge with cuMemcpy2DAsync), so plain device memory is all they need.
    //
    // They used to be CU_MEM_ATTACH_GLOBAL managed allocations. Managed memory is not ordinary device
    // memory: the CUDA docs require every access to it to follow the Unified Memory model, and it only
    // stays resident (page migration instead of UVM faulting) where
    // CU_DEVICE_ATTRIBUTE_CONCURRENT_MANAGED_ACCESS is 1. On a WDDM machine without it, the first device
    // write into the pair makes UVM service faults against the display driver's memory manager and the
    // whole desktop freezes — the 2026-12-12 5–10 min hangs: no TDR, no bugcheck, no dump. VFG_MANAGED=1
    // keeps the old allocation for A/B runs, but only on a device that reports concurrent access.
    static const bool managed = [] {
      const char* value = std::getenv("VFG_MANAGED");
      return value && *value && *value != '0';
    }();
    if (managed) {
      int concurrent = 0;
      if (!cuda.deviceGetAttribute ||
          cuda.deviceGetAttribute(&concurrent, 89 /* CONCURRENT_MANAGED_ACCESS */, device) != 0 || !concurrent) {
        error = "NVIDIA Video Frame Generation: VFG_MANAGED=1 needs a device with concurrent managed access";
        return false;
      }
      if (!cuda.memAllocManaged) {
        error = "NVIDIA Video Frame Generation: this driver has no cuMemAllocManaged";
        return false;
      }
      if (verbose) FGLOG_I("vvfg", "source surfaces: managed memory (VFG_MANAGED=1)");
    }
    for (int i = 0; i < 2; i++) {
      const int alloc = managed ? cuda.memAllocManaged(&l.src[i], frameBytes, 1 /* CU_MEM_ATTACH_GLOBAL */)
                                : cuda.memAlloc(&l.src[i], frameBytes);
      if (alloc != 0) {
        char why[192];
        std::snprintf(why, sizeof why,
                      "NVIDIA Video Frame Generation: could not allocate the shared source surfaces "
                      "(%s %d)", managed ? "cuMemAllocManaged" : "cuMemAlloc", alloc);
        error = why;
        return false;
      }
    }
    const int pf = eightBit ? kVfgRgba : kVfgRgb10a2;
    const int ct = eightBit ? kVfgU8 : kVfgP32;
    const int pitch = static_cast<int>(w * 4);
    for (int i = 0; i < 2; i++)
      if (nvf.imageInit(&l.imgSrc[i], w, h, pitch, reinterpret_cast<void*>(l.src[i]), pf, ct,
                        kVfgInterleaved, kVfgCuda) != 0)
        return fail(error, "a source image descriptor was refused");
    for (int i = 0; i < 8; i++) {
      if (cuda.memAlloc(&l.dst[i], frameBytes) != 0)
        return fail(error, "out of device memory for the frame buffers");
      if (cuda.eventCreate(&l.done[i], 0) != 0 || cuda.eventCreate(&l.outDone[i], 0) != 0 ||
          cuda.eventCreate(&l.outRead[i], 0) != 0)
        return fail(error, "a CUDA event could not be created");
      if (nvf.imageInit(&l.imgDst[i], w, h, pitch, reinterpret_cast<void*>(l.dst[i]), pf, ct,
                        kVfgInterleaved, kVfgCuda) != 0)
        return fail(error, "an output image descriptor was refused");
    }
    lap("surfaces");
    if (verbose) {
      size_t freeBytes = 0, totalBytes = 0;
      if (cuda.memGetInfo && cuda.memGetInfo(&freeBytes, &totalBytes) == 0)
        FGLOG_I("vvfg", "one context, %ux%u, %s, loaded in %.0f ms, %.0f MiB free of %.0f MiB", w, h,
                     eightBit ? "8-bit RGBA" : "10-bit RGBA", nowMs() - t0, freeBytes / 1048576.0,
                     totalBytes / 1048576.0);
      else
        FGLOG_I("vvfg", "one context, %ux%u, %s, loaded in %.0f ms", w, h,
                     eightBit ? "8-bit RGBA" : "10-bit RGBA", nowMs() - t0);
    }
    return true;
  }

  // Create every lane the session asked for on first use. lanes == 1 keeps the old single-lane
  // behaviour (one lane built, zero extra allocations); lanes > 1 means the CPU path runs that
  // many contexts, so each extra lane costs its own context + effect/model copy + src/dst surfaces
  // (2 src + 8 dst frames of device memory plus 3 pinned frame-size host buffers).
  bool ensureLane(std::string& error) {
    if (lanesBuilt)
      return true;
    const int n = lanes > 1 ? lanes : 1;
    if (n > 1 && verbose)
      FGLOG_I("vvfg", "creating %d lanes", n);
    laneList.reserve(static_cast<size_t>(n));
    // Measured on the official VapourSynth R82 CPU path (RTX 3080 10 GB, 1080p medium lane ~546 MiB,
    // 4K ~1574 MiB): a lane's context + effect/model + src[2] + dst[8] is not free, and a 4K third
    // lane takes the card near its 10 GB limit. Keep one lane's worth in reserve after every lane
    // built so far, and stop adding lanes when free VRAM cannot cover the next one; the session
    // falls back to the lanes that were built instead of failing.
    size_t laneCost = 0;
    for (int i = 0; i < n; i++) {
      size_t freeBefore = 0, totalBytes = 0;
      const bool haveInfo = cuda.memGetInfo && cuda.memGetInfo(&freeBefore, &totalBytes) == 0;
      if (i > 0 && haveInfo && laneCost > 0 && freeBefore < laneCost + kLaneVramMargin) {
        if (verbose)
          FGLOG_I("vvfg", "lanes reduced to %d of %d (%.0f MiB free, %.0f MiB per lane)", i, n,
                  freeBefore / 1048576.0, laneCost / 1048576.0);
        break;
      }
      auto lp = std::make_unique<Lane>();
      if (!createLane(*lp, error))
        return false;  // the caller (acquire/ensureLane) sees false; the whole Impl is destroyed
      laneList.push_back(std::move(lp));
      if (haveInfo) {
        size_t freeAfter = 0, totalAfter = 0;
        if (cuda.memGetInfo(&freeAfter, &totalAfter) == 0 && freeBefore > freeAfter)
          laneCost = freeBefore - freeAfter;  // this lane's measured VRAM cost
      }
    }
    if (static_cast<int>(laneList.size()) < n) {
      lanes = static_cast<int>(laneList.size());
      if (lanes < 1)
        lanes = 1;
    }
    // One 2 x frameBytes pinned buffer shared by every lane: the CPU packing runs once per frame and
    // each lane only copies the packed bytes to its own src[slot]. Pinned in lane 0's context (the
    // same context that frees it in ~Impl()).
    if (!packed) {
      CUcontext prevCtx = nullptr;
      if (cuda.ctxPushCurrent(laneList[0]->ctx) != 0)
        return fail(error, "the CUDA context could not be bound");
      const int rc = cuda.memAllocHost(reinterpret_cast<void**>(&packed), frameBytes * 2);
      cuda.ctxPopCurrent(&prevCtx);
      if (rc != 0) {
        error = "NVIDIA Video Frame Generation: could not pin host memory for the shared packed frames";
        return false;
      }
    }
    lanesBuilt = true;
    return true;
  }

  bool allocate(std::string& error) {
    frameBytes = static_cast<size_t>(config.width) * config.height * 4;
    (void)error;
    return true;
  }

  // Every lane created by ensureLane() gets its state reset at the start of a new stream (newStream()).
  // The session-shared packed cache is reset separately by resetSharedCaches().
  void resetLaneCaches(Lane& l) {
    // A batched pair can still have runs on `stream` and their copies on `copyStream` in flight (an
    // abandoned pair after a seek). New frame numbers must not be matched against old bytes, and the
    // surfaces are reused by the next pair, so drain both streams before dropping the caches.
    if (l.ctx) {
      CUcontext prevCtx = nullptr;
      if (cuda.ctxPushCurrent(l.ctx) == 0) {
        if (l.stream)
          cuda.streamSynchronize(l.stream);
        if (l.copyStream)
          cuda.streamSynchronize(l.copyStream);
        cuda.ctxPopCurrent(&prevCtx);
      }
    }
    l.sharedIndex[0] = l.sharedIndex[1] = -1;
    l.sharedNext = 0;
    l.batchPair = -1;
    l.pairCount = 0;
    l.batchA = l.batchB = -1;
    l.queue.clear();
    l.nextIssue = 0;
    reuseResetPair(l.reuse);
  }

  // Wait for everything already queued on this lane (runs, uploads and copies). Called before a new pair
  // reuses the source/dst/host slots or rebinds sources, and before the device path takes the lane over.
  bool drainLane(Lane& l, std::string& error) {
    if (!l.ctx)
      return true;
    CUcontext prevCtx = nullptr;
    if (cuda.ctxPushCurrent(l.ctx) != 0)
      return fail(error, "the CUDA context could not be bound");
    bool ok = true;
    if (l.stream && cuda.streamSynchronize(l.stream) != 0)
      ok = fail(error, "the previous in-betweens did not finish");
    if (ok && l.copyStream && cuda.streamSynchronize(l.copyStream) != 0)
      ok = fail(error, "the previous copies back did not finish");
    cuda.ctxPopCurrent(&prevCtx);
    if (ok)
      reuseResetPair(l.reuse);
    return ok;
  }

  // The packed bytes are shared by every lane, so the key (frame index) and the ring position are
  // session state; a new stream must not match the previous stream's frame numbers.
  void resetSharedCaches() {
    packedIndex[0] = packedIndex[1] = -1;
    packedNext = 0;
  }

  // 上一轮提交的 run 可能还在队列里。重绑 SrcImage0/1（或改 FrameMultiplier 开新一对）之前等它的最后一笔：
  // 同一条流顺序执行，最后一笔完成即全部完成。这就是"延迟的那次 join"，主机只在这里停一次；
  // 之所以不能也推迟到事件上：SDK 的"一对"是重绑源图时开的，它在执行期读这份绑定/内部对状态，
  // 而 CPU batch 路径（bindPair）从来是在上一对全部 serve 完之后才重绑，没有证据说明在飞时重绑安全。
  bool waitOutDone(Lane& l, std::string& error) {
    if (l.outCount == 0 || !l.outDone[l.outCount - 1])
      return true;
    const double t0 = timing ? nowMs() : 0.0;
    if (cuda.eventSynchronize(l.outDone[l.outCount - 1]) != 0)
      return fail(error, "the previous in-betweens did not finish");
    if (timing)
      std::fprintf(fglog::debug_stream(), "[vvfg] device prev wait %.2f ms\n", nowMs() - t0);
    return true;
  }

  // The native-filter bridge needs the lane (and its interop context) before it registers a texture, and
  // then it copies into shared[2] / dst[8] directly. Those surfaces are plain linear device memory, which
  // is exactly what NvCVImage_Init wants, so the bridge path shares them with the CPU path instead of
  // allocating a second set of frames.
  //
  // wait=true keeps the pre-2026-12-14 contract ("returns after the stream has finished"): the bridge and
  // the pilot copy dst[] themselves right after this call. wait=false (generateDeviceAsync, the resident
  // filter) only submits and records one event per run; the consumer orders itself with deviceDstEvent()
  // / markDstRead() instead of a whole-stream drain.
  bool tweenDevice(unsigned count, bool wait, CUevent sourcePrev, CUevent sourceCur,
                   std::string& error) {
    if (count < 1 || count > 7)
      return fail(error, "the number of in-betweens is out of range");
    if (!ensureLane(error))
      return false;
    // A CPU scheduler pass may still own lane 0's dst/host slots; drain it before the device path reuses them.
    if (cpuHostTouched)
      scheduler.reset(*this);
    // The device/resident path always runs on lane 0 (one context; lanes > 1 only widens the CPU path).
    Lane& l = lane0();
    CUcontext prevCtx = nullptr;
    if (cuda.ctxPushCurrent(l.ctx) != 0)
      return fail(error, "the CUDA context could not be bound");
    // The device path shares l.src / l.dst with the CPU path. Any copies back left on copyStream by an
    // earlier CPU pair must finish before those surfaces (or the effect's resources) are touched here.
    if (l.copyStream && cuda.streamSynchronize(l.copyStream) != 0) {
      cuda.ctxPopCurrent(&prevCtx);
      return fail(error, "the previous copies back did not finish");
    }
    bool ok = waitOutDone(l, error);
    if (ok && nvf.setU32(l.effect, "FrameMultiplier", count + 1) != 0) {
      ok = false;
      error = "NVIDIA Video Frame Generation: FrameMultiplier was refused";
    }
    if (ok && nvf.setImage(l.effect, "SrcImage0", &l.imgSrc[0]) != 0) {
      ok = false;
      error = "NVIDIA Video Frame Generation: SrcImage0 was refused";
    }
    if (ok && nvf.setImage(l.effect, "SrcImage1", &l.imgSrc[1]) != 0) {
      ok = false;
      error = "NVIDIA Video Frame Generation: SrcImage1 was refused";
    }
    if (ok && nvf.setU32(l.effect, "ShotChange", 0) != 0) {
      ok = false;
      error = "NVIDIA Video Frame Generation: ShotChange was refused";
    }
    // 源面转换（yuv -> packed RGBA）排在调用方的 stage 流上，本轮的 run 要读那两个槽：让 lane 流在
    // 第一次 run 之前等「源面就绪」事件。这就是原来调用方每帧 streamSynchronize 保证的那件事，
    // 现在只留在 GPU 队列里；事件按槽复用，提交是串行的，所以这次等待发出之后它们才会被下一次转换重记。
    if (ok) {
      const CUevent waits[2] = {sourcePrev, sourceCur};
      for (const CUevent ev : waits) {
        if (!ev)
          continue;
        if (cuda.streamWaitEvent(l.stream, ev, 0) != 0) {
          ok = false;
          error = "NVIDIA Video Frame Generation: the source conversion could not be waited for";
          break;
        }
      }
    }
    // FrameMultiplier/SrcImage above opened a fresh pair at the SDK: the first run computes the
    // prefix, the remaining in-betweens of this call reuse it.
    if (ok)
      reuseResetPair(l.reuse);
    for (unsigned i = 0; ok && i < count; i++) {
      // 这一槽可能还被消费方（滤镜的拷贝内核）读着：让 lane 流等它读完再写，否则 run 会覆盖正在被读的
      // 输出面。没人读过（或读的事件还没记过）就没什么可等，直接提交。
      if (l.outReadKnown[i] && cuda.streamWaitEvent(l.stream, l.outRead[i], 0) != 0) {
        ok = false;
        error = "NVIDIA Video Frame Generation: an output slot's reader could not be waited for";
        break;
      }
      if (nvf.setImage(l.effect, "DstImage0", &l.imgDst[i]) != 0) {
        ok = false;
        error = "NVIDIA Video Frame Generation: DstImage0 was refused";
        break;
      }
      if (nvf.setU32(l.effect, "FrameIndex", i + 1) != 0) {
        ok = false;
        error = "NVIDIA Video Frame Generation: FrameIndex was refused";
        break;
      }
      if (runEffect(l) != 0) {
        ok = false;
        error = "NVIDIA Video Frame Generation: the run failed";
        break;
      }
      if (cuda.eventRecord(l.outDone[i], l.stream) != 0) {
        ok = false;
        error = "NVIDIA Video Frame Generation: recording an in-between event failed";
        break;
      }
      l.outDoneKnown[i] = true;
      l.outCount = i + 1;
    }
    // NvVFX_Run only enqueues. The blocking callers need the whole round done before they read dst[].
    if (ok && wait && l.outCount > 0 && cuda.eventSynchronize(l.outDone[l.outCount - 1]) != 0) {
      ok = false;
      error = "NVIDIA Video Frame Generation: the in-betweens did not finish";
    }
    // The device path wrote shared[0/1] itself; the CPU path's frame cache must not trust them any more.
    // lanes > 1 keeps per-lane caches on every lane's Lane (this only touches lane 0's, as before).
    l.sharedIndex[0] = l.sharedIndex[1] = -1;
    l.batchPair = -1;
    l.pairCount = 0;
    cuda.ctxPopCurrent(&prevCtx);
    return ok;
  }

  // Pack one RGBS frame into R10G10B10A2 into one of the SHARED packed host slots (Impl::packed).
  // All lanes read the same host bytes, so the packing loop (the most expensive host-side step)
  // runs once per frame; each lane then copies the slot to its own src[slot] with HtoD. A planar
  // YUV frame is converted to RGB row by row on the way, which is where the separate RGBS round
  // trip used to be. Returns the slot index, or -1 if the wait for the old reader(s) failed.
  int packShared(int64_t index, const PlaneView& frame, const fg::ColorFormat& format) {
    const unsigned w = config.width, h = config.height;
    const size_t pixels = static_cast<size_t>(w) * h;
    for (int i = 0; i < 2; i++)
      if (packedIndex[i] == index && packedFormat[i].matches(format))
        return i;
    const int ps = packedNext;
    packedNext ^= 1;
    // The slot may still be read by the HtoD of some lane's earlier upload: wait for each such
    // lane's packedDone[ps] before overwriting the host bytes. Event is recorded on that lane's
    // stream and must be synchronized with that lane's context current (it was created there).
    for (size_t j = 0; j < laneList.size(); j++) {
      Lane& lj = *laneList[j];
      if (!lj.packedDoneKnown[ps])
        continue;
      CUcontext prevCtx = nullptr;
      if (cuda.ctxPushCurrent(lj.ctx) != 0)
        return -1;
      const int rc = cuda.eventSynchronize(lj.packedDone[ps]);
      cuda.ctxPopCurrent(&prevCtx);
      lj.packedDoneKnown[ps] = false;
      if (rc != 0)
        return -1;
    }
    unsigned* host = packed + static_cast<size_t>(ps) * pixels;
    packedIndex[ps] = index;
    packedFormat[ps] = format;
    const bool yuv = format.isYuv();
    const fg::ColorFormat plain = [&] { fg::ColorFormat f = format; f.transfer = 2; return f; }();
    const fg::YuvQuant yq = fg::yuvQuant(format.bits, format.fullRange);
    const fg::YuvCoefficients co = fg::yuvCoefficients(format.matrix);
    parallelRows(h, [&](uint32_t y0, uint32_t y1) {
      std::vector<float> rgb(yuv ? static_cast<size_t>(w) * 3 : 0);
      float* ycR = yuv ? rgb.data() : nullptr;
      float* ycG = yuv ? rgb.data() + w : nullptr;
      float* ycB = yuv ? rgb.data() + static_cast<size_t>(w) * 2 : nullptr;
      for (unsigned y = y0; y < y1; y++) {
        const float* r;
        const float* g;
        const float* b;
        if (yuv) {
          fg::yuvRowToRgb(frame, plain, int(w), int(h), int(y), yq, co, ycR, ycG, ycB);
          r = ycR;
          g = ycG;
          b = ycB;
        } else {
          r = reinterpret_cast<const float*>(frame.data[0] + static_cast<ptrdiff_t>(y) * frame.stride[0]);
          g = reinterpret_cast<const float*>(frame.data[1] + static_cast<ptrdiff_t>(y) * frame.stride[1]);
          b = reinterpret_cast<const float*>(frame.data[2] + static_cast<ptrdiff_t>(y) * frame.stride[2]);
        }
        // The model reads the words as R, G, B, A bytes.
        fg::packRow(r, g, b, host + static_cast<size_t>(y) * w, w, eightBit);
      }
    });
    return ps;
  }

  // Send the packed bytes of frame `index` to this lane's src[slot]. The packed host buffer is
  // shared across lanes (packShared()), so the packing loop is not repeated per lane; each lane
  // still does its own HtoD. A slot is only overwritten after every lane's HtoD event that read
  // it has been synchronized (see packShared()).
  //
  // The HtoD is left in flight on the lane's stream: the run that reads the surface is queued on the
  // same stream, so the copy is ordered before it without a host sync here. packedDone[ps] marks
  // the end of this lane's copy that read packed[ps] and is what packShared() synchronizes when the
  // slot is reused (potentially by another lane).
  bool upload(Lane& l, int slot, int64_t index, const PlaneView& frame, const fg::ColorFormat& format,
              CUstream stream, int& packedSlot) {
    const int ps = packShared(index, frame, format);
    if (ps < 0)
      return false;
    const unsigned* host = packed + static_cast<size_t>(ps) * static_cast<size_t>(config.width) * config.height;
    if (cuda.memcpyHtoDAsync(l.src[slot], host, frameBytes, stream) != 0)
      return false;
    if (cuda.eventRecord(l.packedDone[ps], stream) != 0)
      return false;
    l.packedDoneKnown[ps] = true;
    packedSlot = ps;
    return true;
  }

  // The slot that holds frame `index`, uploading it when neither does. Each lane has its own src[2]
  // and caches (uploaded per lane), so no managed/shared source surface is needed.
  int source(Lane& l, int64_t index, const PlaneView& frame, const fg::ColorFormat& format, CUstream stream,
             std::string& error) {
    if (l.sharedIndex[0] == index)
      return 0;
    if (l.sharedIndex[1] == index)
      return 1;
    // Both slots can only be full here, and the older one is the frame before this pair, whose runs have
    // already been waited for (requests are serial).
    const int slot = l.sharedIndex[0] < 0 ? 0 : (l.sharedIndex[1] < 0 ? 1 : l.sharedNext);
    l.sharedNext = slot ^ 1;
    int ps = -1;
    if (!upload(l, slot, index, frame, format, stream, ps)) {
      error = "NVIDIA Video Frame Generation: uploading a frame to the device failed";
      return -1;
    }
    l.sharedIndex[slot] = index;
    return slot;
  }

  // One pinned slot per in-between of the pair, allocated once per count (per lane). Each slot holds
  // a copy of the whole frame, so a pair costs at most 7 x frameBytes of pinned host memory per lane.
  bool reserveHost(Lane& l, unsigned count, std::string& error) {
    if (l.batchHost.size() == count)
      return true;
    CUcontext prevCtx = nullptr;
    if (cuda.ctxPushCurrent(l.ctx) != 0)
      return fail(error, "the CUDA context could not be bound");
    for (auto& slot : l.batchHost)
      if (slot)
        cuda.memFreeHost(slot);
    l.batchHost.assign(count, nullptr);
    bool ok = true;
    for (unsigned i = 0; i < count && ok; i++)
      ok = cuda.memAllocHost(reinterpret_cast<void**>(&l.batchHost[i]), frameBytes) == 0;
    cuda.ctxPopCurrent(&prevCtx);
    if (!ok) {
      error = "NVIDIA Video Frame Generation: out of pinned host memory for the pair's in-betweens";
      l.batchHost.clear();
      return false;
    }
    return true;
  }

  // Start one in-between on the given lane's compute stream: switch only the output surface and
  // FrameIndex, run, and record runDone. The copy back to this frame's pinned slot is queued on the
  // lane's copyStream, which waits for runDone first, so the next run on `stream` can start while the
  // 33 MB DtoH is still in flight. done is recorded on copyStream after the copy, so serve() still waits
  // for the same "run + copy back complete" point as before. Multiple runs may be queued on the one
  // effect (the device path's tweenDevice does the same): only DstImage0/FrameIndex change here; the
  // source images are rebound once per pair after the previous pair has drained.
  bool issue(Lane& l, unsigned index, std::string& error) {
    if (index >= 8)
      return fail(error, "too many in-betweens for one pair");
    CUcontext prevCtx = nullptr;
    if (cuda.ctxPushCurrent(l.ctx) != 0)
      return fail(error, "the CUDA context could not be bound");
    bool ok = nvf.setImage(l.effect, "DstImage0", &l.imgDst[index]) == 0;
    if (!ok)
      error = "NVIDIA Video Frame Generation: DstImage0 was refused";
    if (ok && nvf.setU32(l.effect, "FrameIndex", index + 1) != 0) {
      ok = false;
      error = "NVIDIA Video Frame Generation: FrameIndex was refused";
    }
    if (ok && runEffect(l) != 0) {
      ok = false;
      error = "NVIDIA Video Frame Generation: the run failed";
    }
    if (ok && cuda.eventRecord(l.runDone[index], l.stream) != 0) {
      ok = false;
      error = "NVIDIA Video Frame Generation: recording a run event failed";
    }
    if (ok && cuda.streamWaitEvent(l.copyStream, l.runDone[index], 0) != 0) {
      ok = false;
      error = "NVIDIA Video Frame Generation: the copy stream could not wait for a run";
    }
    if (ok && cuda.memcpyDtoHAsync(l.batchHost[index], l.dst[index], frameBytes, l.copyStream) != 0) {
      ok = false;
      error = "NVIDIA Video Frame Generation: copying an in-between back failed";
    }
    if (ok && cuda.eventRecord(l.done[index], l.copyStream) != 0) {
      ok = false;
      error = "NVIDIA Video Frame Generation: recording an in-between event failed";
    }
    cuda.ctxPopCurrent(&prevCtx);
    return ok;
  }

  // A pair starts here: upload both sources and bind them ONCE in this lane. Setting FrameMultiplier
  // starts a fresh pair at the SDK and resets FrameIndex; from then on only FrameIndex and
  // DstImage0 change. Every lane has its own context/effect/src, so each lane binds the same pair.
  bool bindPair(Lane& l, int64_t pair, const PlaneView& prev, const PlaneView& cur, const fg::ColorFormat& format,
                unsigned count, std::string& error) {
    CUcontext prevCtx = nullptr;
    if (cuda.ctxPushCurrent(l.ctx) != 0)
      return fail(error, "the CUDA context could not be bound");
    const int a = source(l, pair, prev, format, l.stream, error);
    const int b = a < 0 ? -1 : source(l, pair + 1, cur, format, l.stream, error);
    bool ok = b >= 0;
    if (ok && nvf.setU32(l.effect, "FrameMultiplier", count + 1) != 0)
      ok = fail(error, "FrameMultiplier was refused");
    if (ok && nvf.setImage(l.effect, "SrcImage0", &l.imgSrc[static_cast<size_t>(a)]) != 0)
      ok = fail(error, "SrcImage0 was refused");
    if (ok && nvf.setImage(l.effect, "SrcImage1", &l.imgSrc[static_cast<size_t>(b)]) != 0)
      ok = fail(error, "SrcImage1 was refused");
    if (ok && nvf.setU32(l.effect, "ShotChange", 0) != 0)
      ok = fail(error, "ShotChange was refused");
    l.batchA = a;
    l.batchB = b;
    // A new pair is open at the SDK: its first run computes the prefix (and refreshes the overlap
    // snapshot), later in-betweens of the pair reuse it.
    if (ok)
      reuseResetPair(l.reuse);
    cuda.ctxPopCurrent(&prevCtx);
    return ok;
  }

  // Multi-lane CPU path (lanes > 1 and batch, count > 1). The pair's `count` in-betweens are split
  // across L = min(impl->lanes, count) lanes by index % L (0-based: in-between index i is served by
  // lane i % L). On a new pair every used lane uploads the pair's sources into its own src[2] and
  // binds the pair on its own effect; the first in-between assigned to each lane is issued right
  // away, so the GPU runs one in-between per lane concurrently. A serve waits on its lane's queue:
  // the events of the frame it needs, then issues the lane's next queued in-between before
  // unpacking (same "start the next before unpacking this one" overlap as the single-lane pipeline).
  bool tweenMulti(int64_t pair, const PlaneView& prev, const PlaneView& cur, const PlaneSink& out, unsigned index,
                  unsigned count, const fg::ColorFormat& format, std::string& error) {
    const int built = static_cast<int>(laneList.size());
    const int L = built < static_cast<int>(count) ? built : static_cast<int>(count);
    Lane& l = *laneList[static_cast<size_t>((index - 1) % static_cast<unsigned>(L))];
    const bool newPair = l.batchPair != pair || l.pairCount != count;
    if (newPair) {
      const double b0 = timing ? nowMs() : 0.0;
      // Split the pair's in-betweens across the L lanes once and remember the queue on each lane;
      // prior queues may still have their last frame in flight, so drain each lane before rebinding.
      std::vector<std::vector<unsigned>> queues(static_cast<size_t>(L));
      for (unsigned k = 0; k < count; k++)
        queues[k % static_cast<size_t>(L)].push_back(k);
      // Bind and queue each lane's whole share at pair start: serve() then only waits for its copy and
      // unpacks, while the lane's next run overlaps the copy back (see issue()).
      for (int j = 0; j < L; j++) {
        Lane& lj = *laneList[static_cast<size_t>(j)];
        if (lj.batchPair == pair && lj.pairCount == count)
          continue;  // an earlier serve of this pair already bound and queued this lane
        if (!drainLane(lj, error) || !reserveHost(lj, count, error) ||
            !bindPair(lj, pair, prev, cur, format, count, error))
          return false;
        lj.queue = std::move(queues[static_cast<size_t>(j)]);
        lj.batchPair = pair;
        lj.pairCount = count;
        lj.nextIssue = 0;
        for (const unsigned k : lj.queue)
          if (!issue(lj, k, error))
            return false;
      }
      if (timing)
        std::fprintf(fglog::debug_stream(), "[vvfg] batch pair start lanes=%d count=%u %.2f ms\n", L, count,
                     nowMs() - b0);
    }
    const unsigned slot = index - 1;
    const auto it = std::find(l.queue.begin(), l.queue.end(), slot);
    if (it == l.queue.end())
      return fail(error, "the frame index is not queued on this lane");
    // Wait for this frame's own event: the copy into l.batchHost[slot] is done after it (the same
    // event the single-lane pipeline waits for, recorded after the run's DtoH finished on copyStream).
    const double s0 = timing ? nowMs() : 0.0;
    if (cuda.eventSynchronize(l.done[slot]) != 0)
      return fail(error, "the result could not be copied back");
    const double s1 = timing ? nowMs() : 0.0;
    const bool ok = unpack(l.batchHost[slot], out, format);
    if (ok && timing) {
      unsigned laneNo = 0;
      for (size_t j = 0; j < laneList.size(); j++)
        if (laneList[j].get() == &l) {
          laneNo = static_cast<unsigned>(j);
          break;
        }
      std::fprintf(fglog::debug_stream(),
                   "[vvfg] multi serve index=%u lane=%u sync=%.2f issue=%.2f unpack=%.2f ms\n", index, laneNo,
                   s1 - s0, 0.0, nowMs() - s1);
    }
    return ok;
  }

  // One in-between of one pair into the caller's planes.
  bool tween(int64_t pair, const PlaneView& prev, const PlaneView& cur, const PlaneSink& out, unsigned index,
             unsigned count, const fg::ColorFormat& format, std::string& error) {
    if (index < 1 || index > count || count < 1 || count > 7)
      return fail(error, "the frame index is out of range");
    if (!ensureLane(error))
      return false;
    if (laneList.size() > 1 && batch && count > 1) {
      CUcontext prevCtx = nullptr;
      const bool ok = tweenMulti(pair, prev, cur, out, index, count, format, error);
      (void)prevCtx;
      return ok;
    }
    return tweenLane0(pair, prev, cur, out, index, count, format, error);
  }

  bool tweenLane0(int64_t pair, const PlaneView& prev, const PlaneView& cur, const PlaneSink& out, unsigned index,
                  unsigned count, const fg::ColorFormat& format, std::string& error) {
    Lane& l = lane0();
    CUcontext prevCtx = nullptr;
    if (cuda.ctxPushCurrent(l.ctx) != 0)
      return fail(error, "the CUDA context could not be bound");

    if (batch && count > 1) {  // a pair with one in-between has nothing to overlap
      if (l.batchPair != pair || l.pairCount != count) {
        const double b0 = timing ? nowMs() : 0.0;
        const bool started = drainLane(l, error) && reserveHost(l, count, error) &&
                             bindPair(l, pair, prev, cur, format, count, error);
        if (!started) {
          cuda.ctxPopCurrent(&prevCtx);
          return false;
        }
        // Queue the whole pair on `stream`; copyStream drains the outputs as they finish (issue()).
        for (unsigned k = 0; k < count; k++) {
          if (!issue(l, k, error)) {
            cuda.ctxPopCurrent(&prevCtx);
            return false;
          }
        }
        l.batchPair = pair;
        l.pairCount = count;
        if (timing)
          std::fprintf(fglog::debug_stream(), "[vvfg] batch pair start count=%u %.2f ms\n", count, nowMs() - b0);
      }
      const double s0 = timing ? nowMs() : 0.0;
      // Wait for this frame only. done[i] is recorded on copyStream after its D2H, so the pinned slot is complete.
      if (cuda.eventSynchronize(l.done[index - 1]) != 0) {
        cuda.ctxPopCurrent(&prevCtx);
        return fail(error, "the result could not be copied back");
      }
      const double s1 = timing ? nowMs() : 0.0;
      const bool ok = unpack(l.batchHost[index - 1], out, format);
      if (ok && timing)
        std::fprintf(fglog::debug_stream(), "[vvfg] batch serve index=%u sync=%.2f issue=%.2f unpack=%.2f ms\n", index,
                     s1 - s0, 0.0, nowMs() - s1);
      cuda.ctxPopCurrent(&prevCtx);
      return ok;
    }

    // Direct path (VFG_BATCH=0, or count == 1): bind the pair once, then run this index and wait for it.
    const double t0 = timing ? nowMs() : 0.0;
    bool ok = true;
    if (l.batchPair != pair || l.pairCount != count) {
      ok = drainLane(l, error) && bindPair(l, pair, prev, cur, format, count, error);
      if (ok) {
        l.batchPair = pair;
        l.pairCount = count;
      }
    }
    const double t1 = timing ? nowMs() : 0.0;
    if (ok && nvf.setImage(l.effect, "DstImage0", &l.imgDst[index - 1]) != 0)
      ok = fail(error, "DstImage0 was refused");
    if (ok && nvf.setU32(l.effect, "FrameIndex", index) != 0)
      ok = fail(error, "FrameIndex was refused");
    if (ok && runEffect(l) != 0)
      ok = fail(error, "the run failed");
    const double t2 = timing ? nowMs() : 0.0;
    if (ok)
      ok = download(l, index - 1, out, format);
    if (ok && timing)
      std::fprintf(fglog::debug_stream(), "[vvfg] tween index=%u/%u t=%.3f bind=%.2f run=%.2f ms\n", index, count,
                   static_cast<double>(index) / (count + 1), t1 - t0, t2 - t1);
    if (ok && verbose)
      std::fprintf(fglog::debug_stream(), "[vvfg] index %u/%u at t=%.3f\n", index, count,
                   static_cast<double>(index) / (count + 1));
    cuda.ctxPopCurrent(&prevCtx);
    return ok;
  }

  // ---- shared host scheduler hooks (single-lane batch CPU path) ----
  // Slot indices 0..kHostSlots-1 map onto lane0's dst[slot], batchHost[slot], runDone[slot] and
  // done[slot]. A pair is prepared once (drain + reserve + bindPair); each in-between is submitted
  // on `stream` with its copy queued on `copyStream`, and hostWait waits for that slot's copy event.

  bool hostPreparePair(const fg::HostRequest& req, int slot, std::string& error) override {
    (void)slot;
    const double t0 = timing ? nowMs() : 0.0;
    if (!ensureLane(error))
      return false;
    if (laneList.empty())
      return fail(error, "no lane was created");
    Lane& l = lane0();
    // batchHost must hold at least kHostSlots slots even for a pair with one in-between, because the
    // scheduler may reuse the ring across calls; pairs with more in-betweens keep one slot per frame.
    const unsigned slots = req.mfCount > static_cast<unsigned>(fg::kHostSlots)
                               ? req.mfCount
                               : static_cast<unsigned>(fg::kHostSlots);
    if (!drainLane(l, error) || !reserveHost(l, slots, error) ||
        !bindPair(l, req.pairIndex, *req.prev, *req.cur, *req.format, req.mfCount, error))
      return false;
    hostCount = req.mfCount;
    for (int i = 0; i < fg::kHostSlots; i++)
      hostSlotPending[i] = false;
    cpuHostTouched = true;
    if (timing)
      std::fprintf(fglog::debug_stream(), "[vvfg] host prepare count=%u %.2f ms\n", req.mfCount, nowMs() - t0);
    return true;
  }

  bool hostSubmit(uint32_t mfIndex, int slot, std::string& error) override {
    if (slot < 0 || slot >= fg::kHostSlots)
      return fail(error, "the host slot index is out of range");
    if (mfIndex < 1 || mfIndex > hostCount)
      return fail(error, "the frame index is out of range");
    Lane& l = lane0();
    const double t0 = timing ? nowMs() : 0.0;
    CUcontext prevCtx = nullptr;
    if (cuda.ctxPushCurrent(l.ctx) != 0)
      return fail(error, "the CUDA context could not be bound");
    bool ok = true;
    // Out-of-order requests can reuse a slot whose previous copy is still pending; wait for it
    // before overwriting the pinned buffer and destination surface.
    if (hostSlotPending[slot]) {
      if (cuda.eventSynchronize(l.done[slot]) != 0)
        ok = fail(error, "the result could not be copied back");
      else
        hostSlotPending[slot] = false;
    }
    if (ok && nvf.setImage(l.effect, "DstImage0", &l.imgDst[slot]) != 0)
      ok = fail(error, "DstImage0 was refused");
    if (ok && nvf.setU32(l.effect, "FrameIndex", mfIndex) != 0)
      ok = fail(error, "FrameIndex was refused");
    if (ok && runEffect(l) != 0)
      ok = fail(error, "the run failed");
    if (ok && cuda.eventRecord(l.runDone[slot], l.stream) != 0)
      ok = fail(error, "recording a run event failed");
    if (ok && cuda.streamWaitEvent(l.copyStream, l.runDone[slot], 0) != 0)
      ok = fail(error, "the copy stream could not wait for a run");
    if (ok && cuda.memcpyDtoHAsync(l.batchHost[slot], l.dst[slot], frameBytes, l.copyStream) != 0)
      ok = fail(error, "copying an in-between back failed");
    if (ok && cuda.eventRecord(l.done[slot], l.copyStream) != 0)
      ok = fail(error, "recording an in-between event failed");
    if (ok)
      hostSlotPending[slot] = true;
    cuda.ctxPopCurrent(&prevCtx);
    if (ok && timing)
      std::fprintf(fglog::debug_stream(), "[vvfg] host submit index=%u slot=%d %.2f ms\n", mfIndex, slot,
                   nowMs() - t0);
    return ok;
  }

  bool hostWait(int slot, std::string& error) override {
    if (slot < 0 || slot >= fg::kHostSlots)
      return fail(error, "the host slot index is out of range");
    if (!hostSlotPending[slot])
      return true;
    Lane& l = lane0();
    const double t0 = timing ? nowMs() : 0.0;
    CUcontext prevCtx = nullptr;
    if (cuda.ctxPushCurrent(l.ctx) != 0)
      return fail(error, "the CUDA context could not be bound");
    const bool ok = cuda.eventSynchronize(l.done[slot]) == 0;
    if (ok)
      hostSlotPending[slot] = false;
    cuda.ctxPopCurrent(&prevCtx);
    if (!ok)
      return fail(error, "the result could not be copied back");
    if (timing)
      std::fprintf(fglog::debug_stream(), "[vvfg] host wait slot=%d %.2f ms\n", slot, nowMs() - t0);
    return true;
  }

  bool hostUnpack(const fg::HostRequest& req, int slot, GenerateResult& result, std::string& error) override {
    if (slot < 0 || slot >= fg::kHostSlots)
      return fail(error, "the host slot index is out of range");
    const double t0 = timing ? nowMs() : 0.0;
    Lane& l = lane0();
    if (!unpack(l.batchHost[slot], *req.sink, *req.format))
      return fail(error, "reading the generated frame back failed");
    result.valid = true;
    if (timing)
      std::fprintf(fglog::debug_stream(), "[vvfg] host unpack slot=%d %.2f ms\n", slot, nowMs() - t0);
    return true;
  }

  void hostDrain() override {
    for (auto& lp : laneList) {
      if (!lp || !lp->ctx)
        continue;
      CUcontext prevCtx = nullptr;
      if (cuda.ctxPushCurrent(lp->ctx) != 0)
        continue;
      if (lp->stream)
        cuda.streamSynchronize(lp->stream);
      if (lp->copyStream)
        cuda.streamSynchronize(lp->copyStream);
      cuda.ctxPopCurrent(&prevCtx);
      reuseResetPair(lp->reuse);
    }
    for (int i = 0; i < fg::kHostSlots; i++)
      hostSlotPending[i] = false;
    hostCount = 0;
    cpuHostTouched = false;
  }

  // Run the effect for one in-between, bracketed for prefix reuse (vfg_reuse.cpp): while the
  // bracket is open the model's cuLaunchKernel / upload calls on this thread see the lane's state.
  int runEffect(Lane& l) {
    const bool tracked = reuseBeginRun(l.reuse, l.stream);
    const int rc = nvf.run(l.effect, 0);
    if (tracked)
      reuseEndRun(l.reuse, rc);
    return rc;
  }

  bool fail(std::string& error, const std::string& what) {
    // The effect reports the last status through errorString(0) only in some builds; name the step instead.
    error = "NVIDIA Video Frame Generation: " + what;
    return false;
  }

  // One packed surface into the caller's planes: RGBS float, or planar YUV when the caller asked for YUV
  // back (chroma is the average of the subW x subH block).
  bool unpack(const unsigned* host, const PlaneSink& out, const fg::ColorFormat& format) {
    const unsigned w = config.width, h = config.height;
    // One output row from the packed surface into float RGB, shared by both paths below.
    const auto unpackRowFn = [&](unsigned y, float* r, float* g, float* b) {
      fg::unpackRow(host + static_cast<size_t>(y) * w, r, g, b, w, eightBit);
    };
    if (!format.isYuv()) {
      parallelRows(h, [&](uint32_t y0, uint32_t y1) {
        for (unsigned y = y0; y < y1; y++) {
          float* r = reinterpret_cast<float*>(out.data[0] + static_cast<ptrdiff_t>(y) * out.stride[0]);
          float* g = reinterpret_cast<float*>(out.data[1] + static_cast<ptrdiff_t>(y) * out.stride[1]);
          float* b = reinterpret_cast<float*>(out.data[2] + static_cast<ptrdiff_t>(y) * out.stride[2]);
          unpackRowFn(y, r, g, b);
        }
      });
      return true;
    }
    fg::ColorFormat plain = format;
    plain.transfer = 2;
    fg::YuvRowWriter writer;
    writer.bind(out, plain, int(w), int(h));
#if defined(_M_AVX2) || defined(__AVX2__)
    // 8/10-bit 4:2:0 SDR: fused AVX2 straight from the packed rows (no float RGB scratch), still
    // split by chroma row bands across threads. Other layouts keep the generic writer path.
    if (w >= 8 && (h & 1u) == 0 && (plain.bits == 8 || plain.bits == 10) && plain.subW == 2 &&
        plain.subH == 2) {
      parallelRows(uint32_t(writer.chromaRows()), [&](uint32_t c0, uint32_t c1) {
        for (uint32_t cy = c0; cy < c1; cy++) {
          const unsigned* row0 = host + static_cast<size_t>(cy) * 2 * w;
          if (plain.bits == 8)
            writer.writeBlock8Bit420PackedAvx2(int(cy), row0, row0 + w, eightBit);
          else
            writer.writeBlock10Bit420PackedAvx2(int(cy), row0, row0 + w, eightBit);
        }
      });
      return true;
    }
#endif
    const int subH = format.subH;
    parallelRows(uint32_t(writer.chromaRows()), [&](uint32_t c0, uint32_t c1) {
      std::vector<float> rgb(static_cast<size_t>(w) * 3 * static_cast<size_t>(subH));
      const float* rows[6] = {};
      for (unsigned cy = c0; cy < c1; cy++) {
        int count = 0;
        for (int dy = 0; dy < subH; dy++) {
          const int y = int(cy) * subH + dy;
          if (y >= int(h)) break;
          float* r = rgb.data() + static_cast<size_t>(count) * 3 * static_cast<size_t>(w);
          unpackRowFn(unsigned(y), r, r + w, r + static_cast<size_t>(w) * 2);
          rows[count * 3 + 0] = r;
          rows[count * 3 + 1] = r + w;
          rows[count * 3 + 2] = r + static_cast<size_t>(w) * 2;
          count++;
        }
        writer.writeBlock(int(cy), rows, count);
      }
    });
    return true;
  }

  // Copy the lane's output surface back and unpack it. The wait covers the copy and the model (NvVFX_Run only
  // enqueues), so VFG_TIMING reports it apart from the unpack, which is the host's own share. VFG_DIAG unpacks
  // a second time into the now warm output plane: the two numbers separate the kernel from first touching a
  // frame buffer VapourSynth has just handed out.
  bool download(Lane& lane, unsigned slot, const PlaneSink& out, const fg::ColorFormat& format) {
    const double t0 = nowMs();
    if (cuda.memcpyDtoHAsync(lane.hostOut, lane.dst[slot], frameBytes, lane.stream) != 0)
      return false;
    if (cuda.streamSynchronize(lane.stream) != 0)
      return false;
    const double t1 = nowMs();
    if (!unpack(lane.hostOut, out, format))
      return false;
    if (!timing)
      return true;
    const double t2 = nowMs();
    if (!diag) {
      std::fprintf(fglog::debug_stream(), "[vvfg] stage wait=%6.2f unpack=%6.2f ms\n", t1 - t0, t2 - t1);
      return true;
    }
    const double t3 = nowMs();
    unpack(lane.hostOut, out, format);
    std::fprintf(fglog::debug_stream(), "[vvfg] stage wait=%6.2f unpack=%6.2f repeat=%6.2f ms\n", t1 - t0, t2 - t1,
                 nowMs() - t3);
    return true;
  }

};

namespace {
std::mutex g_sessionLock;
VfgSession* g_session = nullptr;
int g_refs = 0;
}  // namespace

VfgSession* VfgSession::acquire(const Config& config, std::string& error, void* d3d11Device) {
  std::lock_guard<std::mutex> guard(g_sessionLock);
  const bool debug = std::getenv("VSFG_KEEP_DEBUG") != nullptr;
  if (g_session) {
    const bool same = g_session->impl_->config.width == config.width &&
                      g_session->impl_->config.height == config.height &&
                      g_session->impl_->config.mode == config.mode &&
                      g_session->impl_->config.lanes == config.lanes &&
                      g_session->impl_->config.proxyDir == config.proxyDir &&
                      g_session->impl_->config.adapterIndex == config.adapterIndex &&
                      g_session->impl_->d3d11Device == d3d11Device &&
                      g_session->impl_->config.format.sameLayout(config.format);
    if (!same && g_refs > 0) {
      error = "vvfg: only one frame size, pixel layout and model tier per process is supported "
              "(restart with a single size)";
      return nullptr;
    }
    if (same) {
      g_refs++;
      if (debug) FGLOG_I("vvfg", "session reused (refs %d)", g_refs);
      return g_session;
    }
    // An idle session from an earlier filter (mpv keeps it across a seek) and this filter asks for a
    // different shape: rebuild, which is what the process did on every seek before it was kept.
    if (debug) FGLOG_I("vvfg", "session shape changed, rebuilding");
    delete g_session;
    g_session = nullptr;
  }
  if (debug) FGLOG_I("vvfg", "session created from cold");
  auto impl = std::make_unique<Impl>();
  impl->config = config;
  impl->d3d11Device = d3d11Device;
  impl->verbose = config.log;
  {
    const char* bit8 = std::getenv("VFG_EIGHT_BIT");
    impl->eightBit = bit8 && *bit8 && *bit8 != '0';
    // mode= on the filter is the knob; VFG_MODE stays as an override for benchmarks that drive one
    // script with several tiers, and wins when set.
    impl->mode = impl->config.mode >= 0 && impl->config.mode <= 2 ? unsigned(impl->config.mode)
                                                                  : kVfgModeMedium;
    const char* mode = std::getenv("VFG_MODE");
    if (mode && *mode >= '0' && *mode <= '2')
      impl->mode = static_cast<unsigned>(*mode - '0');
    // lanes= on the filter is the knob; VFG_LANES overrides it for A/B runs (single digit 1..7).
    impl->lanes = impl->config.lanes;
    const char* lanes = std::getenv("VFG_LANES");
    if (lanes && *lanes >= '1' && *lanes <= '7')
      impl->lanes = *lanes - '0';
    if (impl->verbose)
      FGLOG_I("vvfg", "lanes: %d (lanes=%d, VFG_LANES=%s)", impl->lanes, impl->config.lanes,
              lanes ? lanes : "unset");
    const char* timing = std::getenv("VFG_TIMING");
    impl->timing = timing && *timing && *timing != '0';
    const char* diag = std::getenv("VFG_DIAG");
    impl->diag = diag && *diag && *diag != '0';
    // The pipeline is on by default; VFG_BATCH=0 falls back to one in-between per call for A/B runs.
    const char* batch = std::getenv("VFG_BATCH");
    impl->batch = !(batch && *batch && *batch == '0');
    if (impl->verbose) {
      FGLOG_I("vvfg", "model tier: %s", impl->mode == 0 ? "low" : impl->mode == 1 ? "medium" : "high");
      if (!impl->batch)
        FGLOG_I("vvfg", "batch: off (VFG_BATCH=0), one in-between per call");
    }
  }
  if (!impl->cuda.load(error) || !impl->nvf.open(config.proxyDir, error) || !impl->makeContext(error) ||
      !impl->allocate(error))
    return nullptr;
  auto* session = new VfgSession();
  session->impl_ = std::move(impl);
  g_session = session;
  g_refs = 1;
  return session;
}

void VfgSession::release(VfgSession* session, bool keep) {
  std::lock_guard<std::mutex> guard(g_sessionLock);
  if (!session || session != g_session)
    return;
  if (--g_refs > 0)
    return;
  // Kept for the next filter instead of destroyed: the plugin pins its module in the process
  // (VapourSynthPluginInit2) and mpv re-creates the filter on every seek, so the one CUDA context,
  // the effect and the model it loaded are reused by a frame-back-step instead of paid again.
  // A seek changes the pair numbers, so bindPair() re-binds the two sources at the next pair start;
  // that is what tells the SDK the pair changed.
  // The bridge passes keep=false: its CUDA/D3D11 context belongs to a device that dies with the bridge.
  if (!keep || !fg::keepSessionAcrossFilters()) {
    g_session = nullptr;
    delete session;
  }
}

VfgSession::VfgSession() = default;
VfgSession::~VfgSession() = default;

uint64_t VfgSession::newStream() {
  std::lock_guard<std::mutex> guard(impl_->lock);
  // A new stream (a filter that was just created, which is every mpv seek) restarts the frame
  // numbers this filter hands in. The shared surfaces and the packed host frames are cached by that
  // number, so the caches of the previous stream must not be matched by a frame of this one: frame 0
  // of the new stream would otherwise return the bytes of an earlier stream's frame 0.
  if (impl_->cpuHostTouched)
    impl_->scheduler.reset(*impl_);
  for (auto& lp : impl_->laneList)
    if (lp)
      impl_->resetLaneCaches(*lp);
  impl_->resetSharedCaches();
  return impl_->nextStream++;
}
uint32_t VfgSession::width() const { return impl_->config.width; }
uint32_t VfgSession::height() const { return impl_->config.height; }

// ---- native-filter bridge ----

bool VfgSession::prepare(std::string& error) {
  std::lock_guard<std::mutex> guard(impl_->lock);
  return impl_->ensureLane(error);
}

void* VfgSession::cudaContext() const { return impl_->laneList.empty() ? nullptr : impl_->laneList[0]->ctx; }
void* VfgSession::cudaStream() const { return impl_->laneList.empty() ? nullptr : impl_->laneList[0]->stream; }
bool VfgSession::eightBit() const { return impl_->eightBit; }

unsigned long long VfgSession::deviceSrcSlot(int index) const {
  return !impl_->laneList.empty() && index >= 0 && index < 2
             ? static_cast<unsigned long long>(impl_->laneList[0]->src[index])
             : 0ull;
}

unsigned long long VfgSession::deviceDstSlot(int index) const {
  return !impl_->laneList.empty() && index >= 0 && index < 8
             ? static_cast<unsigned long long>(impl_->laneList[0]->dst[index])
             : 0ull;
}

bool VfgSession::generateDevice(uint32_t count, std::string& error) {
  Impl& s = *impl_;
  std::lock_guard<std::mutex> guard(s.lock);
  const double t0 = nowMs();
  if (!s.tweenDevice(count, true, nullptr, nullptr, error)) {
    if (error.empty())
      error = "vvfg: the device in-betweens failed";
    return false;
  }
  if (s.timing)
    std::fprintf(fglog::debug_stream(), "[vvfg] device tween count=%u %.2f ms\n", count, nowMs() - t0);
  return true;
}

// 只提交，不做整条流的主机等待：每个 run 之后 `outDone[i]` 已在 lane 流上记好，消费方用
// deviceDstEvent()/markDstRead() 自己排序，主机只在下一次提交重绑源图前等一轮（见 tweenDevice）。
bool VfgSession::generateDeviceAsync(uint32_t count, void* sourcePrev, void* sourceCur,
                                     std::string& error) {
  Impl& s = *impl_;
  std::lock_guard<std::mutex> guard(s.lock);
  const double t0 = nowMs();
  if (!s.tweenDevice(count, false, static_cast<CUevent>(sourcePrev),
                     static_cast<CUevent>(sourceCur), error)) {
    if (error.empty())
      error = "vvfg: the device in-betweens failed";
    return false;
  }
  if (s.timing)
    std::fprintf(fglog::debug_stream(), "[vvfg] device submit count=%u %.2f ms\n", count, nowMs() - t0);
  return true;
}

void* VfgSession::deviceDstEvent(int slot) const {
  if (impl_->laneList.empty() || slot < 0 || slot >= 8)
    return nullptr;
  Impl::Lane& l = *impl_->laneList[0];
  if (!l.outDoneKnown[slot])
    return nullptr;  // 这一槽还没有 run 记过完成事件，没什么可等
  return static_cast<void*>(l.outDone[slot]);
}

// 消费方读完 dst[slot]（它自己的拷贝内核已排进 stream）之后记事件；lane 流下一次写该槽前等它。
bool VfgSession::markDstRead(int slot, void* stream, std::string& error) {
  Impl& s = *impl_;
  std::lock_guard<std::mutex> guard(s.lock);
  if (s.laneList.empty() || slot < 0 || slot >= 8 || !stream)
    return true;  // 还没绑定或槽号越界：没有消费可记
  Impl::Lane& l = *s.laneList[0];
  CUcontext prevCtx = nullptr;
  if (s.cuda.ctxPushCurrent(l.ctx) != 0) {
    error = "NVIDIA Video Frame Generation: the CUDA context could not be bound";
    return false;
  }
  const bool ok = s.cuda.eventRecord(l.outRead[slot], static_cast<CUstream>(stream)) == 0;
  if (ok)
    l.outReadKnown[slot] = true;
  else
    error = "NVIDIA Video Frame Generation: recording a finished dst read failed";
  s.cuda.ctxPopCurrent(&prevCtx);
  return ok;
}

// 让调用方的流排在最近一轮 run 之后（GPU 侧等待，不阻塞主机）：源上传要覆写 shared[0/1] 时用。
bool VfgSession::waitDeviceRuns(void* stream, std::string& error) {
  Impl& s = *impl_;
  std::lock_guard<std::mutex> guard(s.lock);
  if (s.laneList.empty() || !stream)
    return true;
  Impl::Lane& l = *s.laneList[0];
  const unsigned n = l.outCount;
  if (n == 0)
    return true;  // 还没有设备提交，没什么可排
  CUcontext prevCtx = nullptr;
  if (s.cuda.ctxPushCurrent(l.ctx) != 0) {
    error = "NVIDIA Video Frame Generation: the CUDA context could not be bound";
    return false;
  }
  const bool ok = s.cuda.streamWaitEvent(static_cast<CUstream>(stream), l.outDone[n - 1], 0) == 0;
  if (!ok)
    error = "NVIDIA Video Frame Generation: the source upload could not be ordered after the runs";
  s.cuda.ctxPopCurrent(&prevCtx);
  return ok;
}

bool VfgSession::generate(const PlaneView& prev, const PlaneView& cur, const PlaneView*, const PlaneView*,
                          uint64_t streamId, int64_t pairIndex, uint32_t multiFrameCount, uint32_t multiFrameIndex,
                          const fg::ColorFormat& format, const PlaneSink& out, GenerateResult& result,
                          std::string& error, uint32_t srcWidth, uint32_t srcHeight, bool superResolveOnly) {
  // Under super resolution with sr_order 0 the frame generator runs this session at the target size
  // while the clip hands in clip-sized planes: the packing below walks config.width/height, so it can
  // only read planes of that size. sr rejects every engine but vdlssg before a frame is requested,
  // so no caller reaches here that way.
  (void)srcWidth;
  (void)srcHeight;
  (void)superResolveOnly;
  Impl& s = *impl_;
  std::lock_guard<std::mutex> guard(s.lock);
  const double t0 = nowMs();

  // multiFrameCount = 1 is the midpoint, 2 gives thirds, 3 quarters, and so on.
  if (multiFrameIndex < 1 || multiFrameIndex > multiFrameCount || multiFrameCount < 1 || multiFrameCount > 7) {
    error = "NVIDIA Video Frame Generation: the frame index is out of range";
    return false;
  }
  if (!s.ensureLane(error))
    return false;

  // Single-lane batch CPU path: shared HostScheduler (two in-flight slots, next in-between of the
  // same pair submitted before the current one is waited/unpacked). lanes > 1 and VFG_BATCH=0 keep
  // their existing tween() paths.
  if (s.batch && s.laneList.size() == 1) {
    fg::HostRequest req;
    req.prev = &prev;
    req.cur = &cur;
    req.streamId = streamId;
    req.pairIndex = pairIndex;
    req.mfCount = multiFrameCount;
    req.mfIndex = multiFrameIndex;
    req.format = &format;
    req.sink = &out;
    if (!s.scheduler.run(s, req, result, error)) {
      if (error.empty())
        error = "vvfg: reading the generated frame back failed";
      return false;
    }
    result.suppressed = false;
    return true;
  }

  if (!s.tween(pairIndex, prev, cur, out, multiFrameIndex, multiFrameCount, format, error)) {
    if (error.empty())
      error = "vvfg: reading the generated frame back failed";
    return false;
  }
  result.suppressed = false;
  result.evaluateMs = nowMs() - t0;
  return true;
}

}  // namespace vfg

