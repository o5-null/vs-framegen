// One source, one engine per DLL (see profiles.h): vdlssg.dll runs DLSS-G, vxessfg.dll runs
// XeSS-FG, and the CUDA / FidelityFX engines get their own DLLs the same way. Nothing in this
// plugin picks an engine at runtime, so a package never carries a model it cannot run.
//
// N frames in -> multi*N frames out (multi = 2..8; VFG's single-context path needs count <= 7),
// over the same length of video: the output
// rate is the source's times multi and every output frame carries the duration and timestamp that
// put it on the doubled timeline. Slot 0 of each group is the source frame's pixels with a new
// property map; the remaining slots are frames the runtime synthesises from the surrounding pair,
// one evaluation per slot with its own multiFrameIndex. There is no temporal state between pairs:
// each pair runs reset -> previous -> current, so random access is safe and a distorted pair never
// leaks into the next one.
//
// Scene cuts come from the caller when the clip carries them: _SceneChangeNext on the last frame
// of a shot or _SceneChangePrev on the first frame of the next one, as K7sfunc's SCENE_DETECT and
// std.SCDetect write them. Only a clip with neither is measured here, and that fallback warns
// once: the threshold in fg_create.cpp is a stopgap, not a detector.
//
// Each build reads its runtime package from one folder beside this DLL (profiles.h): bin\dlss45,
// bin\xessfg, bin\vfg or bin\fsr4, or whatever proxy_dir names. The two NGX-backed engines get
// their sm_86 acceptance from the dlssg_for_sm86 proxy that their package carries.
//
// The filter is split by what each piece touches; see fg_filter.h for the map of the translation
// units. This file holds only the module entry point.

#include "common/fg_filter.h"
#include "common/fg_log.h"

#include "common/profiles.h"

#include <Windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

std::wstring fgModuleDirectory() {
  HMODULE self = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(&fgModuleDirectory), &self)) {
    return L".";
  }
  wchar_t path[MAX_PATH + 1]{};
  const DWORD len = GetModuleFileNameW(self, path, MAX_PATH);
  if (len == 0 || len >= MAX_PATH) return L".";
  std::wstring dir(path, len);
  const size_t slash = dir.find_last_of(L"\\/");
  return slash == std::wstring::npos ? L"." : dir.substr(0, slash);
}

// The VapourSynth function this plugin registers; it lives in fg_create.cpp.
void VS_CC frameGenCreate(const VSMap* in, VSMap* out, void* userData, VSCore* core,
                          const VSAPI* vsapi);

