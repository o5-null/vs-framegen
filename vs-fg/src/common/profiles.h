// One profile per plugin. Every shipped DLL is a single engine, so a build selects exactly one
// profile and the shared filter code (frame_gen.cpp) fills in the names from it.
//
// A profile picks four things: the plugin's VapourSynth namespace and description, the engine and
// its session class, and the folder beside the DLL that holds that engine's runtime package. The
// four engines therefore ship side by side in one directory tree without knowing about each other.

#pragma once

#include "common/fg_types.h"

#if defined(FG_PLUGIN_VDLSSG) || defined(FG_PLUGIN_SRONT)

#define FG_NS "vdlssg"
#define FG_DESC "DLSS Frame Generation frame interpolation"
#define FG_ENGINE fg::Engine::Dlss
#define FG_SESSION_HEADER "engines/ngx/ngx_session.h"
#define FG_SESSION_NS vdlssg
#define FG_SESSION_CLASS NgxSession
// The mfg Vulkan channel pipelines the next pair's first in-between; the filter asks for the
// source frame after the pair and hands it to setNextPairHint(). Other engines ignore it.
#define FG_SESSION_LOOKAHEAD 1
// The extracted DLSS 4.5 engine pack (version.dll proxy + dlssg_sm86\).
#define FG_PROXY_DIR L"dlss45"
// This engine has a GPU bridge in the tree (dlssg_gpu*.cpp). Whether a given build carries it is
// FG_RESIDENT_BUILD, set by build.bat once the 4.3 headers and CUDA are there; the sources below then
// reach the bridge through these three names and never mention the engine themselves.
#define FG_RESIDENT 1
#define FG_RESIDENT_NS dlssg::gpu
#define FG_RESIDENT_HEADER "engines/ngx/dlssg_gpu.h"
#define FG_RESIDENT_STAGE_HEADER "engines/ngx/dlssg_gpu_stage.h"

#elif defined(FG_PLUGIN_VXESSFG)

#define FG_NS "vxessfg"
#define FG_DESC "XeSS-FG frame interpolation"
#define FG_ENGINE fg::Engine::Xess
#define FG_SESSION_HEADER "engines/ngx/ngx_session.h"
#define FG_SESSION_NS vdlssg
#define FG_SESSION_CLASS NgxSession
#define FG_SESSION_LOOKAHEAD 1
// The same proxy package with Engine=XeSS in dlssg_sm86.ini: XeSS-FG model 15 runs on the proxy's
// own CUDA kernels, so libxess_fg.dll is not needed.
#define FG_PROXY_DIR L"xessfg"
// XeSS-FG goes through the same NGX frame generator as DLSS-G, so it shares the bridge in
// dlssg_gpu*.cpp (same five buffers, same kernels, same fence handshake). Compiled only in the
// builds that pass FG_RESIDENT_BUILD (build.bat builds them beside vdlssg's).
#define FG_RESIDENT 1
#define FG_RESIDENT_NS dlssg::gpu
#define FG_RESIDENT_HEADER "engines/ngx/dlssg_gpu.h"
#define FG_RESIDENT_STAGE_HEADER "engines/ngx/dlssg_gpu_stage.h"

#elif defined(FG_PLUGIN_VVFG)

#define FG_NS "vvfg"
#define FG_DESC "NVIDIA Video Frame Generation frame interpolation"
#define FG_ENGINE fg::Engine::Vfg
#define FG_SESSION_HEADER "engines/vfg/vfg_session.h"
#define FG_SESSION_NS vfg
#define FG_SESSION_CLASS VfgSession
// Video Effects SDK 1.3 runtime (NVCVImage.dll, NVVideoEffects.dll, nvVFXVideoFrameGeneration.dll,
// cudart64_12.dll). The model is sm_89-only and gets unlocked in-process on Ampere.
#define FG_PROXY_DIR L"vfg"
// The one engine whose bridge is shipped: frames stay on the device from the clip to the clip.
#define FG_RESIDENT 1
#define FG_RESIDENT_NS vfg::gpu
#define FG_RESIDENT_HEADER "engines/vfg/vfg_gpu.h"
#define FG_RESIDENT_STAGE_HEADER "engines/vfg/vfg_gpu_stage.h"

#elif defined(FG_PLUGIN_VFSR4)

#define FG_NS "vfsr4"
#define FG_DESC "AMD FSR frame generation frame interpolation"
#define FG_ENGINE fg::Engine::Fsr4
#define FG_SESSION_HEADER "engines/fsr4/fsr4_session.h"
#define FG_SESSION_NS fsr4
#define FG_SESSION_CLASS Fsr4Session
// The SmoothMyVideo FSR bridge, AMD's FSR runtime, and the patched vkd3d-proton it runs on.
#define FG_PROXY_DIR L"fsr4"

