// The filter instance and the contract between the pieces of the filter.
//
// frame_gen.cpp used to hold everything: the scene measurement, the property writers, the per-frame
// pipeline and the parameter parsing. The four engines share all of it and only differ by
// profiles.h, so the parts are split by what they touch:
//
//   fg_scene.{h,cpp}   the one host-side measurement per pair (cut distance, duplicate difference)
//   fg_props.{h,cpp}   frame-property readers and writers, and the held-frame copy
//   fg_filter.cpp      the per-frame pipeline: getFrame() and the pair it resolves
//   fg_create.cpp      frameGenCreate(): parameter parsing and session ownership
//   frame_gen.cpp      VapourSynthPluginInit2() and the module-level notes
//
// This header holds what more than one of them needs: FilterData (the instance) plus the few
// helpers fg_create.cpp calls back into. Nothing here is exported from a DLL.

#pragma once

#include "common/fg_props.h"
#include "common/fg_scene.h"
#include "common/fg_types.h"
#include "common/profiles.h"
#include "common/fg_log.h"

// The profile names the engine's session header; everything in it is declared by profiles.h above.
#include FG_SESSION_HEADER
// A build with a GPU bridge also sees that bridge's API header here, so every shared translation unit
// can name FG_RESIDENT_NS without knowing which engine it wraps.
#ifdef FG_RESIDENT_BUILD
#include FG_RESIDENT_HEADER
#endif

#include <VapourSynth4.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>

// The one backend this DLL was built with; same four calls whichever engine it is. The header it
// lives in is named by the profile (FG_SESSION_HEADER, included above), so the qualified name can be
// spelled directly: FG_SESSION_NS is the namespace, FG_SESSION_CLASS the class inside it.
using Session = FG_SESSION_NS::FG_SESSION_CLASS;
// A filter failure must reach the console, not only the OSD: VapourSynth passes mapSetError /
// setFilterError text to mpv at a log level most users never open, so mirror it to stderr.
inline void fgError(const VSAPI* vsapi, VSMap* out, const std::string& msg) {
  FGLOG_E(FG_NS, "%s", msg.c_str());
  std::fflush(stderr);
  vsapi->mapSetError(out, msg.c_str());
}
inline void fgFrameError(const VSAPI* vsapi, VSFrameContext* frameCtx, const std::string& msg) {
  FGLOG_E(FG_NS, "%s", msg.c_str());
  std::fflush(stderr);
  vsapi->setFilterError(msg.c_str(), frameCtx);
}

// The filter instance behind one vs.FrameGen() call. Owned by the filter the core creates and freed
// by freeFilter() (fg_filter.cpp), which is also the only place the session is handed back.
struct FilterData {
  const VSAPI* vsapi = nullptr;
  VSNode* node = nullptr;
  // Optional motion clip: plane 0 = horizontal, plane 1 = vertical, in pixels, pointing from a
  // frame back to the one before it. Frame k holds the field for source frame k.
  VSNode* mvNode = nullptr;
  // The motion clip's own geometry: the full frame size, or half of it when the estimator emits one
  // vector per 2x2 block (fg_create.cpp allows both). The engine and the SR session resample it.
  int mvWidth = 0;
  int mvHeight = 0;
  VSVideoInfo vi{};
  // Layout the clip hands in and the output must match; the colour encoding is refreshed per pair
  // from the source frame's properties.
  fg::ColorFormat format;
  Session* session = nullptr;
  // Identifies this filter's frame stream for the shared session's pair cache, so a second clip in
  // the same process does not inherit the first one's "pair 0 already seeded" state.
  uint64_t streamId = 0;
  // Gradient-orientation distance above which a pair is a cut; 0 disables the built-in detector.
  double sceneThreshold = 0.12;
  // Block-max luma difference below which a pair is a duplicate and the source frame is copied.
  // The scale is [0,1] luma units, so 1.0 is the top of the range and means "every pair is a
  // duplicate": the test is then answered without measuring anything. 0 disables the test.
  double duplicateThreshold = 0.005;
  // 一拍二 / 一拍三（非驻留路径）：blockMax 低于它就判为同一组；>0 时启用组调度，
  // 同时 duplicateThreshold 不再用于整组复制。边界结果按对缓存，顺序取帧时每帧只新测一条。
  double cadenceThreshold = 0.0;
  // 源对测量缓存：同一对会被 multi-1 个输出 slot 反复判定，cadence 窗口也会重测相邻对；
  // 按「首帧号 + 色彩格式」保留最近几对，同一对只跑一次 measureScene。
  fg::SceneMeasureCache sceneCache;
  bool log = false;
  int numFrames = 0;
  // Output frames per source frame: 2 = one interpolated frame per pair, up to 6 = five. Every
  // slot past the first is one DLSS-G evaluation with its own multiFrameIndex.
  int multi = 2;
  // Output rate, already reduced. Zero when the source declares no rate: then the per-frame
  // duration props are left exactly as the source wrote them.
  fg::Timeline timeline;
  // Which scene detector owns this clip, decided once: 0 = nothing seen yet, 1 = the caller's
  // flags, 2 = the built-in measurement. Marking only the cut frames is a normal convention for
  // an outside detector, so "this pair has no flag" must not mean "ask the built-in detector":
  // that would put a second opinion beside the caller's on every ordinary pair. External wins
  // from the first flagged pair onward; internal only runs while no flag has ever appeared.
  std::atomic<int> sceneMode{0};
  // Camera description passed to the runtime; see fg::Config::camera.
  int camera = 0;
  // Super resolution target, copied from fg::Config. 0 means the filter is off and every output
  // frame keeps the clip's own size; otherwise the node reports srWidth x srHeight and each source
  // frame is upscaled before it is either repeated or interpolated (srOrder 0) or every output frame
  // is upscaled after interpolation (srOrder 1).
  int srWidth = 0;
  int srHeight = 0;
  int srOrder = 0;
  // DLAA: the SR pass runs at the clip's own size, so there is no srWidth and the node keeps its
  // geometry; sr_sharpness is the only thing the pass does. Set from fg::Config::srWidth == 0 with
  // an explicit sr argument.
  bool srDlaa = false;
  // DLSS sharpness handed to every SR evaluation (fg::Config::sharpness).
  float srSharpness = 0.0f;
  // Everything SrSession::acquire needs, so the upscale pass can find the same session the engine
  // path uses. Only srWidth/srHeight differ from the frame generator's config.
  fg::Config srConfig;
  // Set when an SR pass cannot be requested for this clip at all (a SR source that is not RGBS: the
  // session refuses YUV and the chain would otherwise fail on every frame). Checked once in
  // fg_create.cpp; a frame then runs the plain frame generator instead of erroring out.
  bool srUnavailable = false;
#ifdef FG_RESIDENT_BUILD
  // The GPU bridge's state for this filter instance (FG_RESIDENT_STAGE_HEADER); null on the CPU
  // path. Kept as void* so this header carries no CUDA or Vulkan includes: only the bridge's own
  // translation units see the real type, and fg_filter.cpp reaches it through FG_RESIDENT_NS.
  void* gpuStage = nullptr;
#endif
};

// The filter entry points, so a caller in another translation unit can name them.
const VSFrame* VS_CC getFrame(int n, int activationReason, void* instanceData, void** frameData,
                              VSFrameContext* frameCtx, VSCore* core, const VSAPI* vsapi);
void VS_CC freeFilter(void* instanceData, VSCore* core, const VSAPI* vsapi);

// The directory this DLL lives in: the proxy and its runtime folder are expected beside it.
std::wstring fgModuleDirectory();
