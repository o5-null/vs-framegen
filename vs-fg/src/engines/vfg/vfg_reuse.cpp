// vfg_reuse.cpp - skip the FrameIndex-independent prefix of the Video Frame Generation network.
//
// Every in-between of a pair recomputes the whole graph from the two source frames. The first
// `prefix` kernels (downscale + conv trunk for low/medium, the dim32 prefix for high) read only the
// pair's sources, which stay fixed for every in-between of the pair, so in-betweens after the first
// can skip them and run only the tail that actually depends on FrameIndex. The tail reads the
// prefix's outputs from the model's own scratch buffers:
//   - low (model_small):  the tail overwrites 2 of the 3 ranges the prefix writes; those ranges are
//                         snapshotted into a device shadow after the first full run of the pair and
//                         copied back before every reuse run.
//   - medium (model_medium): same idea with 6 overlap ranges whose offsets are fractions of the
//                         first scratch allocation (see buildPlan).
//   - high (dim32_native): the tail does not touch the prefix outputs at all, so reuse is only
//                         "skip the first 130 launches and the two source uploads".
// All shadow copies are enqueued on the effect's own stream around NvVFX_Run, so stream ordering
// puts the snapshot after the prefix and the restore before the first tail kernel; no host wait is
// added. A run whose launch profile does not match the validated one turns reuse off for that
// effect and falls back to full runs.
//
// The hooks are written into the model DLL's import table (vfg_plugin_pin.cpp's patchIat), so only
// calls the model makes itself pass through here. Each lane owns one EffectReuse, selected while a
// load or a run bracket is open on the calling thread.

#include "engines/vfg/vfg_internal.h"

#include <windows.h>

#include <cstring>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace vfg {

// Per-effect reuse state. Defined here (not in the header) because only this file touches fields.
struct EffectReuse {
  struct Alloc {
    unsigned long long ptr = 0;
    size_t size = 0;
  };
  struct Seg {
    unsigned long long src = 0;     // device address of the overlapped range in the model's scratch
    unsigned long long shadow = 0;  // matching range in the shadow buffer
    size_t len = 0;
  };
  unsigned mode = 1;  // model tier: 0 low, 1 medium, 2 high
  unsigned width = 0, height = 0;
  bool planValid = false;  // a validated reuse plan for this effect exists
  bool validated = false;  // a full run matched the expected launch profile
  bool failed = false;     // profile mismatch or restore failure: reuse permanently off
  unsigned prefix = 0;     // launches to skip on reuse runs
  unsigned total = 0;      // launches of a steady full run
  const char* boundaryName = nullptr;  // expected kernel at launch index prefix-1
  const char* tailName = nullptr;      // expected kernel at launch index prefix
  std::vector<Alloc> loadAllocs;       // allocations seen during the load bracket, in call order
  std::vector<Seg> segs;               // overlap ranges (empty for the high tier)
  unsigned long long shadow = 0;
  size_t shadowBytes = 0;
  // Per-run state, filled by the hooks while this effect is active on the thread.
  bool pairHasFull = false;  // current pair has a validated full run to reuse
  bool curReuse = false;
  unsigned launchIdx = 0;
  unsigned uploads = 0;
  unsigned skippedLaunches = 0;
  unsigned skippedUploads = 0;
  bool boundaryOk = false;
  bool tailOk = false;
  bool snapTaken = false;
  bool snapOk = true;
  unsigned fullRuns = 0, reuseRuns = 0;
  EffectReuse* savedActive = nullptr;
};

