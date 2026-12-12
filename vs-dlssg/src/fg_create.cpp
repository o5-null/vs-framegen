// frameGenCreate(): the vs.FrameGen() constructor.
//
// Everything here runs once per filter creation and never on the frame path: validating the clip,
// resolving the engine package folder, parsing the parameters (each one either taken or refused
// with an error that names the engine it would apply to), and taking ownership of the engine
// session the per-frame pipeline will use.

#include "fg_filter.h"

#include "fg_props.h"
#include "fg_types.h"
#include "profiles.h"

#ifdef FG_RESIDENT_BUILD
#include FG_RESIDENT_HEADER
#endif

#include <Windows.h>

#include <cmath>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <numeric>
#include <string>

namespace {

using fg::ColorFormat;
using fg::ColorSpace;
using fg::Config;
using fg::Engine;
using fg::engineMaxMulti;
using fg::engineName;

// Converts a UTF-8 parameter string to a wide path. Empty input gives an empty string.
std::wstring wideFromUtf8(const char* text) {
  if (!text || !*text) return std::wstring();
  const int need = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
  if (need <= 0) return std::wstring();
  std::wstring wide(size_t(need), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text, -1, &wide[0], need);
  if (!wide.empty()) wide.pop_back();  // drop the terminator MultiByteToWideChar counted
  return wide;
}

bool isProxyDir(const std::wstring& dir) {
  // One runtime file stands for each package: version.dll for dlss45/xessfg (the sm_86 proxy),
  // nvVFXVideoFrameGeneration.dll for vfg, the bridge for fsr4, nr_fg.ini for the ANR pack.
  return GetFileAttributesW((dir + L"\\version.dll").c_str()) != INVALID_FILE_ATTRIBUTES ||
         GetFileAttributesW((dir + L"\\nvVFXVideoFrameGeneration.dll").c_str()) !=
             INVALID_FILE_ATTRIBUTES ||
         GetFileAttributesW((dir + L"\\smv_fsrfg_bridge.dll").c_str()) != INVALID_FILE_ATTRIBUTES ||
         GetFileAttributesW((dir + L"\\nr_fg.ini").c_str()) != INVALID_FILE_ATTRIBUTES;
}

// Where the engine's runtime package lives: proxy_dir when the script named one, otherwise the
// engine's own folder beside this DLL when it holds a package, otherwise this DLL's folder.
std::wstring resolveProxyDir(const VSAPI* vsapi, const VSMap* in) {
  // Default search order: the engine's own folder beside this DLL wins over the DLL's folder, so
  // plugin and engine package ship as one directory tree.
  std::wstring proxyDir = fgModuleDirectory();
  const std::wstring engineDir = proxyDir + L"\\" FG_PROXY_DIR;
  if (isProxyDir(engineDir)) proxyDir = engineDir;
  // Each optional lookup reports "not found" through the same pointer, so clear it first: a stale
  // error from an earlier key must not decide whether a later one was present.
  int err = 0;
  const char* proxyArg = vsapi->mapGetData(in, "proxy_dir", 0, &err);
  if (err == 0 && proxyArg && *proxyArg) {
    const std::wstring wide = wideFromUtf8(proxyArg);
    if (!wide.empty()) proxyDir = wide;
  }
  return proxyDir;
}

// Accepts the two layouts the filter can move without converting: RGBS (float32 RGB) or planar
// 8..16-bit YUV with subsampling up to 4:2:0. Fills `format` and reports whether it fits.
bool detectFormat(const VSVideoInfo* vi, ColorFormat& format) {
  if (!vi) return false;
  const VSVideoFormat& v = vi->format;
  if (v.colorFamily == cfRGB && v.sampleType == stFloat && v.bitsPerSample == 32 &&
      v.numPlanes == 3) {
    format.space = ColorSpace::Rgb;
    format.bits = 32;
    return true;
  }
  if (v.colorFamily == cfYUV && v.sampleType == stInteger && v.numPlanes == 3 &&
      v.subSamplingW <= 1 && v.subSamplingH <= 1 && v.bitsPerSample >= 8 && v.bitsPerSample <= 16) {
    format.space = ColorSpace::Yuv;
    format.bits = v.bitsPerSample;
    format.subW = 1 << v.subSamplingW;
    format.subH = 1 << v.subSamplingH;
    // Defaults for the colour encoding; the source frames' own _Matrix/_Range/_ChromaLocation take
    // over per pair, exactly as they do for VapourSynth's own converters.
    format.matrix = 1;
    format.fullRange = false;
    format.chromaLocation = 0;
    return true;
  }
  return false;
}

// Checks the optional motion clip and reports its size (0,0 when it was not given). Returns false
// after setting the filter error when the clip does not fit the source.
bool readMotionClip(const VSAPI* vsapi, const VSMap* in, VSMap* out, const VSVideoInfo* vi,
                    VSNode*& mvNode, int& mvWidth, int& mvHeight) {
  mvNode = nullptr;
  mvWidth = 0;
  mvHeight = 0;
  int err = 0;
  VSNode* found = vsapi->mapGetNode(in, "mv", 0, &err);
  if (err || !found) return true;
  const VSVideoInfo* mvi = vsapi->getVideoInfo(found);
  if (!mvi || mvi->format.colorFamily != cfRGB || mvi->format.sampleType != stFloat ||
      mvi->format.bitsPerSample != 32 || mvi->format.numPlanes != 3) {
    fgError(vsapi, out, FG_NS ": mv must be RGBS (float32 RGB)");
    vsapi->freeNode(found);
    return false;
  }
  // One frame per source frame: plane 0 = horizontal, plane 1 = vertical, in frame pixels, pointing
  // from that frame to the one before it. Size is either the full frame (one vector per pixel) or
  // half of it (one vector per 2x2 block, what Encore's estimator emits).
  const bool fullSize = mvi->width == vi->width && mvi->height == vi->height;
  const bool halfSize = mvi->width == (vi->width + 1) / 2 && mvi->height == (vi->height + 1) / 2;
  if ((!fullSize && !halfSize) || mvi->numFrames != vi->numFrames || mvi->fpsNum != vi->fpsNum ||
      mvi->fpsDen != vi->fpsDen) {
    fgError(vsapi, out, FG_NS ": mv must be the frame size or half of it, one frame per source "
                           "frame, and the same frame rate");
    vsapi->freeNode(found);
    return false;
  }
  mvNode = found;
  mvWidth = mvi->width;
  mvHeight = mvi->height;
  return true;
}

// preset: DLSS-G model preset. The proxy pins it while it installs, so the session rewrites the
// engine pack's INI before loading it (ngx_session.cpp) and no later call can change it. Parsed
// here so a bad value fails before a device exists. B is refused rather than accepted and silently
// ignored: it needs inputs this plugin cannot produce.
bool readPreset(const VSAPI* vsapi, const VSMap* in, Engine engine, Config& config,
                std::string& error) {
  int err = 0;
  const char* presetArg = vsapi->mapGetData(in, "preset", 0, &err);
  if (err != 0 || !presetArg || !*presetArg) return true;
  std::string presetText(presetArg);
  for (char& c : presetText) c = char(std::tolower(static_cast<unsigned char>(c)));
  const char letter = presetText.size() == 1 ? presetText[0] : '\0';
  if (engine != Engine::Dlss) {
    error = std::string("preset only applies to vdlssg (DLSS-G): it is a key in that engine "
                        "pack's dlssg_sm86.ini; this plugin is ") + engineName(engine);
    return false;
  }
  if (letter == 'a') {
    config.preset = 1;
    return true;
  }
  if (letter == 'c') {
    config.preset = 3;
    return true;
  }
  if (letter == 'b') {
    error = "preset b (UI recomposition) is not offered: it needs a HUD-less image plus a UI "
            "colour/alpha plane, and this plugin hands DLSS-G one composited frame, so the runtime "
            "ignores B and runs as A. Use a or c";
    return false;
  }
  error = "preset must be \"a\" (default model) or \"c\" (FG Lite), got \"" + presetText + "\"";
  return false;
}

// mode: VFG's model tier, the one quality/speed knob the engine has. 0 low, 1 medium, 2 high (the
// default). Only vvfg carries more than one tier, so naming it elsewhere is an error rather than a
// value that is silently ignored.
bool readMode(const VSAPI* vsapi, const VSMap* in, Engine engine, Config& config,
              std::string& error) {
  int err = 0;
  const int64_t modeArg = vsapi->mapGetInt(in, "mode", 0, &err);
  if (err != 0) return true;
  if (engine != Engine::Vfg) {
    error = std::string("mode only applies to vvfg (VFG), which is the only engine with model "
                        "tiers; this plugin is ") + engineName(engine);
    return false;
  }
  if (modeArg < 0 || modeArg > 2) {
    error = "mode must be 0 (low), 1 (medium) or 2 (high), got " + std::to_string(modeArg);
    return false;
  }
  config.mode = int(modeArg);
  return true;
}

// sr: super resolution target size, "1920x1080" or "1920 1080". Empty disables it. The engine only
// upscales, so a target smaller than the clip is an error rather than a silently ignored argument.
bool parseSize(const std::string& text, uint32_t& width, uint32_t& height) {
  long long values[2] = {0, 0};
  int found = 0;
  size_t i = 0;
  while (i < text.size() && found < 2) {
    while (i < text.size() && !std::isdigit(static_cast<unsigned char>(text[i]))) ++i;
    if (i >= text.size()) break;
    long long value = 0;
    while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) {
      value = value * 10 + (text[i] - '0');
      if (value > 65535) return false;
      ++i;
    }
    values[found++] = value;
  }
  if (found != 2 || values[0] <= 0 || values[1] <= 0) return false;
  width = uint32_t(values[0]);
  height = uint32_t(values[1]);
  return true;
}