namespace {

// Crash locator for the interop mpv build, which has no debugger and no minidump: print the faulting
// module and the offset inside it, then let the process die as it would anyway. Gated by an
// environment variable so nothing is installed for ordinary users.
LONG WINAPI fgTraceCrash(EXCEPTION_POINTERS* info) {
  const EXCEPTION_RECORD* rec = info->ExceptionRecord;
  if (rec->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
  void* base = nullptr;
  RtlPcToFileHeader(rec->ExceptionAddress, &base);
  char path[MAX_PATH] = {0};
  if (base) GetModuleFileNameA(static_cast<HMODULE>(base), path, MAX_PATH);
  const unsigned long long offset =
      base ? static_cast<unsigned long long>(static_cast<char*>(rec->ExceptionAddress) -
                                             static_cast<char*>(base))
           : 0ull;
  FGLOG_E(FG_NS, "crash: access violation (%s %p) at %p in %s+0x%llx",
               rec->ExceptionInformation[0] ? "write" : "read",
               reinterpret_cast<void*>(rec->ExceptionInformation[1]), rec->ExceptionAddress, path,
               offset);
  // A null fault address says nothing about the caller, so walk a few frames and name each one by
  // module and offset; llvm-objdump on the DLL turns an offset back into a function. Resolved at run
  // time: the kernel32 import library this plugin links against has no RtlCaptureStackBackTrace, so
  // a direct call lands in a null IAT slot and hides the real fault behind a second one.
  using CaptureFrames = USHORT(WINAPI*)(ULONG, ULONG, void**, PULONG);
  CaptureFrames capture = nullptr;
  HMODULE k32 = GetModuleHandleA("kernel32.dll");
  if (k32) capture = reinterpret_cast<CaptureFrames>(GetProcAddress(k32, "RtlCaptureStackBackTrace"));
  if (!capture) {
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    if (ntdll) capture = reinterpret_cast<CaptureFrames>(GetProcAddress(ntdll, "RtlCaptureStackBackTrace"));
  }
  void* frames[16] = {0};
  const USHORT got = capture ? capture(0, 16, frames, nullptr) : 0;
  for (USHORT i = 0; i < got && i < 16; ++i) {
    void* frameBase = nullptr;
    RtlPcToFileHeader(frames[i], &frameBase);
    char framePath[MAX_PATH] = {0};
    if (frameBase) GetModuleFileNameA(static_cast<HMODULE>(frameBase), framePath, MAX_PATH);
    const char* name = strrchr(framePath, '\\');
    FGLOG_E(FG_NS, "crash:   #%u %p %s+0x%llx", unsigned(i), frames[i],
                 name ? name + 1 : framePath,
                 frameBase ? static_cast<unsigned long long>(static_cast<char*>(frames[i]) -
                                                            static_cast<char*>(frameBase))
                           : 0ull);
  }
  std::fflush(stderr);
  return EXCEPTION_CONTINUE_SEARCH;
}

void fgInstallCrashTrace() {
  const char* on = std::getenv("FG_TRACE_CRASH");
  if (on && *on) AddVectoredExceptionHandler(1, fgTraceCrash);
}

#if defined(FG_PLUGIN_VDLSSG) || defined(FG_PLUGIN_VXESSFG)
// These two engines ride a `version.dll` proxy (dlss45 / xessfg) that hooks NGX at load time. When
// the DLL is autoloaded (its folder listed in VAPOURSYNTH_EXTRA_PLUGIN_PATH) the proxy patches the
// wrong module -- whichever module the process looks like its render entry -- and the process dies
// inside NVSDK_NGX_D3D12_Init writing to a read-only section. Measured on 12-09: autoload 3/3 crash
// (dev/mpv, interop, isolated folder, 12-03 DLL alike), explicit std.LoadPlugin 5/6 and 6/6 fine.
// Autoload therefore has to fail loudly here instead of taking the host down with it; k7sfunc and
// the product use VPY_LOAD_PLUGIN, so they are unaffected. VDLSSG_ALLOW_AUTOLOAD=1 overrides.
bool fgAutoloadBlocked(const char** dirOut) {
  if (std::getenv("VDLSSG_ALLOW_AUTOLOAD")) return false;
  const char* list = std::getenv("VAPOURSYNTH_EXTRA_PLUGIN_PATH");
  if (!list || !*list) return false;

  HMODULE self = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(&fgAutoloadBlocked), &self)) {
    return false;
  }
  // static: the caller uses the string after we return, and a stack buffer would dangle
  static char moduleA[MAX_PATH + 1]{};
  if (GetModuleFileNameA(self, moduleA, MAX_PATH) == 0) return false;
  char* slash = std::strrchr(moduleA, '\\');
  if (!slash) return false;
  *slash = '\0';

  for (const char* p = list; *p;) {
    const char* end = std::strchr(p, ';');
    const size_t len = end ? size_t(end - p) : std::strlen(p);
    char entry[MAX_PATH + 1]{};
    size_t n = 0;
    for (size_t i = 0; i < len && n < MAX_PATH; ++i) {
      char c = p[i];
      if (c != '"' && c != ' ') {  // 忽略引号与空格，env 里两种写法都常见
        if (c == '/') c = '\\';    // 环境变量常写正斜杠，加载器两种都认
        entry[n++] = c;
      }
    }
    entry[n] = '\0';
    while (n > 3 && entry[n - 1] == '\\' && entry[n - 2] != ':') entry[--n] = '\0';
    if (n && _stricmp(entry, moduleA) == 0) {
      *dirOut = moduleA;
      return true;
    }
    p += len;
    if (*p == ';') ++p;
  }
  return false;
}
#endif

}  // namespace