namespace {

using CUresult = int;
using CUfunction = void*;
using CUmodule = void*;
using CUstream = void*;
using CUdeviceptr = unsigned long long;

// Mirrors CUDA_MEMCPY2D from cuda.h; only the fields the upload filter reads are named.
struct Memcpy2D {
  size_t srcXInBytes, srcY;
  int srcMemoryType;
  const void* srcHost;
  CUdeviceptr srcDevice;
  void* srcArray;
  size_t srcPitch;
  size_t dstXInBytes, dstY;
  int dstMemoryType;
  void* dstHost;
  CUdeviceptr dstDevice;
  void* dstArray;
  size_t dstPitch;
  size_t WidthInBytes;
  size_t Height;
};
constexpr int kMemTypeDevice = 2;
constexpr int kMemTypeArray = 3;

using PfnLaunch = CUresult (*)(CUfunction, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned,
                               CUstream, void**, void**);
using PfnMemcpy2D = CUresult (*)(const Memcpy2D*, CUstream);
using PfnAlloc = CUresult (*)(CUdeviceptr*, size_t);
using PfnFree = CUresult (*)(CUdeviceptr);
using PfnDtoD = CUresult (*)(CUdeviceptr, CUdeviceptr, size_t, CUstream);
using PfnGetFunction = CUresult (*)(CUfunction*, CUmodule, const char*);

PfnLaunch g_realLaunch = nullptr;
PfnMemcpy2D g_real2D = nullptr;
PfnAlloc g_realAlloc = nullptr;
PfnFree g_realFree = nullptr;
PfnDtoD g_realDtoD = nullptr;
PfnGetFunction g_realGetFunction = nullptr;
bool g_hooksReady = false;

std::mutex g_funcMu;
std::unordered_map<void*, std::string> g_funcNames;

std::mutex g_statesMu;
std::vector<EffectReuse*> g_states;

// Thread-local brackets: g_active during a Run, g_load during NvVFX_Load.
thread_local EffectReuse* g_active = nullptr;
thread_local EffectReuse* g_load = nullptr;

bool nameIs(CUfunction f, const char* expected) {
  if (!f || !expected)
    return false;
  std::lock_guard<std::mutex> lock(g_funcMu);
  const auto it = g_funcNames.find(f);
  return it != g_funcNames.end() && it->second == expected;
}

int hookLaunchKernel(CUfunction f, unsigned gx, unsigned gy, unsigned gz, unsigned bx, unsigned by, unsigned bz,
                     unsigned shmem, CUstream stream, void** params, void** extra) {
  EffectReuse* s = g_active;
  if (!s)
    return g_realLaunch(f, gx, gy, gz, bx, by, bz, shmem, stream, params, extra);
  const unsigned idx = s->launchIdx++;
  if (s->curReuse) {
    if (idx < s->prefix) {
      s->skippedLaunches++;
      return 0;
    }
    return g_realLaunch(f, gx, gy, gz, bx, by, bz, shmem, stream, params, extra);
  }
  const CUresult rc = g_realLaunch(f, gx, gy, gz, bx, by, bz, shmem, stream, params, extra);
  if (rc == 0 && idx == s->prefix - 1) {
    s->boundaryOk = nameIs(f, s->boundaryName);
    if (s->boundaryOk && !s->segs.empty() && !s->snapTaken && !s->failed) {
      // Ordered on `stream` right after the last prefix kernel, before the tail starts.
      for (const auto& seg : s->segs) {
        if (!g_realDtoD || g_realDtoD(seg.shadow, seg.src, seg.len, stream) != 0)
          s->snapOk = false;
      }
      s->snapTaken = true;
    }
  } else if (rc == 0 && idx == s->prefix) {
    s->tailOk = nameIs(f, s->tailName);
  }
  return rc;
}

int hookMemcpy2DAsync(const Memcpy2D* p, CUstream stream) {
  EffectReuse* s = g_active;
  if (s && p && p->srcMemoryType == kMemTypeDevice && p->dstMemoryType == kMemTypeArray) {
    // The two source-frame uploads at the start of a run: reuse runs keep the arrays the full run
    // uploaded, and copy the downloaded output back (array -> device) as usual.
    if (s->curReuse) {
      s->skippedUploads++;
      return 0;
    }
    s->uploads++;
  }
  return g_real2D(p, stream);
}

int hookMemAlloc(CUdeviceptr* ptr, size_t bytes) {
  const CUresult rc = g_realAlloc(ptr, bytes);
  if (rc == 0 && g_load && ptr)
    g_load->loadAllocs.push_back({*ptr, bytes});
  return rc;
}

int hookMemFree(CUdeviceptr ptr) {
  if (g_load) {
    auto& list = g_load->loadAllocs;
    for (auto it = list.begin(); it != list.end(); ++it) {
      if (it->ptr == ptr) {
        list.erase(it);
        break;
      }
    }
  }
  // A scratch buffer of an armed effect freed while no load is running means the model tore its
  // memory down; the shadow ranges would dangle, so turn reuse off for that effect.
  std::lock_guard<std::mutex> lock(g_statesMu);
  for (EffectReuse* s : g_states) {
    if (s->planValid && !s->failed) {
      for (const auto& seg : s->segs) {
        if (ptr >= seg.src && ptr < seg.src + seg.len) {
          s->failed = true;
          FGLOG_W("vvfg", "prefix reuse disabled: model freed a tracked scratch buffer");
        }
      }
    }
  }
  return g_realFree(ptr);
}

int hookModuleGetFunction(CUfunction* fn, CUmodule mod, const char* name) {
  const CUresult rc = g_realGetFunction(fn, mod, name);
  if (rc == 0 && fn && name) {
    std::lock_guard<std::mutex> lock(g_funcMu);
    g_funcNames[*fn] = name;
  }
  return rc;
}

template <typename T>
bool resolveOne(HMODULE mod, const char* name, const char* alt, T& out) {
  FARPROC p = GetProcAddress(mod, name);
  if (!p && alt)
    p = GetProcAddress(mod, alt);
  out = reinterpret_cast<T>(p);
  return p != nullptr;
}

bool addSeg(EffectReuse* s, const EffectReuse::Alloc& a, size_t off, size_t len) {
  if (off > a.size || len > a.size - off)
    return false;
  EffectReuse::Seg seg;
  seg.src = a.ptr + off;
  seg.shadow = 0;
  seg.len = len;
  s->segs.push_back(seg);
  return true;
}

}  // namespace