// Only vdlssg carries the DLSS super resolution runtime, so naming sr on another engine is an error
// rather than a value that is silently ignored.
bool readSuperResolution(const VSAPI* vsapi, const VSMap* in, Engine engine, int width, int height,
                         int multi, Config& config, std::string& error) {
  int err = 0;
  const char* srArg = vsapi->mapGetData(in, "sr", 0, &err);
  uint32_t outWidth = 0;
  uint32_t outHeight = 0;
  if (err == 0 && srArg && *srArg) {
    if (engine != Engine::Dlss) {
      error = std::string("sr needs the DLSS super resolution runtime, which only vdlssg carries; "
                          "this plugin is ") + engineName(engine);
      return false;
    }
    if (!parseSize(srArg, outWidth, outHeight)) {
      error = std::string("sr must be a target size such as \"1920x1080\", got \"") + srArg + "\"";
      return false;
    }
    // Upscaling only: DLSS SR refuses to shrink, and one meaning for both order modes keeps them
    // interchangeable.
    if (outWidth < uint32_t(width) || outHeight < uint32_t(height)) {
      error = "sr target " + std::to_string(outWidth) + "x" + std::to_string(outHeight) +
              " is smaller than the clip's " + std::to_string(width) + "x" + std::to_string(height) +
              "; super resolution only upscales";
      return false;
    }
    if (outWidth == uint32_t(width) && outHeight == uint32_t(height)) {
      error = "sr target equals the clip size (" + std::to_string(width) + "x" +
              std::to_string(height) + "), so there is nothing to upscale; drop sr";
      return false;
    }
  }

  err = 0;
  const int64_t order = vsapi->mapGetInt(in, "sr_order", 0, &err);
  if (err == 0 && !outWidth) {
    error = "sr_order only applies together with sr";
    return false;
  }
  if (err == 0 && multi == 1) {
    // There is no interpolation left for the order to describe.
    error = "sr_order describes where the upscale sits relative to interpolation, and multi=1 "
            "interpolates nothing; drop one of the two";
    return false;
  }
  if (err == 0 && order != 0 && order != 1) {
    error = "sr_order must be 0 (upscale each source frame, then interpolate) or 1 (interpolate "
            "first, then upscale every output frame), got " + std::to_string(order);
    return false;
  }

  config.srWidth = outWidth;
  config.srHeight = outHeight;
  // The filter keeps delivering clip-sized planes whichever order is used; sr_order 0 still runs
  // the engine at the target, so the sessions that walk those planes need their real geometry.
  config.srSrcWidth = uint32_t(width);
  config.srSrcHeight = uint32_t(height);
  // With multi=1 nothing is interpolated, so the upscale is the whole job and the order has no
  // meaning: 0 is kept because that is the mode whose session machinery this path reuses.
  config.srOrder = err == 0 ? int(order) : 0;
  return true;
}

