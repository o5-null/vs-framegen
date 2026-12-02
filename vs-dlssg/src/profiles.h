// One profile per plugin. Every shipped DLL is a single engine, so a build selects exactly one
// profile and the shared filter code (frame_gen.cpp) fills in the names from it.
//
// A profile picks four things: the plugin's VapourSynth namespace and description, the engine and
// its session class, and the folder beside the DLL that holds that engine's runtime package. The
// four engines therefore ship side by side in one directory tree without knowing about each other.

#pragma once

#include "fg_types.h"

#if defined(FG_PLUGIN_VDLSSG) || defined(FG_PLUGIN_SRONT)

#define FG_NS "vdlssg"
#define FG_DESC "DLSS Frame Generation frame interpolation"
#define FG_ENGINE fg::Engine::Dlss
#define FG_SESSION_HEADER "ngx_session.h"
#define FG_SESSION_NS vdlssg
#define FG_SESSION_CLASS NgxSession
// The extracted DLSS 4.5 engine pack (version.dll proxy + dlssg_sm86\).
#define FG_PROXY_DIR L"dlss45"

#elif defined(FG_PLUGIN_VXESSFG)

#define FG_NS "vxessfg"
#define FG_DESC "XeSS-FG frame interpolation"
#define FG_ENGINE fg::Engine::Xess
#define FG_SESSION_HEADER "ngx_session.h"
#define FG_SESSION_NS vdlssg
#define FG_SESSION_CLASS NgxSession
// The same proxy package with Engine=XeSS in dlssg_sm86.ini: XeSS-FG model 15 runs on the proxy's
// own CUDA kernels, so libxess_fg.dll is not needed.
#define FG_PROXY_DIR L"xessfg"

#elif defined(FG_PLUGIN_VVFG)

#define FG_NS "vvfg"
#define FG_DESC "NVIDIA Video Frame Generation frame interpolation"
#define FG_ENGINE fg::Engine::Vfg
#define FG_SESSION_HEADER "vfg_session.h"
#define FG_SESSION_NS vfg
#define FG_SESSION_CLASS VfgSession
// Video Effects SDK 1.3 runtime (NVCVImage.dll, NVVideoEffects.dll, nvVFXVideoFrameGeneration.dll,
// cudart64_12.dll). The model is sm_89-only and gets unlocked in-process on Ampere.
#define FG_PROXY_DIR L"vfg"

#elif defined(FG_PLUGIN_VFSR4)

#define FG_NS "vfsr4"
#define FG_DESC "AMD FSR frame generation frame interpolation"
#define FG_ENGINE fg::Engine::Fsr4
#define FG_SESSION_HEADER "fsr4_session.h"
#define FG_SESSION_NS fsr4
#define FG_SESSION_CLASS Fsr4Session
// The SmoothMyVideo FSR bridge, AMD's FSR runtime, and the patched vkd3d-proton it runs on.
#define FG_PROXY_DIR L"fsr4"

#elif defined(FG_PLUGIN_VANR)

#define FG_NS "vanr"
#define FG_DESC "Apex Neural Rendering frame interpolation"
#define FG_ENGINE fg::Engine::Anr
#define FG_SESSION_HEADER "anr_session.h"
#define FG_SESSION_NS anr
#define FG_SESSION_CLASS AnrSession
// ANR keeps a rolling history of fed pairs inside the provider. A held pair never reaches
// session->generate(), so the next real evaluate would still interpolate against a stale pair.
// This switch makes the filter reset that history on every hold; the other engines have nothing
// equivalent and compile the call away.
#define FG_SESSION_RESET_ON_HOLD 1
// The Apex Neural Rendering FG package: dlssg\ (nvngx_dlssg.dll, nr_fg.ini, kernels, programs,
// path_table.json, size_table.json). The provider resolves everything relative to itself, so the
// whole "Apex Neural Rendering FG" folder lives under this directory.
#define FG_PROXY_DIR L"anr"

#elif defined(FG_PLUGIN_VANRVK)

// The same ANR package, driven through its Vulkan exports on a device this plugin creates itself:
// one command buffer evaluates every multi-frame slot and a single staging copy brings the RGB
// planes back, instead of the D3D12 session's bridge and per-slot readback. Output is still a
// plain CPU VapourSynth frame, so no VS Vulkan API is involved.
#define FG_NS "vanrvk"
#define FG_DESC "Apex Neural Rendering frame interpolation (Vulkan)"
#define FG_ENGINE fg::Engine::Anr
#define FG_SESSION_HEADER "anr_vk_session.h"
#define FG_SESSION_NS anrvk
#define FG_SESSION_CLASS AnrVkSession
#define FG_SESSION_RESET_ON_HOLD 1
#define FG_PROXY_DIR L"anr"

#else
#error "select a plugin profile: FG_PLUGIN_VDLSSG, FG_PLUGIN_VXESSFG, FG_PLUGIN_VVFG, FG_PLUGIN_VFSR4, FG_PLUGIN_VANR or FG_PLUGIN_VANRVK"
#endif

// Control build for the supersampling repro: the DLSS super resolution session without a frame
// generation feature in the process. It takes the vdlssg profile above (that is what sr_session.cpp
// is compiled under), so only the filter itself differs.
#ifdef FG_SR_ONLY
// All of the filter's inputs are argc/argv text: a VapourSynth filter cannot carry an argument list
// of its own, so they are fixed here.
#undef FG_NS
#undef FG_DESC
#define FG_NS "sront"
#define FG_DESC "DLSS super resolution only (control build, no frame generation)"
#endif