bool reuseOn() {
  static const bool on = [] {
    const char* value = std::getenv("VFG_REUSE");
    return !(value && *value && *value == '0');
  }();
  return on;
}

bool reuseResolve() {
  HMODULE mod = GetModuleHandleW(L"nvcuda.dll");
  if (!mod)
    return false;
  const bool ok = resolveOne(mod, "cuLaunchKernel", nullptr, g_realLaunch) &&
                  resolveOne(mod, "cuMemcpy2DAsync_v2", "cuMemcpy2DAsync", g_real2D) &&
                  resolveOne(mod, "cuMemAlloc_v2", "cuMemAlloc", g_realAlloc) &&
                  resolveOne(mod, "cuMemFree_v2", "cuMemFree", g_realFree) &&
                  resolveOne(mod, "cuMemcpyDtoDAsync_v2", "cuMemcpyDtoDAsync", g_realDtoD) &&
                  resolveOne(mod, "cuModuleGetFunction", nullptr, g_realGetFunction);
  g_hooksReady = ok;
  return ok;
}

void* reuseHookFor(const char* importName) {
  if (!g_hooksReady || !importName)
    return nullptr;
  if (std::strcmp(importName, "cuLaunchKernel") == 0)
    return reinterpret_cast<void*>(&hookLaunchKernel);
  if (std::strcmp(importName, "cuMemcpy2DAsync_v2") == 0 || std::strcmp(importName, "cuMemcpy2DAsync") == 0)
    return reinterpret_cast<void*>(&hookMemcpy2DAsync);
  if (std::strcmp(importName, "cuMemAlloc_v2") == 0 || std::strcmp(importName, "cuMemAlloc") == 0)
    return reinterpret_cast<void*>(&hookMemAlloc);
  if (std::strcmp(importName, "cuMemFree_v2") == 0 || std::strcmp(importName, "cuMemFree") == 0)
    return reinterpret_cast<void*>(&hookMemFree);
  if (std::strcmp(importName, "cuModuleGetFunction") == 0)
    return reinterpret_cast<void*>(&hookModuleGetFunction);
  return nullptr;
}