// Applies the multi bound for this engine. Reports the error text when the value does not fit.
//
// multi = 1 is the one value outside [2, engineMaxMulti]: it asks for no interpolation at all, which
// is only meaningful when super resolution is on, because then the node still does something (it
// upscales). `sr` is read here, before readSuperResolution, so this is the only place that knows
// whether a bare multi=1 has anything to do.
bool validateMulti(const VSAPI* vsapi, const VSMap* in, Engine engine, int& multi,
                   std::string& error) {
  const int maxMulti = engineMaxMulti(engine);
  int err = 0;
  const int64_t value = vsapi->mapGetInt(in, "multi", 0, &err);
  const bool given = err == 0;
  if (!given) {
    multi = 2;
    return true;
  }
  if (value == 1) {
    // Upscale only. The frame generator is never asked to interpolate, so the engine's own limit
    // does not apply; what does is that there is an upscale to do.
    int srErr = 0;
    const char* srArg = vsapi->mapGetData(in, "sr", 0, &srErr);
    if (srErr != 0 || !srArg || !*srArg) {
      error = std::string("multi=1 means \"upscale, do not interpolate\", so it only applies "
                          "together with sr; this ") + engineName(engine) +
              " call has no sr target";
      return false;
    }
    multi = 1;
    return true;
  }
  if (value < 2 || value > maxMulti) {
    // Upper bound comes from the engine. DLSS-G reaches 6 with MaxGeneratedFrames=5, XeSS-FG stops
    // at 3 (four output frames per pair). The video frame generation model only fills the middle of
    // a pair and passes any repeat of it through, so it stays at 2x. ANR follows nr_fg.ini's
    // max_generated (fg_types.h), with the provider's own capability as the runtime authority.
    error = maxMulti == 2 ? std::string("the ") + engineName(engine) +
                                " engine interpolates one frame per pair, so multi must be 2"
                          : "multi must be between 2 and " + std::to_string(maxMulti) +
                                " for the " + engineName(engine) + " engine";
    return false;
  }
  multi = int(value);
  return true;
}

}  // namespace