VS_EXTERNAL_API(void) VapourSynthPluginInit2(VSPlugin* plugin, const VSPLUGINAPI* vspapi) {
  // Keep this DLL loaded for the life of the process. mpv seeks by destroying the VapourSynth core
  // (vf_vapoursynth_reset -> destroy_vs -> freeScript), and VSScript then FreeLibrary()s every plugin
  // the script loaded, which takes the static session in here with it. Pinning the module makes that
  // FreeLibrary() only drop a reference, so the engine session survives a frame-back-step and the
  // next filter can reuse it instead of starting the engine cold (see keepSessionAcrossFilters).
  HMODULE self = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                     reinterpret_cast<LPCWSTR>(&VapourSynthPluginInit2), &self);
  if (std::getenv("VSFG_KEEP_DEBUG")) {
    FGLOG_I(FG_NS, "plugin init: module=%p pin=%s", self, self ? "ok" : "FAILED");
  }

  // Built against the newest API the headers offer, but the core that loads us may be older, and
  // configPlugin refuses an apiVersion it does not have. Declare the lower of the two so the same
  // binary registers on 4.0 and on 4.1/4.2; anything 4.1+ only is checked at its call site.
  const int coreApi = vspapi->getAPIVersion();
  fgInstallCrashTrace();
#if defined(FG_PLUGIN_VDLSSG) || defined(FG_PLUGIN_VXESSFG)
  // Refuse to register from an autoloaded folder: the proxy would crash the host during NGX init
  // (see fgAutoloadBlocked). An empty namespace plus this line is a far better failure than a
  // SIGSEGV inside another module.
  const char* autoloadDir = nullptr;
  if (fgAutoloadBlocked(&autoloadDir)) {
    FGLOG_E(FG_NS,
                 "refused to register: this DLL sits in VAPOURSYNTH_EXTRA_PLUGIN_PATH (%s) and "
                 "would be autoloaded. Autoload is unsafe for this engine - the version.dll proxy "
                 "patches the wrong module and the host dies inside NVSDK_NGX_D3D12_Init. Load it "
                 "explicitly instead, e.g. core.std.LoadPlugin(r\"%s\\%s.dll\") (k7sfunc's "
                 "VPY_LOAD_PLUGIN already does). Set VDLSSG_ALLOW_AUTOLOAD=1 to try anyway.", autoloadDir, autoloadDir);
    std::fflush(stderr);
    return;
  }
#endif
  const int apiVersion = coreApi < VAPOURSYNTH_API_VERSION ? coreApi : VAPOURSYNTH_API_VERSION;
  vspapi->configPlugin("com.vapoursynth." FG_NS, FG_NS, FG_DESC, VS_MAKE_VERSION(0, 1), apiVersion,
                       0, plugin);
  // The CPU-only argument list. A GPU clip handed to it is completed with the core's own
  // GPUDownload, which is exactly the CPU path's contract.
  const char* const cpuArgs =
      "clip:vnode;multi:int:opt;mv:vnode:opt;proxy_dir:data:opt;gpu:int:opt;"
      "scene_threshold:float:opt;duplicate_threshold:float:opt;cadence_threshold:float:opt;"
      "camera:int:opt;"
      "log:int:opt;force8bit:int:opt;preset:data:opt;"
      "mode:int:opt;lanes:int:opt;sr:data:opt;sr_order:int:opt;sr_sharpness:float:opt;sr_preset:data:opt;resident:int:opt;provider:data:opt;anr_flow:data:opt;"
      "lsfg_perf:int:opt;lsfg_fp16:int:opt;lsfg_flow:float:opt;"
      "lsfg_color_space:data:opt;lsfg_transfer:data:opt;lsfg_dll:data:opt;"
      "lsfg_model:data:opt;lsfg_lossless_dll:data:opt;lsfg_vkd3d:data:opt;lsfg_cache_dir:data:opt;lsfg_crop:data:opt;"
      "xemfg_model:data:opt;xemfg_tensor_cores:int:opt;xemfg_tensor_cores_mask:data:opt;"
      "xemfg_scene_change_threshold:data:opt;xemfg_hdr10_flag:data:opt;xemfg_output_ring:int:opt;";
  const char* const cpuReturn = "clip:vnode;";