EffectReuse* reuseCreate(unsigned mode, unsigned width, unsigned height) {
  if (!reuseOn())
    return nullptr;
  auto* s = new EffectReuse();
  s->mode = mode;
  s->width = width;
  s->height = height;
  std::lock_guard<std::mutex> lock(g_statesMu);
  g_states.push_back(s);
  return s;
}

void reuseDestroy(EffectReuse* s) {
  if (!s)
    return;
  if (g_active == s)
    g_active = nullptr;
  if (g_load == s)
    g_load = nullptr;
  if (s->shadow && g_realFree)
    g_realFree(s->shadow);
  s->shadow = 0;
  {
    std::lock_guard<std::mutex> lock(g_statesMu);
    for (auto it = g_states.begin(); it != g_states.end(); ++it) {
      if (*it == s) {
        g_states.erase(it);
        break;
      }
    }
  }
  delete s;
}

void reuseBeginLoad(EffectReuse* s) {
  if (!s)
    return;
  s->loadAllocs.clear();
  s->planValid = false;
  g_load = s;
}

void reuseEndLoad(EffectReuse* s) {
  g_load = nullptr;
  if (!s || s->failed)
    return;
  if (!g_hooksReady) {
    FGLOG_W("vvfg", "prefix reuse off: nvcuda reuse hooks are unavailable");
    return;
  }
  const auto& a = s->loadAllocs;
  bool ok = false;
  const char* why = "unrecognized model layout";
  if (s->mode == 0) {
    if (a.size() == 5 && a[0].size == 10967040u && a[1].size == 8355840u && a[2].size == 4177920u &&
        a[3].size == 2460672u && a[4].size == 131072u) {
      s->prefix = 20;
      s->total = 25;
      s->boundaryName = "model_small_attn2";
      s->tailName = "model_small_depth_to_space";
      ok = addSeg(s, a[0], 0, 2088960) && addSeg(s, a[1], 0, 2088960);
      why = "low tier overlap out of bounds";
    } else {
      why = "low tier allocation layout";
    }
  } else if (s->mode == 1) {
    if (a.size() == 5 && a[0].size % 61 == 0) {
      const size_t U = a[0].size / 61;
      if (a[0].size == 61u * U && a[1].size == 32u * U && a[2].size == 96u * U && a[3].size == 9473536u &&
          a[4].size == 131072u) {
        s->prefix = 20;
        s->total = 29;
        s->boundaryName = "model_medium_attn2";
        s->tailName = "model_medium_depth_to_space";
        ok = addSeg(s, a[0], 21u * U, 4177920) && addSeg(s, a[1], 0, 4177920) &&
             addSeg(s, a[2], 0, 8355840) && addSeg(s, a[2], 24u * U, 1827840) &&
             addSeg(s, a[2], 56u * U, 4177920) && addSeg(s, a[2], 88u * U, 1044480);
        why = "medium tier overlap out of bounds";
      } else {
        why = "medium tier allocation sizes";
      }
    } else {
      why = "medium tier allocation layout";
    }
  } else if (s->mode == 2) {
    // High allocates its scratch lazily inside the first run; its tail does not overlap the prefix
    // outputs, so no shadow is needed and the first steady run validates the launch profile.
    s->prefix = 130;
    s->total = 150;
    s->boundaryName = "dim32_native_prefix_resize";
    s->tailName = "dim32_native_block0_concat_nhwc_padded";
    ok = true;
  }
  if (!ok) {
    s->segs.clear();
    FGLOG_W("vvfg", "prefix reuse off (mode=%u %ux%u): %s", s->mode, s->width, s->height, why);
    return;
  }
  size_t totalBytes = 0;
  for (auto& seg : s->segs) {
    seg.shadow = totalBytes;
    totalBytes += seg.len;
  }
  if (totalBytes > 0) {
    if (!g_realAlloc || g_realAlloc(&s->shadow, totalBytes) != 0) {
      s->segs.clear();
      s->shadow = 0;
      FGLOG_W("vvfg", "prefix reuse off: the %zu-byte shadow buffer could not be allocated", totalBytes);
      return;
    }
    for (auto& seg : s->segs)
      seg.shadow += s->shadow;
  }
  s->shadowBytes = totalBytes;
  s->planValid = true;
  s->validated = false;
  s->pairHasFull = false;
}