// 构造函数失败的兜底见文件末尾的 frameGenCreate 包装：真正的实现放在这里，便于整体包 try。
static void frameGenCreateImpl(const VSMap* in, VSMap* out, void* userData, VSCore* core,
                               const VSAPI* vsapi) {
  (void)userData;
  int err = 0;

  // Temporary diagnostics: VDLSSG_TRACE_CREATE prints how far creation gets. The interop mpv build
  // has no debugger available, so this is how a crash inside the mingw process is located.
  static const bool traceCreate = std::getenv("VDLSSG_TRACE_CREATE") != nullptr;
#define VDL_TRACE(...) do { if (traceCreate) { std::fprintf(stderr, __VA_ARGS__); std::fflush(stderr); } } while (0)
  VDL_TRACE("[vdlssg create] enter\n");

  // Fixed at build time; it decides the back buffer format and how many frames a pair may produce.
  const Engine engine = FG_ENGINE;

  int multi = 2;
  {
    std::string error;
    if (!validateMulti(vsapi, in, engine, multi, error)) {
      fgError(vsapi, out, (FG_NS ": " + error).c_str());
      return;
    }
  }

  err = 0;
  VSNode* node = vsapi->mapGetNode(in, "clip", 0, &err);
  if (err || !node) {
    fgError(vsapi, out, FG_NS ": clip is required");
    return;
  }
  const VSVideoInfo* vi = vsapi->getVideoInfo(node);
  // Two layouts are accepted: RGBS (what the filter started with), or planar YUV, which skips the
  // two full-frame conversions a RGBS round trip costs. Subsampled YUV is converted by the session
  // while it packs pixels, so the filter itself only ever moves bytes.
  ColorFormat format;
  if (!detectFormat(vi, format)) {
    fgError(vsapi, out, FG_NS ": clip must be RGBS (float32 RGB) or planar 8..16-bit YUV");
    vsapi->freeNode(node);
    return;
  }
  if (vi->width <= 0 || vi->height <= 0) {
    fgError(vsapi, out, FG_NS ": clip has no fixed size");
    vsapi->freeNode(node);
    return;
  }

  VSNode* mvNode = nullptr;
  int mvWidth = 0;
  int mvHeight = 0;
  if (!readMotionClip(vsapi, in, out, vi, mvNode, mvWidth, mvHeight)) {
    if (mvNode) vsapi->freeNode(mvNode);
    vsapi->freeNode(node);
    return;
  }

  auto* data = new FilterData();
  data->vsapi = vsapi;
  data->node = node;
  data->mvNode = mvNode;
  data->mvWidth = mvWidth;
  data->mvHeight = mvHeight;
  data->vi = *vi;
  data->format = format;
  data->multi = multi;
  // multi=1 (super resolution only) leaves the frame count alone: one output frame per source
  // frame, no group and no rate change. Every other value is a group of multi frames.
  data->vi.numFrames = vi->numFrames >= 0 ? vi->numFrames * data->multi : vi->numFrames;
  data->numFrames = vi->numFrames;
  // The same length of video now covers multi times as many frames, so the rate is the source's
  // times multi and each frame lasts a fraction of what it did. multi=1 changes neither, and the
  // props then go on describing the source frames, which is right: nothing was inserted between
  // them. A source that declares no rate keeps none: there is no honest rate to invent, and the
  // per-frame duration props are left as they were.
  if (vi->fpsNum > 0 && vi->fpsDen > 0) {
    const int64_t num = vi->fpsNum * int64_t(data->multi);
    const int64_t den = vi->fpsDen;
    const int64_t divisor = std::gcd(num, den);
    data->vi.fpsNum = num / divisor;
    data->vi.fpsDen = den / divisor;
    data->timeline.slots = data->multi;
    data->timeline.fpsNum = data->vi.fpsNum;
    data->timeline.fpsDen = data->vi.fpsDen;
  } else {
    data->timeline.slots = data->multi;
  }

  err = 0;
  const double sceneArg = vsapi->mapGetFloat(in, "scene_threshold", 0, &err);
  const bool sceneProvided = err == 0;
  data->sceneThreshold = sceneProvided ? sceneArg : 0.12;
  // Gradient-orientation distance, so 0.12 has nothing to do with the old differences-of-brightness
  // scale: true cuts measure 0.17+, effects and motion under 0.07.
  err = 0;
  data->duplicateThreshold = vsapi->mapGetFloat(in, "duplicate_threshold", 0, &err);
  // Block-max luma difference in [0,1] luma units: two 10-bit code values. Real pairs bottom out
  // around 0.027, near-duplicates are 0.001. Clamped so that 1.0 keeps its meaning as "all
  // duplicate": an unclamped value above 1.0 would read like a stronger request while the
  // comparison could still let a pair through when blockMax itself exceeds 1.0 (superwhite).
  if (err) data->duplicateThreshold = 0.005;
  if (data->duplicateThreshold < 0.0) data->duplicateThreshold = 0.0;
  if (data->duplicateThreshold > 1.0) data->duplicateThreshold = 1.0;
  err = 0;
  const double cadenceArg = vsapi->mapGetFloat(in, "cadence_threshold", 0, &err);
  if (err == 0 && cadenceArg > 0.0) {
    // 一拍二 / 一拍三接管：不再做整组复制，改由组调度处理重复帧。
    data->cadenceThreshold = cadenceArg < 1.0 ? cadenceArg : 1.0;
    data->duplicateThreshold = 0.0;
  }
  data->log = vsapi->mapGetInt(in, "log", 0, &err) != 0 && err == 0;

  Config config;
  config.width = uint32_t(vi->width);
  config.height = uint32_t(vi->height);
  config.format = format;
  config.motionWidth = uint32_t(mvWidth);
  config.motionHeight = uint32_t(mvHeight);
  err = 0;
  config.adapterIndex = int(vsapi->mapGetInt(in, "gpu", 0, &err));
  if (err || config.adapterIndex < 0) {
    config.adapterIndex = 0;
    config.adapterAuto = true;
  } else {
    config.adapterAuto = false;
  }
  config.proxyDir = resolveProxyDir(vsapi, in);
  config.engine = engine;
  config.log = data->log;
  err = 0;
  config.force8Bit = vsapi->mapGetInt(in, "force8bit", 0, &err) != 0 && err == 0;
  // `camera` was registered in frame_gen.cpp but never parsed, leaving config.camera (and the
  // SR and FG sessions that read it) permanently at 0. A missing or invalid value keeps 0.
  err = 0;
  config.camera = int(vsapi->mapGetInt(in, "camera", 0, &err));
  if (err) config.camera = 0;
  if (data->log) {
    const int api = vsapi->getAPIVersion();
    std::fprintf(stderr, "[%s] core API %d.%d, args: gpu err=%d index=%d auto=%d log=%d force8bit=%d\n",
                 FG_NS, api >> 16, api & 0xffff, err, config.adapterIndex, int(config.adapterAuto),
                 int(data->log), int(config.force8Bit));
  }

  // The engine-only knobs are parsed even for the other engines so that naming them there is a
  // loud error instead of a silently ignored argument.
  {
    std::string error;
    if (!readPreset(vsapi, in, engine, config, error) ||
        !readMode(vsapi, in, engine, config, error) ||
        !readSuperResolution(vsapi, in, engine, vi->width, vi->height, multi, config, error)) {
      fgError(vsapi, out, (FG_NS ": " + error).c_str());
      if (data->mvNode) vsapi->freeNode(data->mvNode);
      delete data;
      vsapi->freeNode(node);
      return;
    }
  }
  data->camera = config.camera;
  // resident: where the frames live. 0 = follow the clip (device if it is already on the GPU),
  // 1 = CPU path only, 2 = require the device path. Whether this plugin's engine has a bridge at all
  // is the profile's FG_RESIDENT; whether this build compiled it in is FG_RESIDENT_BUILD. An engine
  // without one rejects the argument here instead of silently ignoring it.
  int resident = 0;
  {
    int residentErr = 0;
    const int64_t residentArg = vsapi->mapGetInt(in, "resident", 0, &residentErr);
    if (residentErr == 0) {
#ifndef FG_RESIDENT
      fgError(vsapi, out, (FG_NS ": resident only applies to the engines with a GPU-resident bridge "
                                   "(dlss and vfg); this plugin is " +
                             std::string(engineName(engine)))
                                .c_str());
      if (data->mvNode) vsapi->freeNode(data->mvNode);
      delete data;
      vsapi->freeNode(node);
      return;
#else
      if (residentArg < 0 || residentArg > 2) {
        fgError(vsapi, out, (FG_NS ": resident must be 0 (follow the clip), 1 (CPU path only) or 2 "
                                   "(require the GPU path), got " + std::to_string(residentArg)).c_str());
        if (data->mvNode) vsapi->freeNode(data->mvNode);
        delete data;
        vsapi->freeNode(node);
        return;
      }
      resident = int(residentArg);
#endif
    }
  }
  // 全驻留时检测由 k7 的 GPU 公用函数完成，插件只读属性；这里收到的阈值无效，提示一次。
  if (resident == 2 && ((sceneProvided && sceneArg > 0.0) || data->cadenceThreshold > 0.0)) {
    std::fprintf(stderr,
                 "[%s] warning: scene_threshold/cadence_threshold are ignored in resident=2; "
                 "scene and cadence detection come from k7 (GPU_SCENE/GPU_CADENCE) via frame "
                 "properties\n",
                 FG_NS);
  }
  if (resident != 2 && data->log && (data->sceneThreshold > 0.0 || data->cadenceThreshold > 0.0)) {
    std::fprintf(stderr, "[%s] built-in detection on the CPU path: scene=%.3f cadence=%.3f\n",
                 FG_NS, data->sceneThreshold, data->cadenceThreshold);
  }

  // Super resolution changes the size the filter node reports: every frame it returns is already at
  // the target, whichever order is used. sr_order 0 upscales first and lets the engine interpolate
  // between two upscaled frames, so its sessions run at the target too; sr_order 1 interpolates at the
  // source size and upscales the result, so only the SR session sees the target. multi=1 is the
  // upscale-only variant: there is no engine session to build, and config.srWidth stays 0 so the
  // call below acquires nothing.
  const bool srOnly = data->multi == 1;
  data->srWidth = config.srWidth;
  data->srHeight = config.srHeight;
  data->srOrder = config.srOrder;
  data->srConfig = config;
  if (config.srWidth) {
    data->vi.width = int(config.srWidth);
    data->vi.height = int(config.srHeight);
    if (srOnly) {
      // Nothing is interpolated, so no session ever runs at either size: only the SR session exists,
      // and it builds itself on first use (upscaleFrame). Leaving srWidth here would make
      // Session::acquire open the engine, its proxy and its device for a clip that never asks it
      // for a picture, and on a machine where that fails it would fail the whole filter.
      config.srWidth = 0;
      config.srHeight = 0;
    } else if (config.srOrder == 1) {
      // The frame generator interpolates at the clip's own size; only the SR session uses the target.
      config.srWidth = 0;
      config.srHeight = 0;
    } else {
      // sr_order 0 interpolates two upscaled frames, so the engine session itself runs at the target.
      config.width = data->srWidth;
      config.height = data->srHeight;
    }
  }

  std::string error;
  if (srOnly) {
    // Nothing to interpolate: the SR session stands alone and builds itself on first use, the way
    // upscaleFrame acquires it. Building a frame generator here would open the engine, its proxy
    // and its device for a clip that never asks it for a picture.
    data->session = nullptr;
    // The SR session is a process-wide singleton whose cacheStreamId starts at 0, so the default
    // stream 0 would never trip touchStream's reset and the first frame (and every seek that
    // rebuilds this filter) would reuse stale history. Hand each upscale-only instance a fresh
    // nonzero stream, matching what newStream() gives the interpolated paths.
    static uint64_t nextSrOnlyStream = 0;
    data->streamId = ++nextSrOnlyStream;
  } else {
    // Where the frames will live decides which getFrame runs, and it has to be decided before the
    // session is acquired: a GPU-resident clip needs the R10G10B10A2 back buffer, and the session
    // fixes its colour model at create time.
#ifdef FG_RESIDENT_BUILD
    bool gpuInput = false;
    const bool onGpu = FG_RESIDENT_NS::canUse(vsapi, core, node, config, resident, error, gpuInput);
    VDL_TRACE("[vdlssg create] canUse -> %d err=%s\n", int(onGpu), error.c_str());
    if (!error.empty()) {
      fgError(vsapi, out, (FG_NS ": " + error).c_str());
      if (data->mvNode) vsapi->freeNode(data->mvNode);
      delete data;
      vsapi->freeNode(node);
      return;
    }
    // The shared buffers hold packed 10-bit samples, so the engine's colour and output textures
    // have to be R10G10B10A2; the CPU path keeps RGBA16F.
    if (onGpu) config.rgb10Backbuffer = true;
#else
    const bool onGpu = false;
    if (resident != 0) {
      fgError(vsapi, out,
              (FG_NS ": this build was compiled without the GPU-resident path (it needs the "
                      "VapourSynth 4.3 headers and the CUDA toolkit); use resident=0 or a build that "
                      "has it"));
      if (data->mvNode) vsapi->freeNode(data->mvNode);
      delete data;
      vsapi->freeNode(node);
      return;
    }
#endif
    data->session = Session::acquire(config, error);
    VDL_TRACE("[vdlssg create] acquire -> %p err=%s\n", (void*)data->session, error.c_str());
    if (!data->session) {
      fgError(vsapi, out, (FG_NS ": " + error).c_str());
      if (data->mvNode) vsapi->freeNode(data->mvNode);
      delete data;
      vsapi->freeNode(node);
      return;
    }
    data->streamId = data->session->newStream();

#ifdef FG_RESIDENT_BUILD
    if (onGpu) {
      data->gpuStage = FG_RESIDENT_NS::createStage(data, core, error);
      if (!data->gpuStage) {
        fgError(vsapi, out, (FG_NS ": resident: " + error).c_str());
        Session::release(data->session);
        if (data->mvNode) vsapi->freeNode(data->mvNode);
        delete data;
        vsapi->freeNode(node);
        return;
      }
    }
#endif
  }

  // The filter pulls its source frames itself, but the graph edge still has to exist: API 4 wants
  // every node a filter requests to be one of its declared dependencies, and 4.1's node inspection
  // reports exactly this list. rpGeneral because a frame asks for srcA and srcA+1 in whatever order
  // the core schedules them; fmUnordered because frame n's output does not depend on the order.
  //
  // fmParallelRequests was tried here and reverted: it lets the core keep several requests in flight,
  // but VapourSynth keeps every in-flight output frame alive while it does, and on a 10 GB card that
  // already holds five lanes (~1.4 GB each) the process fell into WDDM paging: a 9 ms in-between
  // became ~700 ms per frame. fmUnordered keeps one request at a time, which is what this plugin is
  // built around; see docs/engines.md for the measurement.
  const VSFilterDependency deps[] = {{data->node, rpGeneral}, {data->mvNode, rpGeneral}};
  const int numDeps = data->mvNode ? 2 : 1;
  VSNode* output = nullptr;
#ifdef FG_RESIDENT_BUILD
  VDL_TRACE("[vdlssg create] registering (gpuStage=%p)\n", (void*)data->gpuStage);
#else
  VDL_TRACE("[vdlssg create] registering (no resident build)\n");
#endif
#ifdef FG_RESIDENT_BUILD
  if (data->gpuStage) {
    // ffGPUOutput is what makes the core create the output node's frames on the device
    // (newGPUVideoFrame inside getFrame) instead of in host memory; every consumer after this node
    // stays GPU resident too, which is the point of the path.
    output = vsapi->createVideoFilterEx2("FrameGen", &data->vi, FG_RESIDENT_NS::getFrame, freeFilter,
                                         fmUnordered, ffGPUOutput, deps, numDeps, data, core);
    if (!output) {
      fgError(vsapi, out, FG_NS ": createVideoFilterEx2 failed");
      freeFilter(data, core, vsapi);
      return;
    }
  } else
#endif
  {
    output = vsapi->createVideoFilter2("FrameGen", &data->vi, getFrame, freeFilter, fmUnordered,
                                       deps, numDeps, data, core);
    if (!output) {
      fgError(vsapi, out, FG_NS ": createVideoFilter2 failed");
      freeFilter(data, core, vsapi);
      return;
    }
  }
  vsapi->mapSetNode(out, "clip", output, maReplace);
  vsapi->freeNode(output);
  VDL_TRACE("[vdlssg create] done\n");
#undef VDL_TRACE
}

// 构造失败必须变成 VapourSynth 的错误节点，而不是 std::terminate：VapourSynth 在自己的线程上
// 调用这里，越界的异常没有上层处理器，宿主（mpv）会直接 abort。构造只跑一次，这层包装没有代价。
void VS_CC frameGenCreate(const VSMap* in, VSMap* out, void* userData, VSCore* core,
                          const VSAPI* vsapi) {
  try {
    frameGenCreateImpl(in, out, userData, core, vsapi);
  } catch (const std::exception& e) {
    fgError(vsapi, out, std::string(FG_NS ": internal error: ") + e.what());
  } catch (...) {
    fgError(vsapi, out, std::string(FG_NS ": internal error: unknown exception"));
  }
}
