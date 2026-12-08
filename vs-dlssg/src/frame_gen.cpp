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

#include "fg_filter.h"

#include "profiles.h"

#include <Windows.h>

#include <cstdio>
#include <cstdlib>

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
    std::fprintf(stderr, "[fg] plugin init, pin %s (module %p)\n", self ? "ok" : "FAILED", self);
  }

  // Built against the newest API the headers offer, but the core that loads us may be older, and
  // configPlugin refuses an apiVersion it does not have. Declare the lower of the two so the same
  // binary registers on 4.0 and on 4.1/4.2; anything 4.1+ only is checked at its call site.
  const int coreApi = vspapi->getAPIVersion();
  const int apiVersion = coreApi < VAPOURSYNTH_API_VERSION ? coreApi : VAPOURSYNTH_API_VERSION;
  vspapi->configPlugin("com.vapoursynth." FG_NS, FG_NS, FG_DESC, VS_MAKE_VERSION(0, 1), apiVersion,
                       0, plugin);
#ifdef FG_GPU_RESIDENT
  // The GPU-resident build takes and returns either kind of clip: `vnode:all` is the residency
  // modifier that forbids the core from inserting a GPUUpLoad/GPUDownload at the boundary, so the
  // filter itself sees the clip's frames as they really are and decides which path runs. A plain
  // `vnode` on the input would be completed with an automatic GPUDownload, which defeats the whole
  // point, and on the return side the core treats a GPU node under a plain `vnode` key as fatal.
  const char* const argString =
      "clip:vnode:all;multi:int:opt;mv:vnode:opt;proxy_dir:data:opt;gpu:int:opt;"
      "scene_threshold:float:opt;duplicate_threshold:float:opt;camera:int:opt;"
      "log:int:opt;force8bit:int:opt;preset:data:opt;"
      "mode:int:opt;sr:data:opt;sr_order:int:opt;resident:int:opt;";
  const char* const returnString = "clip:vnode:all;";
#else
  // The CPU-only build has no GPU path, so a GPU clip should be handed to it as host memory: the
  // plain argument type makes the core insert the GPUDownload on its own.
  const char* const argString =
      "clip:vnode;multi:int:opt;mv:vnode:opt;proxy_dir:data:opt;gpu:int:opt;"
      "scene_threshold:float:opt;duplicate_threshold:float:opt;camera:int:opt;"
      "log:int:opt;force8bit:int:opt;preset:data:opt;"
      "mode:int:opt;sr:data:opt;sr_order:int:opt;resident:int:opt;";
  const char* const returnString = "clip:vnode;";
#endif
  vspapi->registerFunction("FrameGen", argString, returnString, frameGenCreate, nullptr, plugin);
}