void reuseResetPair(EffectReuse* s) {
  if (!s)
    return;
  // A new pair is bound: the next run of the pair must be a full run (it also refreshes the shadow).
  s->pairHasFull = false;
}

bool reuseBeginRun(EffectReuse* s, void* stream) {
  if (!s || !s->planValid || s->failed)
    return false;
  bool reuse = s->pairHasFull;
  if (reuse && !s->segs.empty()) {
    bool ok = g_realDtoD != nullptr;
    for (const auto& seg : s->segs) {
      if (!ok)
        break;
      if (g_realDtoD(seg.src, seg.shadow, seg.len, static_cast<CUstream>(stream)) != 0)
        ok = false;
    }
    if (!ok) {
      s->failed = true;
      s->pairHasFull = false;
      reuse = false;
      FGLOG_W("vvfg", "prefix reuse disabled: restoring the overlap from the shadow failed");
    }
  }
  s->curReuse = reuse;
  s->launchIdx = 0;
  s->uploads = 0;
  s->skippedLaunches = 0;
  s->skippedUploads = 0;
  s->boundaryOk = false;
  s->tailOk = false;
  s->snapTaken = false;
  s->snapOk = true;
  s->savedActive = g_active;
  g_active = s;
  return true;
}

void reuseEndRun(EffectReuse* s, int rc) {
  if (!s)
    return;
  g_active = s->savedActive;
  s->savedActive = nullptr;
  if (s->failed || !s->planValid) {
    s->pairHasFull = false;
    return;
  }
  if (rc != 0) {
    s->pairHasFull = false;
    return;
  }
  if (s->curReuse) {
    s->reuseRuns++;
    if (s->skippedLaunches != s->prefix || s->skippedUploads != 2 || s->launchIdx > s->total) {
      s->failed = true;
      s->pairHasFull = false;
      FGLOG_W("vvfg",
              "prefix reuse disabled: reuse run profile changed (mode=%u launches=%u skipped=%u uploads=%u)",
              s->mode, s->launchIdx, s->skippedLaunches, s->skippedUploads);
    }
    return;
  }
  s->fullRuns++;
  const bool profileOk =
      s->launchIdx == s->total && s->uploads == 2 && s->boundaryOk && s->tailOk && s->snapOk;
  if (profileOk) {
    if (!s->validated) {
      s->validated = true;
      FGLOG_I("vvfg", "prefix reuse on: mode=%u %ux%u prefix=%u tail=%u shadow=%zu bytes", s->mode, s->width,
              s->height, s->prefix, s->total - s->prefix, s->shadowBytes);
    }
    s->pairHasFull = true;
    return;
  }
  if (!s->validated && s->launchIdx > s->total) {
    // The first run after the model load carries one-time weight-pack kernels (high tier); let the
    // next full run validate the steady-state profile instead.
    s->pairHasFull = false;
    return;
  }
  s->failed = true;
  s->pairHasFull = false;
  FGLOG_W("vvfg",
          "prefix reuse disabled: unexpected run profile (mode=%u launches=%u expected=%u uploads=%u boundary=%d "
          "tail=%d snap=%d)",
          s->mode, s->launchIdx, s->total, s->uploads, s->boundaryOk ? 1 : 0, s->tailOk ? 1 : 0,
          s->snapOk ? 1 : 0);
}

}  // namespace vfg