#elif defined(FG_PLUGIN_VANR)

#define FG_NS "vanr"
#define FG_DESC "Apex Neural Rendering frame interpolation"
#define FG_ENGINE fg::Engine::Anr
#define FG_SESSION_HEADER "engines/anr/anr_session.h"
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
#define FG_SESSION_HEADER "engines/anr/anr_vk_session.h"
#define FG_SESSION_NS anrvk
#define FG_SESSION_CLASS AnrVkSession
#define FG_SESSION_RESET_ON_HOLD 1
#define FG_PROXY_DIR L"anr"

#elif defined(FG_PLUGIN_VFLYHIGH)

// FlyHigh Engine (github.com/getflyhigh/flyhigh-engine): a wgpu (Vulkan/DX12) neural interpolator
// loaded at run time as flyhigh.dll from the engine package, so the plugin has no GPU SDK link.
#define FG_NS "vflyhigh"
#define FG_DESC "FlyHigh Engine frame interpolation"
#define FG_ENGINE fg::Engine::FlyHigh
#define FG_SESSION_HEADER "engines/flyhigh/flyhigh_session.h"
#define FG_SESSION_NS flyhigh
#define FG_SESSION_CLASS FlyHighSession
// The FlyHigh runtime (flyhigh.dll, dxcompiler.dll/dxil.dll) and its models\flyhighfg2 folder.
#define FG_PROXY_DIR L"flyhigh"

#elif defined(FG_PLUGIN_VLSFG)

// Lossless Scaling's LSFG engine (lsfg_model=3.1 default, or 4.0): 3.1 reads SPIR-V shaders out
// of the official lsfg-vk.dll; 4.0 translates Lossless.dll's DXBC shaders through libvkd3d-shader
// into a persistent SPIR-V cache. Both run on a Vulkan compute device the plugin creates itself.
// The CPU path transfers frames through host-mapped buffers; with the GPU-resident build the 3.1
// session runs on the core's Vulkan device and shares its buffers with CUDA.
#define FG_NS "vlsfg"
#define FG_DESC "Lossless Scaling (LSFG 3.1/4.0) frame interpolation"
#define FG_ENGINE fg::Engine::Lsfg
#define FG_SESSION_HEADER "engines/lsfg/lsfg_session.h"
#define FG_SESSION_NS lsfg
#define FG_SESSION_CLASS LsfgSession
// The filter hands the session the next pair's current frame (srcA+2) for the last in-between of
// a pair, so the CPU path can submit the next pair before this frame is waited and unpacked.
#define FG_SESSION_LOOKAHEAD 1
// A staged package holds lsfg-vk.dll here; proxy_dir= may instead point at the Steam install folder.
#define FG_PROXY_DIR L"lsfg"
#define FG_RESIDENT 1
#define FG_RESIDENT_NS lsfg::gpu
#define FG_RESIDENT_HEADER "engines/lsfg/lsfg_gpu.h"
#define FG_RESIDENT_STAGE_HEADER "engines/lsfg/lsfg_gpu_stage.h"

#else
#error "select a plugin profile: FG_PLUGIN_VDLSSG, FG_PLUGIN_VXESSFG, FG_PLUGIN_VVFG, FG_PLUGIN_VFSR4, FG_PLUGIN_VANR, FG_PLUGIN_VANRVK, FG_PLUGIN_VFLYHIGH or FG_PLUGIN_VLSFG"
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

// GPU-resident capability, in two levels:
//   FG_RESIDENT        the engine has a bridge in the tree (declared by the profile above);
//   FG_RESIDENT_BUILD  this build compiled it in (build.bat defines it when the VapourSynth 4.3
//                      headers and the CUDA toolkit are there and the bridge's TUs are in the link).
// The shared core (fg_create.cpp, fg_filter.cpp, frame_gen.cpp) only ever names FG_RESIDENT_NS and
// the two headers, so adding a bridge to another engine is a profile change plus its own TUs.
// frame_gen.cpp keys the `vnode:all` registration -- and the CPU fallback with its one-time warning
// for cores older than API 4.3 -- on FG_RESIDENT_BUILD.
#ifdef FG_RESIDENT_BUILD
#ifndef FG_RESIDENT
#error "FG_RESIDENT_BUILD is set for a profile whose engine has no GPU bridge"
#endif
#endif