// One build switch for every bridge: the profile declares which engine has one (FG_RESIDENT) and
// build.bat sets FG_RESIDENT_BUILD when it compiled that bridge in, so this file never names an
// engine.
#if defined(FG_RESIDENT_BUILD)
  // The GPU-resident build takes and returns either kind of clip: `vnode:all` is the residency
  // modifier that forbids the core from inserting a GPUUpLoad/GPUDownload at the boundary, so the
  // filter itself sees the clip's frames as they really are and decides which path runs. A plain
  // `vnode` on the input would be completed with an automatic GPUDownload, which defeats the whole
  // point, and on the return side the core treats a GPU node under a plain `vnode` key as fatal.
  //
  // `vnode:all` only exists from API 4.3 (VapourSynth R82). An older core rejects the whole
  // registration with "unknown argument modifier 'all'", FrameGen then does not exist at all and the
  // user only sees one API MISUSE line. Degrade to the CPU registration instead and say why on
  // stderr, outside any log= gate: a user who lands here has no filter yet to switch logging on.
  const bool gpuRegistration = coreApi >= VS_MAKE_VERSION(4, 3);
  if (gpuRegistration) {
    vspapi->registerFunction(
        "FrameGen",
        "clip:vnode:all;multi:int:opt;mv:vnode:opt;proxy_dir:data:opt;gpu:int:opt;"
        "scene_threshold:float:opt;duplicate_threshold:float:opt;cadence_threshold:float:opt;"
        "camera:int:opt;"
        "log:int:opt;force8bit:int:opt;preset:data:opt;"
        "mode:int:opt;lanes:int:opt;sr:data:opt;sr_order:int:opt;sr_sharpness:float:opt;sr_preset:data:opt;resident:int:opt;provider:data:opt;anr_flow:data:opt;"
        "lsfg_perf:int:opt;lsfg_fp16:int:opt;lsfg_flow:float:opt;"
        "lsfg_color_space:data:opt;lsfg_transfer:data:opt;lsfg_dll:data:opt;"
        "lsfg_model:data:opt;lsfg_lossless_dll:data:opt;lsfg_vkd3d:data:opt;lsfg_cache_dir:data:opt;lsfg_crop:data:opt;"
        "xemfg_model:data:opt;xemfg_tensor_cores:int:opt;xemfg_tensor_cores_mask:data:opt;"
        "xemfg_scene_change_threshold:data:opt;xemfg_hdr10_flag:data:opt;xemfg_output_ring:int:opt;",
        "clip:vnode:all;", frameGenCreate, nullptr, plugin);
  } else {
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true)) {
      FGLOG_I(FG_NS,
                   "warning: the core reports API %d.%d, older than the 4.3 (VapourSynth R82) "
                   "this build's GPU-resident path needs: 'vnode:all' does not exist before it, and "
                   "a core that does not know that modifier refuses to register FrameGen at all. "
                   "Registering the CPU path instead; no frame stays on the GPU and resident= is "
                   "unavailable in this process. Use a VapourSynth built from R82 or newer to keep "
                   "frames device resident.", coreApi >> 16, coreApi & 0xffff);
      std::fflush(stderr);
    }
    vspapi->registerFunction("FrameGen", cpuArgs, cpuReturn, frameGenCreate, nullptr, plugin);
  }
#else
  vspapi->registerFunction("FrameGen", cpuArgs, cpuReturn, frameGenCreate, nullptr, plugin);
#endif
}
