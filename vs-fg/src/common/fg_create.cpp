// frameGenCreate(): the vs.FrameGen() constructor.
//
// Everything here runs once per filter creation and never on the frame path: validating the clip,
// resolving the engine package folder, parsing the parameters (each one either taken or refused
// with an error that names the engine it would apply to), and taking ownership of the engine
// session the per-frame pipeline will use.

#include "common/fg_filter.h"

#include "common/fg_props.h"
#include "common/fg_types.h"
#include "common/profiles.h"
#include "common/fg_log.h"
#include "engines/ngx/sr_preset.h"

#ifdef FG_RESIDENT_BUILD
#include "VSVulkan4.h"
#include FG_RESIDENT_HEADER
#endif

#include <Windows.h>

#include <algorithm>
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
  // nvVFXVideoFrameGeneration.dll for vfg, the bridge for fsr4, nr_fg.ini for the ANR pack,
  // flyhigh.dll (in the package root or its lib\ folder) for flyhigh, lsfg-vk.dll for lsfg.
  return GetFileAttributesW((dir + L"\\version.dll").c_str()) != INVALID_FILE_ATTRIBUTES ||
         GetFileAttributesW((dir + L"\\nvVFXVideoFrameGeneration.dll").c_str()) !=
             INVALID_FILE_ATTRIBUTES ||
         GetFileAttributesW((dir + L"\\smv_fsrfg_bridge.dll").c_str()) != INVALID_FILE_ATTRIBUTES ||
         GetFileAttributesW((dir + L"\\nr_fg.ini").c_str()) != INVALID_FILE_ATTRIBUTES ||
         GetFileAttributesW((dir + L"\\flyhigh.dll").c_str()) != INVALID_FILE_ATTRIBUTES ||
         GetFileAttributesW((dir + L"\\lib\\flyhigh.dll").c_str()) != INVALID_FILE_ATTRIBUTES ||
         GetFileAttributesW((dir + L"\\lsfg-vk.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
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

// lanes: number of VFG lanes on the CPU interpolation path (generate()/tween()). 1 is the default
// single context/stream/effect the session has always been; a larger value asks for that many CUDA
// contexts/effects to split a pair's in-betweens. Only vvfg carries that path, so naming it on
// another engine is an error rather than a value that is silently ignored. The upper bound is
// multi-1 (at most 7: each lane runs one in-between and there are at most 7), and each lane costs
// its own CUDA context/effect (measured on the official VapourSynth CPU path: about +0.6 GB VRAM
// per lane at 1080p, +1.5-1.9 GB at 4K, plus jitter when the lanes share the GPU).
bool readLanes(const VSAPI* vsapi, const VSMap* in, Engine engine, int multi, Config& config,
               std::string& error) {
  int err = 0;
  const int64_t lanesArg = vsapi->mapGetInt(in, "lanes", 0, &err);
  if (err != 0) return true;
  if (engine != Engine::Vfg) {
    error = std::string("lanes only applies to vvfg (VFG), which can split its CPU interpolation "
                        "path across several lanes; this plugin is ") + engineName(engine);
    return false;
  }
  const int maxByMulti = multi > 1 ? multi - 1 : 1;  // parenthesised: windows.h defines min/max
  const int engineMax = engineMaxMulti(Engine::Vfg) - 1;
  const int maxLanes = engineMax < maxByMulti ? engineMax : maxByMulti;
  if (lanesArg < 1 || lanesArg > maxLanes) {
    error = "lanes must be between 1 (single lane, the default) and " + std::to_string(maxLanes) +
            " (lanes <= multi-1, one CUDA context/effect per lane, roughly 0.6 GB VRAM per lane at "
            "1080p and 1.5-1.9 GB at 4K), got " + std::to_string(lanesArg);
    return false;
  }
  config.lanes = int(lanesArg);
  return true;
}

// sr: super resolution target. Accepted shapes, all producing an absolute WxH (0 = "not capped,
// derive from the source aspect"):
//   "1920x1080" / "1920 1080"      both axes
//   "1080"                         a bare number is the target height
//   "h:1080" / "w:1920" / "h:1080,w:1920"   a cap on one or both axes; never a stretch, the result
//                                  stops at the first axis that reaches its cap
//   "2x"                           a relative factor
// No numbers at all is a caller error (parseSize returns false); "dlaa" is filtered out by the
// caller before this runs, since it is the one word that legitimately has no size.
const char* const BEI_UTF8 = "倍";

// A relative factor: "2x", "1.5x", "2倍". Returns the scale, 0 when the text is not one.
double parseFactor(const std::string& text) {
  std::string lower;
  for (char c : text) lower.push_back(char(std::tolower(static_cast<unsigned char>(c))));
  const size_t mark = lower.find_first_of(std::string("x") + BEI_UTF8);
  if (mark == std::string::npos) return 0.0;
  const std::string digits = lower.substr(0, mark);
  if (digits.empty() || digits.size() > 4) return 0.0;
  char* endp = nullptr;
  const double scale = std::strtod(digits.c_str(), &endp);
  if (endp == digits.c_str() || *endp != '\0') return 0.0;
  return (scale >= 1.0 && scale <= 16.0) ? scale : 0.0;
}

// sr: super resolution target. Everything accepted here is either an absolute size, a cap on one or
// two axes (0 = "follow the source aspect"), or a relative factor (scaled against the source size).
//   "1920x1080" / "1920 1080"      both axes
//   "1080"                         a bare number is the target height
//   "h:1080" / "w:1920" / "h:1080,w:1920"   a cap on one or both axes; never a stretch, the result
//                                  stops at the first axis that reaches its cap
//   "2x"                           a relative factor
// No numbers at all is a caller error (parseSize returns false); "dlaa" is filtered out by the
// caller before this runs, since it is the one word that legitimately has no size.
bool parseSize(const std::string& text, uint32_t& width, uint32_t& height,
               double& factor) {
  factor = 0.0;
  long long values[2] = {0, 0};
  int found = 0;
  size_t i = 0;
  while (i < text.size() && found < 2) {
    while (i < text.size() && !std::isdigit(static_cast<unsigned char>(text[i]))) ++i;
    if (i >= text.size()) break;
    long long value = 0;
    while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) {
      value = value * 10 + (text[i] - '0');
      ++i;
    }
    values[found++] = value;
  }
  if (found == 2) {
    if (values[0] <= 0 || values[1] <= 0 || values[0] > 65535 || values[1] > 65535) return false;
    width = uint32_t(values[0]);
    height = uint32_t(values[1]);
    return true;
  }
  if (found != 1) return false;

  std::string lower;
  lower.reserve(text.size());
  for (char c : text) lower.push_back(char(std::tolower(static_cast<unsigned char>(c))));

  // A single number with a factor marker: a relative scale, resolved against the source size by the
  // caller (which knows it). "1080p" / "4k" carry a suffix, not an 'x', and stay absolute caps.
  const bool factorMarker =
      lower.find('x') != std::string::npos || lower.find(BEI_UTF8) != std::string::npos;
  if (factorMarker) {
    factor = parseFactor(text);
    return factor > 0.0;
  }

  const bool capWidth =
      lower.find("w:") != std::string::npos || lower.find("width:") != std::string::npos ||
      lower.find("width=") != std::string::npos;
  const bool capHeight = lower.find("h:") != std::string::npos ||
                         lower.find("height:") != std::string::npos ||
                         lower.find("height=") != std::string::npos;
  if (capWidth && capHeight) return false;  // two caps, one number: which axis is it?
  if (values[0] <= 0 || values[0] > 65535) return false;
  if (capWidth) {
    width = uint32_t(values[0]);  // height 0 = derive from the source aspect
    return true;
  }
  // capHeight or a bare number: both mean the target height.
  height = uint32_t(values[0]);
  return true;
}

// Only vdlssg carries the DLSS super resolution runtime, so naming sr on another engine is an error
// rather than a value that is silently ignored.
//
// Two shapes of `sr` reach the runtime:
//  * no target (empty, "dlaa") -- DLAA: the runtime still runs, at the clip's own size, so only the
//    sharpness knob does anything. An explicit `sr` is what asks for the pass; without one the
//    filter is the plain frame generator and never upscales.
//  * a target -- a size, optionally with a cap marker on one axis ("1080", "h:1080", "w:1920",
//    "h:1080,w:1920", "1920x1080"). A bare number means the target *height* on the short side at a
//    fixed width, scaled proportionally. A capped axis never stretches: the result stops at the
//    first axis that reaches its cap, the other one follows the source aspect ratio. A target that
//    does not exceed the source is not an error: SR has nothing to do, so the pass is dropped and
//    the filter runs as the frame generator alone (the "auto" contract).
bool readSuperResolution(const VSAPI* vsapi, const VSMap* in, Engine engine, int width, int height,
                         int multi, Config& config, std::string& error) {
  int err = 0;
  const char* srArg = vsapi->mapGetData(in, "sr", 0, &err);
  uint32_t outWidth = 0;
  uint32_t outHeight = 0;
  const bool srGiven = err == 0 && srArg && *srArg;
  // "dlaa" is a word, not a size: it is the one legitimate no-target spelling, so it is recognised
  // before the size parser runs (that parser rejects anything without digits).
  bool dlaa = false;
  // With multi=1 nothing is interpolated, so the upscale is the whole job and the order has no
  // meaning: 0 is kept because that is the mode whose session machinery this path reuses. Otherwise
  // the default is 1: interpolate at the source size, upscale every delivered frame on the way out.
  // sr_order is validated below, after the target has been resolved.
  int orderValue = 0;
  bool orderGiven = false;
  if (srGiven) {
    std::string text(srArg);
    for (char& c : text) c = char(std::tolower(static_cast<unsigned char>(c)));
    dlaa = text == "dlaa";
  }
  {
    int orderErr = 0;
    const int64_t requested = vsapi->mapGetInt(in, "sr_order", 0, &orderErr);
    if (orderErr == 0) {
      orderGiven = true;
      if (!srGiven) {
        error = "sr_order only applies together with sr";
        return false;
      }
      if (multi == 1) {
        // There is no interpolation left for the order to describe.
        error = "sr_order describes where the upscale sits relative to interpolation, and multi=1 "
                "interpolates nothing; drop one of the two";
        return false;
      }
      if (requested != 0 && requested != 1) {
        error = "sr_order must be 0 (upscale each source frame, then interpolate) or 1 (interpolate "
                "first, then upscale every output frame), got " + std::to_string(requested);
        return false;
      }
      orderValue = int(requested);
    }
  }
  if (srGiven) {
    if (engine != Engine::Dlss) {
      error = std::string("sr needs the DLSS super resolution runtime, which only vdlssg carries; "
                          "this plugin is ") + engineName(engine);
      return false;
    }
    double factor = 0.0;
    if (!dlaa && !parseSize(srArg, outWidth, outHeight, factor)) {
      error = std::string("sr must be a target such as \"1080\", \"h:1080\", \"w:1920\", "
                          "\"h:1080,w:1920\", \"1920x1080\" or \"2x\" (empty/\"dlaa\" = no upscale), "
                          "got \"") + srArg + "\"";
      return false;
    }
    // A cap on one axis leaves the other at 0: it follows the source aspect ratio (a "w:1920" on a
    // 16:9 source becomes 1920x1080, a "1080" the same). Nothing here stretches.
    const uint32_t srcW = uint32_t(width);
    const uint32_t srcH = uint32_t(height);
    if (factor > 0.0) {
      // "2x": both axes scale, rounded to even so the RGBS -> YUV 4:2:0 conversion keeps them.
      outWidth = (uint32_t)(double(srcW) * factor + 0.5) & ~1u;
      outHeight = (uint32_t)(double(srcH) * factor + 0.5) & ~1u;
    } else if (outWidth != 0 && outHeight != 0) {
      // Both axes given: they are caps, not a size. The axis that reaches its cap first stops the
      // scale, the other one follows the source aspect ratio -- never a stretch.
      const double scaleX = double(outWidth) / double(srcW);
      const double scaleY = double(outHeight) / double(srcH);
      if (scaleX != scaleY) {
        if (scaleX < scaleY) {
          outHeight = (uint32_t)(double(srcH) * scaleX + 0.5) & ~1u;
        } else {
          outWidth = (uint32_t)(double(srcW) * scaleY + 0.5) & ~1u;
        }
      }
    }
    if (outWidth != 0 && outHeight == 0) {
      outHeight = (uint32_t)((uint64_t(outWidth) * srcH + srcW / 2) / srcW) & ~1u;
    } else if (outHeight != 0 && outWidth == 0) {
      outWidth = (uint32_t)((uint64_t(outHeight) * srcW + srcH / 2) / srcH) & ~1u;
    }
    // No target at all and not the DLAA word: the text names no size, which is a caller error.
    if (outWidth == 0 && outHeight == 0 && !dlaa) {
      error = std::string("sr target \"") + srArg +
              "\" names no size; use \"1080\", \"h:1080\", \"w:1920\", \"h:1080,w:1920\", "
              "\"1920x1080\", \"2x\" or \"dlaa\"";
      return false;
    }
    if (!dlaa) {
      // Auto: a capped axis stops at the first axis that reaches its cap, and an uncapped one
      // follows the source aspect ratio -- never a stretch -- while a lone target (bare number,
      // "1080", "1920x1080") scales proportionally with both axes needed. A target whose resulting
      // box is not one pixel larger than the source has nothing to upscale, so the pass is dropped
      // rather than rejected: a stored menu value that went stale when the clip changed size must
      // not fail the whole chain.
      if (outWidth <= srcW && outHeight <= srcH) {
        outWidth = 0;
        outHeight = 0;
      }
    }
  }

  config.srWidth = outWidth;
  config.srHeight = outHeight;
  // The filter keeps delivering clip-sized planes whichever order is used; sr_order 0 still runs
  // the engine at the target, so the sessions that walk those planes need their real geometry.
  config.srSrcWidth = uint32_t(width);
  config.srSrcHeight = uint32_t(height);
  config.srOrder = orderGiven ? orderValue : (multi == 1 ? 0 : 1);
  return true;
}

// [SuperResolution] preset. The engine pack offers K / M / L; the letter decides which kernels and
// which shaping table the proxy installs, so it is a session-level choice (the ini is raised before
// the proxy loads). Default K is the DLSS 4.5 default; M was this project's previous fixed choice.
// Naming it without sr is not an error: the value is remembered and only an actual SR / DLAA pass
// uses it, so a menu can set the preset before choosing a target.
bool readSrPreset(const VSAPI* vsapi, const VSMap* in, Engine engine, fg::Config& config,
                  std::string& error) {
  int err = 0;
  const char* arg = vsapi->mapGetData(in, "sr_preset", 0, &err);
  if (err != 0 || !arg || !*arg) return true;
  if (engine != Engine::Dlss) {
    error = std::string("sr_preset only applies to vdlssg (DLSS SR); this plugin is ") +
            engineName(engine);
    return false;
  }
  const char letter = vdlssg::srPresetLetter(arg);
  if (!letter) {
    error = std::string("sr_preset must be K, M or L, got \"") + arg + "\"";
    return false;
  }
  config.srPreset = letter;
  return true;
}

// Sharpness: DLSS SR's own contrast-adaptive sharpening, run inside the SR evaluation. 0 is the
// runtime's default and what every caller before this passed; the SDK documents -1..1. Only vdlssg
// carries an SR session, so naming it elsewhere is an error rather than a silently ignored value.
// It is meaningful without a target too: that is the DLAA case, where sharpness is the only thing
// the pass does.
bool readSharpness(const VSAPI* vsapi, const VSMap* in, Engine engine, Config& config,
                   std::string& error) {
  int err = 0;
  const double value = vsapi->mapGetFloat(in, "sr_sharpness", 0, &err);
  if (err != 0) return true;
  if (engine != Engine::Dlss) {
    error = std::string("sr_sharpness only applies to vdlssg (DLSS SR); this plugin is ") +
            engineName(engine);
    return false;
  }
  // Clamped, not rejected: the runtime is the authority on what the number means, and a value
  // outside the documented band only makes the picture silly, it does not break anything.
  config.sharpness = float(value < -1.0 ? -1.0 : (value > 1.0 ? 1.0 : value));
  return true;
}

std::string lowerText(const char* text) {
  std::string out(text ? text : "");
  for (char& c : out) c = char(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

// provider: which NGX provider the engine drives. vdlssg: "sm86" (default, the historical
// dlssg_for_sm86 version.dll proxy) or "mfg" (MFG-Unlocker style direct provider: D3D12 only,
// 2-6x on RTX 20/30, needs a signed nvngx_dlssg.dll under proxy_dir). vxessfg: "xemfg"
// (MFGUnlocker.dll XeSS-FG provider: D3D12, 2-6x, needs MFGUnlocker.dll + libxess_fg.dll +
// libxell.dll under proxy_dir\RTXMFG-XeSS). An absent argument falls back to VDLSSG_PROVIDER
// (vdlssg) or VXESSFG_PROVIDER (vxessfg), then to the default. Naming it on another engine, or
// naming a provider that belongs to the other engine, is an error rather than a silent no-op.
bool readProvider(const VSAPI* vsapi, const VSMap* in, Engine engine, std::string& provider,
                  std::string& error) {
  int err = 0;
  const char* arg = vsapi->mapGetData(in, "provider", 0, &err);
  const char* env = std::getenv(engine == Engine::Xess ? "VXESSFG_PROVIDER" : "VDLSSG_PROVIDER");
  const char* text = (err == 0 && arg && *arg) ? arg : (env && *env ? env : nullptr);
  if (!text) return true;
  std::string value = lowerText(text);
  if (engine == Engine::Dlss) {
    if (value != "sm86" && value != "mfg") {
      error = "provider must be \"sm86\" (dlssg_for_sm86 proxy, default) or \"mfg\" (MFG-Unlocker "
              "provider), got \"" + value + "\"";
      return false;
    }
  } else if (engine == Engine::Xess) {
    if (value != "xemfg") {
      error = "provider for vxessfg must be \"xemfg\" (MFGUnlocker.dll XeSS-FG provider), got \"" +
              value + "\"";
      return false;
    }
  } else {
    error = std::string("provider only applies to vdlssg (DLSS-G) and vxessfg (XeSS-FG); this "
                        "plugin is ") +
            engineName(engine);
    return false;
  }
  provider = value;
  return true;
}

// XeSS-FG xemfg provider options (MFGUnlocker.dll): overrides of the OptiScaler.ini [XeFG]
// settings. MFGUnlocker reads those only from the ini beside an identified OptiScaler module,
// which a VapourSynth process never has; the fork's provider ABI SetOption passes them instead
// (ngx_provider_xemfg.cpp, before D3D12Init). Only vxessfg's xemfg provider has them, so naming
// any of them elsewhere is an error:
//   xemfg_model                  -> XeFGModel: "default" (XeFG's 2x model) | "port" (MFG model)
//   xemfg_tensor_cores           -> XeFGTensorCores: 0 (off) | 1 (on, default)
//   xemfg_tensor_cores_mask      -> XeFGTensorCoresMask: hex, 0..0x1ffff (default 1ffff)
//   xemfg_scene_change_threshold -> XeFGSceneChangeThreshold: "off" (default) | "intel" | 0..1
//   xemfg_hdr10_flag             -> XeFGHdr10Flag: "off" (default) | "stock"
//   xemfg_output_ring            -> XeFGOutputRing: 1 (XeFG's own single entry) | 2 (default ring)
bool readXemfgOptions(const VSAPI* vsapi, const VSMap* in, Engine engine,
                      const std::string& provider, Config& config, std::string& error) {
  auto hasInt = [&](const char* key) {
    int keyErr = 0;
    vsapi->mapGetInt(in, key, 0, &keyErr);
    return keyErr == 0;
  };
  auto hasData = [&](const char* key) {
    int keyErr = 0;
    vsapi->mapGetData(in, key, 0, &keyErr);
    return keyErr == 0;
  };
  const bool any = hasData("xemfg_model") || hasInt("xemfg_tensor_cores") ||
                   hasData("xemfg_tensor_cores_mask") || hasData("xemfg_scene_change_threshold") ||
                   hasData("xemfg_hdr10_flag") || hasInt("xemfg_output_ring");
  if (!any) return true;
  if (engine != Engine::Xess || provider != "xemfg") {
    error = "xemfg_* options only apply to vxessfg with provider=\"xemfg\"; this plugin is " +
            std::string(engineName(engine)) +
            (engine == Engine::Xess ? " (the default provider)" : "");
    return false;
  }
  auto add = [&](const char* key, std::string value) {
    config.xemfgOptions.emplace_back(key, std::move(value));
  };

  int err = 0;
  const char* text = vsapi->mapGetData(in, "xemfg_model", 0, &err);
  if (err == 0 && text && *text) {
    const std::string value = lowerText(text);
    if (value != "default" && value != "port") {
      error = std::string("xemfg_model must be \"default\" (XeFG's 2x model) or \"port\" (MFG "
                          "multi-frame model), got \"") + text + "\"";
      return false;
    }
    add("XeFGModel", value);
  }
  err = 0;
  const int64_t cores = vsapi->mapGetInt(in, "xemfg_tensor_cores", 0, &err);
  if (err == 0) {
    if (cores != 0 && cores != 1) {
      error = "xemfg_tensor_cores must be 0 (off) or 1 (on, default), got " +
              std::to_string(cores);
      return false;
    }
    add("XeFGTensorCores", cores ? "on" : "off");
  }
  err = 0;
  text = vsapi->mapGetData(in, "xemfg_tensor_cores_mask", 0, &err);
  if (err == 0 && text && *text) {
    const std::string value = lowerText(text);
    char* end = nullptr;
    const unsigned long mask = std::strtoul(value.c_str(), &end, 16);
    if (!end || *end || value.size() > 6 || mask > 0x1fffful) {
      error = std::string("xemfg_tensor_cores_mask must be a hex mask in 0..0x1ffff (which int8 "
                          "layers run on tensor cores), got \"") + text + "\"";
      return false;
    }
    add("XeFGTensorCoresMask", value);
  }
  err = 0;
  text = vsapi->mapGetData(in, "xemfg_scene_change_threshold", 0, &err);
  if (err == 0 && text && *text) {
    const std::string value = lowerText(text);
    if (value != "off" && value != "intel") {
      char* end = nullptr;
      const double threshold = std::strtod(value.c_str(), &end);
      if (!end || *end || !(threshold >= 0.0 && threshold <= 1.0)) {
        error = std::string("xemfg_scene_change_threshold must be \"off\" (default), \"intel\" "
                            "(Intel's detector) or a number in 0..1, got \"") + text + "\"";
        return false;
      }
    }
    add("XeFGSceneChangeThreshold", value);
  }
  err = 0;
  text = vsapi->mapGetData(in, "xemfg_hdr10_flag", 0, &err);
  if (err == 0 && text && *text) {
    const std::string value = lowerText(text);
    if (value != "off" && value != "stock") {
      error = std::string("xemfg_hdr10_flag must be \"off\" (default: the flag stays off) or "
                          "\"stock\" (XeFG's own HDR10 handling), got \"") + text + "\"";
      return false;
    }
    add("XeFGHdr10Flag", value);
  }
  err = 0;
  const int64_t ring = vsapi->mapGetInt(in, "xemfg_output_ring", 0, &err);
  if (err == 0) {
    if (ring != 1 && ring != 2) {
      error = "xemfg_output_ring must be 1 (XeFG's own single entry) or 2 (default ring), got " +
              std::to_string(ring);
      return false;
    }
    add("XeFGOutputRing", std::to_string(ring));
  }
  return true;
}

// ANR optical flow engine selection:
//   anr_flow -> "nvof" (default: the driver NVOF front end) | "cuda" (native CUDA pyramidal CLG
//               flow, flow/cuda_flow.*) | "off" (zero motion field). Only vanr has this switch, so
//               naming it on another engine is an error. An unset value stays unresolved here: the
//               session falls back to VDLSSG_ANR_FLOW, then the legacy VDLSSG_ANR_NVOF=0, then nvof.
bool readAnrOptions(const VSAPI* vsapi, const VSMap* in, Engine engine, Config& config,
                    std::string& error) {
  int err = 0;
  const char* flow = vsapi->mapGetData(in, "anr_flow", 0, &err);
  if (err != 0 || flow == nullptr || !*flow) return true;
  if (engine != Engine::Anr) {
    error = std::string("anr_flow only applies to vanr (ANR); this plugin is ") + engineName(engine);
    return false;
  }
  const std::string text = lowerText(flow);
  if (text == "nvof") {
    config.anrFlow = 0;
  } else if (text == "cuda") {
    config.anrFlow = 1;
  } else if (text == "off") {
    config.anrFlow = 2;
  } else {
    error = std::string("anr_flow must be \"nvof\" (default), \"cuda\" or \"off\", got \"") + flow +
            "\"";
    return false;
  }
  config.anrFlowGiven = true;
  return true;
}

// LSFG (vlsfg) knobs, mirroring lsfg-vk's global/profile configuration:
//   lsfg_perf         -> performance_mode: the +24 shader set with fewer intermediate layers
//   lsfg_fp16         -> allow_fp16: the +48 half-precision shader set (Vulkan 1.2 shaderFloat16)
//   lsfg_flow         -> flow_scale, 0.25..1.0
//   lsfg_color_space  -> color_space: srgb | hdr10 | scrgb | dcip3
//   lsfg_transfer     -> transfer_function: srgb | linear | pq | hlg | scrgbnl | dcip3
//   lsfg_dll          -> path to lsfg-vk.dll (otherwise <proxy_dir>\lsfg-vk.dll or VFG_LSFG_DLL)
// Only vlsfg has these switches, so naming any of them on another engine is an error rather than a
// silently ignored value. Unset values stay unresolved here: the session applies the VFG_LSFG_*
// environment fallbacks and then the defaults.
bool readLsfgOptions(const VSAPI* vsapi, const VSMap* in, Engine engine, Config& config,
                     std::string& error) {
  // Presence has to be probed with each key's own type: mapGetData on an int key reports an error.
  auto hasInt = [&](const char* key) {
    int keyErr = 0;
    vsapi->mapGetInt(in, key, 0, &keyErr);
    return keyErr == 0;
  };
  auto hasFloat = [&](const char* key) {
    int keyErr = 0;
    vsapi->mapGetFloat(in, key, 0, &keyErr);
    return keyErr == 0;
  };
  auto hasData = [&](const char* key) {
    int keyErr = 0;
    vsapi->mapGetData(in, key, 0, &keyErr);
    return keyErr == 0;
  };
  const bool any = hasInt("lsfg_perf") || hasInt("lsfg_fp16") || hasFloat("lsfg_flow") ||
                   hasData("lsfg_color_space") || hasData("lsfg_transfer") ||
                   hasData("lsfg_dll") || hasData("lsfg_model") || hasFloat("lsfg_model") ||
                   hasData("lsfg_lossless_dll") || hasData("lsfg_vkd3d") ||
                   hasData("lsfg_cache_dir") || hasData("lsfg_crop");
  if (!any) return true;
  if (engine != Engine::Lsfg) {
    error = std::string("lsfg_* options only apply to vlsfg (LSFG); this plugin is ") +
            engineName(engine);
    return false;
  }

  int err = 0;
  int64_t value = vsapi->mapGetInt(in, "lsfg_perf", 0, &err);
  if (err == 0) {
    if (value != 0 && value != 1) {
      error = "lsfg_perf must be 0 (quality shaders, default) or 1 (performance shaders), got " +
              std::to_string(value);
      return false;
    }
    config.lsfgPerf = value == 1;
    config.lsfgPerfGiven = true;
  }
  err = 0;
  value = vsapi->mapGetInt(in, "lsfg_fp16", 0, &err);
  if (err == 0) {
    if (value != 0 && value != 1) {
      error = "lsfg_fp16 must be 0 (fp32 shaders, default) or 1 (half-precision shaders), got " +
              std::to_string(value);
      return false;
    }
    config.lsfgFp16 = value == 1;
    config.lsfgFp16Given = true;
  }
  err = 0;
  const double flow = vsapi->mapGetFloat(in, "lsfg_flow", 0, &err);
  if (err == 0) {
    if (!(flow >= 0.25 && flow <= 1.0)) {
      error = "lsfg_flow must be between 0.25 and 1.0 (lsfg-vk flow_scale range), got " +
              std::to_string(flow);
      return false;
    }
    config.lsfgFlow = float(flow);
    config.lsfgFlowGiven = true;
  }
  err = 0;
  const char* cs = vsapi->mapGetData(in, "lsfg_color_space", 0, &err);
  if (err == 0 && cs && *cs) {
    const std::string text = lowerText(cs);
    int index = -1;
    if (text == "srgb") index = 0;
    else if (text == "hdr10") index = 1;
    else if (text == "scrgb") index = 2;
    else if (text == "dcip3") index = 3;
    if (index < 0) {
      error = std::string("lsfg_color_space must be srgb, hdr10, scrgb or dcip3, got \"") + cs + "\"";
      return false;
    }
    config.lsfgColorSpace = uint32_t(index);
    config.lsfgColorSpaceGiven = true;
  }
  err = 0;
  const char* tf = vsapi->mapGetData(in, "lsfg_transfer", 0, &err);
  if (err == 0 && tf && *tf) {
    const std::string text = lowerText(tf);
    int index = -1;
    if (text == "srgb") index = 0;
    else if (text == "linear") index = 1;
    else if (text == "pq") index = 2;
    else if (text == "hlg") index = 3;
    else if (text == "scrgbnl") index = 4;
    else if (text == "dcip3") index = 5;
    if (index < 0) {
      error = std::string("lsfg_transfer must be srgb, linear, pq, hlg, scrgbnl or dcip3, got \"") +
              tf + "\"";
      return false;
    }
    config.lsfgTransfer = uint32_t(index);
    config.lsfgTransferGiven = true;
  }
  err = 0;
  const char* dll = vsapi->mapGetData(in, "lsfg_dll", 0, &err);
  if (err == 0 && dll && *dll) {
    config.lsfgDll = wideFromUtf8(dll);
    config.lsfgDllGiven = !config.lsfgDll.empty();
  }
  // LSFG 4.0: lsfg_model accepts "3.1"/"4.0" (strings) or the numbers 3.1/4.0 (scripts often
  // pass floats). 3.1 is the default engine; 4.0 reads Lossless.dll's DXBC shaders.
  err = 0;
  const char* modelText = vsapi->mapGetData(in, "lsfg_model", 0, &err);
  if (err == 0 && modelText && *modelText) {
    const std::string text = lowerText(modelText);
    if (text == "3.1" || text == "31") {
      config.lsfgModel = 0;
      config.lsfgModelGiven = true;
    } else if (text == "4.0" || text == "40") {
      config.lsfgModel = 1;
      config.lsfgModelGiven = true;
    } else {
      error = std::string("lsfg_model must be \"3.1\" or \"4.0\", got \"") + modelText + "\"";
      return false;
    }
  } else {
    err = 0;
    const double modelNumber = vsapi->mapGetFloat(in, "lsfg_model", 0, &err);
    if (err == 0) {
      if (std::fabs(modelNumber - 3.1) < 1e-6) {
        config.lsfgModel = 0;
        config.lsfgModelGiven = true;
      } else if (std::fabs(modelNumber - 4.0) < 1e-6) {
        config.lsfgModel = 1;
        config.lsfgModelGiven = true;
      } else {
        error = "lsfg_model must be 3.1 or 4.0, got " + std::to_string(modelNumber);
        return false;
      }
    }
  }
  err = 0;
  const char* lossless = vsapi->mapGetData(in, "lsfg_lossless_dll", 0, &err);
  if (err == 0 && lossless && *lossless) {
    config.lsfgLosslessDll = wideFromUtf8(lossless);
    config.lsfgLosslessDllGiven = !config.lsfgLosslessDll.empty();
  }
  err = 0;
  const char* vkd3d = vsapi->mapGetData(in, "lsfg_vkd3d", 0, &err);
  if (err == 0 && vkd3d && *vkd3d) {
    config.lsfgVkd3d = wideFromUtf8(vkd3d);
    config.lsfgVkd3dGiven = !config.lsfgVkd3d.empty();
  }
  err = 0;
  const char* cacheDir = vsapi->mapGetData(in, "lsfg_cache_dir", 0, &err);
  if (err == 0 && cacheDir && *cacheDir) {
    config.lsfgCacheDir = wideFromUtf8(cacheDir);
    config.lsfgCacheDirGiven = !config.lsfgCacheDir.empty();
  }
  // Black bars: "left,top,right,bottom" in pixels. The session validates the fields and the
  // frame bounds; an empty string disables the border pass.
  err = 0;
  const char* crop = vsapi->mapGetData(in, "lsfg_crop", 0, &err);
  if (err == 0 && crop) {
    config.lsfgCrop = crop;
    config.lsfgCropGiven = true;
  }
  return true;
}

// True when the caller named `sr` at all, with or without a target. An explicit sr is what asks for
// the SR pass; DLAA is the case where it names no target, and then only sharpness does anything.
bool srRequested(const VSAPI* vsapi, const VSMap* in) {
  int err = 0;
  const char* srArg = vsapi->mapGetData(in, "sr", 0, &err);
  return err == 0 && srArg && *srArg;
}

// Applies the multi bound for this engine. Reports the error text when the value does not fit.
//
// multi = 1 is the one value outside [2, engineMaxMulti]: it asks for no interpolation at all, which
// is only meaningful when super resolution is on, because then the node still does something (it
// upscales). `sr` is read here, before readSuperResolution, so this is the only place that knows
// whether a bare multi=1 has anything to do.
bool validateMulti(const VSAPI* vsapi, const VSMap* in, Engine engine, const std::string& provider,
                   int& multi, std::string& error) {
  // The stock XeSS-FG pack caps at 3 generated frames (4x); the xemfg provider reports up to 5
  // (MaxGeneratedFrames=5), so the XeSS engine reaches 6x only when that provider is selected.
  const int maxMulti =
      engine == Engine::Xess && provider == "xemfg" ? 6 : engineMaxMulti(engine);
  int err = 0;
  const int64_t value = vsapi->mapGetInt(in, "multi", 0, &err);
  const bool given = err == 0;
  if (!given) {
    multi = 2;
    return true;
  }
  if (value == 1) {
    // Upscale only. The frame generator is never asked to interpolate, so the engine's own limit
    // does not apply; DLAA (sr with no target) is valid here too: sharpening a frame is still
    // something to do.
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
    // Upper bound comes from the engine. DLSS-G reaches 6 with MaxGeneratedFrames=5, XeSS-FG's
    // stock pack stops at 3 (four output frames per pair) while the xemfg provider reports 5 (6x).
    // The video frame generation model only fills the middle of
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

// multi is optional for vdlssg: a call that names `sr` and no `multi` is the upscale-only case
// (multi=1), which is exactly what the menu does when it switches SR on and leaves the multiplier
// alone -- and what the old "multi=1 needs sr" gate made impossible. An absent multi keeps its
// historical default (2) for every other engine and for a call without sr.
void applySrOnlyDefault(const VSAPI* vsapi, const VSMap* in, Engine engine, int& multi) {
  if (engine != Engine::Dlss || multi != 2) return;
  int err = 0;
  vsapi->mapGetInt(in, "multi", 0, &err);
  if (err == 0) return;  // the caller said 2 explicitly
  const char* srArg = vsapi->mapGetData(in, "sr", 0, &err);
  if (err == 0 && srArg && *srArg) multi = 1;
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
#define VDL_TRACE(...) do { if (traceCreate) FGLOG_I("vdlssg", __VA_ARGS__); } while (0)
  VDL_TRACE("create: enter");

  // Fixed at build time; it decides the back buffer format and how many frames a pair may produce.
  const Engine engine = FG_ENGINE;

  int multi = 2;
  std::string provider;
  {
    std::string error;
    // provider is resolved before multi: the xemfg provider lifts the XeSS multi bound from 4 to 6.
    if (!readProvider(vsapi, in, engine, provider, error) ||
        !validateMulti(vsapi, in, engine, provider, multi, error)) {
      fgError(vsapi, out, (FG_NS ": " + error).c_str());
      return;
    }
    applySrOnlyDefault(vsapi, in, engine, multi);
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
  // frame, no group and no rate change -- including DLAA, where the SR pass does not even change
  // the size. Every other value is a group of multi frames.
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
  config.provider = provider;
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
    FGLOG_I(FG_NS, "core API %d.%d, args: gpu err=%d index=%d auto=%d log=%d force8bit=%d", api >> 16, api & 0xffff, err, config.adapterIndex, int(config.adapterAuto),
                 int(data->log), int(config.force8Bit));
  }

  // The engine-only knobs are parsed even for the other engines so that naming them there is a
  // loud error instead of a silently ignored argument.
  {
    std::string error;
    if (!readPreset(vsapi, in, engine, config, error) ||
        !readMode(vsapi, in, engine, config, error) ||
        !readLanes(vsapi, in, engine, multi, config, error) ||
        !readSharpness(vsapi, in, engine, config, error) ||
        !readSrPreset(vsapi, in, engine, config, error) ||
        !readAnrOptions(vsapi, in, engine, config, error) ||
        !readLsfgOptions(vsapi, in, engine, config, error) ||
        !readXemfgOptions(vsapi, in, engine, provider, config, error) ||
        !readSuperResolution(vsapi, in, engine, vi->width, vi->height, multi, config, error)) {
      fgError(vsapi, out, (FG_NS ": " + error).c_str());
      if (data->mvNode) vsapi->freeNode(data->mvNode);
      delete data;
      vsapi->freeNode(node);
      return;
    }
  }
  data->camera = config.camera;
  if (data->log) FGLOG_I(FG_NS, "lanes=%d", config.lanes);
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
  // Detection notes are emitted after the create path is chosen (srOnly / onGpu): the GPU-resident
  // path runs scene/duplicate detection with its own device measurement, while cadence detection
  // only exists as k7-provided GPU_CADENCE frame properties there.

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
  // DLAA is the SR pass at the source size: an explicit sr with no surviving target. The node keeps
  // the clip's geometry, and sr_order 0 keeps its meaning (the engine already runs at that size).
  const bool dlaaAsked = config.srWidth == 0 && srRequested(vsapi, in);
  // DLAA next to the frame generator corrupts the heap when the session is released (0xC0000374,
  // measured): the source-size pass hands its result back through a path that fails on a device
  // the generator shares. Until that is fixed, multi > 1 runs without the DLAA pass: the generator
  // keeps its interpolation and only DLAA is dropped, said once, here, as a warning.
  data->srDlaa = false;
  if (dlaaAsked && data->multi > 1) {
    FGLOG_W(FG_NS,
            "dlaa is not available with frame generation in this build (multi=%d): the DLSS SR "
            "pass at the source size is disabled. Name a target resolution to use SR, or use "
            "multi=1 for DLAA alone.",
            data->multi);
  }
  data->srSharpness = config.sharpness;
  data->srConfig = config;
  // DLSS SR only consumes RGBS (sr_session.cpp refuses YUV). Asked for an SR pass on a YUV clip, say
  // so once, here, and let every frame run the plain frame generator: failing every frame of a
  // playback chain is much worse than losing the upscale.
  if ((config.srWidth || data->srDlaa) && config.format.isYuv()) {
    data->srUnavailable = true;
    FGLOG_W(FG_NS,
            "sr is asked for but the source is %s: DLSS SR wants RGBS, running without it "
            "(put a RGBS conversion in front of this filter)",
            config.format.isYuv() ? "YUV" : "unsupported");
    if (config.srWidth) {
      config.srWidth = 0;
      config.srHeight = 0;
      data->srWidth = 0;
      data->srHeight = 0;
      data->vi.width = 0;
      data->vi.height = 0;
    }
  }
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
  bool gpuResident = false;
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
    VDL_TRACE("create: canUse -> %d err=%s", int(onGpu), error.c_str());
    gpuResident = onGpu;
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
    // Engines with their own Vulkan device (lsfg) need the core's device identity to pick the same
    // card; engines that only use CUDA ignore it.
    if (onGpu) {
      const VSVULKANAPI* vk = vsapi->getVulkanAPI();
      VSVulkanCoreInfo info{};
      char vkMsg[256] = {};
      if (!vk) {
        FGLOG_W(FG_NS,
                "getVulkanCoreInfo unavailable (no Vulkan API); the engine will not be pinned to "
                "the host's Vulkan device and may pick another GPU");
      } else if (!vk->getVulkanCoreInfo(core, &info, vkMsg, sizeof vkMsg)) {
        config.vsVulkan = true;
        std::memcpy(config.vsVulkanUuid, info.deviceUUID, sizeof config.vsVulkanUuid);
      } else {
        FGLOG_W(FG_NS,
                "getVulkanCoreInfo failed (%s); the engine will not be pinned to the host's Vulkan "
                "device and may pick another GPU",
                vkMsg[0] ? vkMsg : "no message");
      }
    }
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
    VDL_TRACE("create: acquire -> %p err=%s", (void*)data->session, error.c_str());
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

  if (!srOnly) {
    const bool gpuPath = gpuResident || resident == 2;
    if (gpuPath) {
      // The GPU-resident filters measure scene cuts and duplicates on the device (gpu::measurePair)
      // when GPU_SCENE frame properties are absent, so scene_threshold/duplicate_threshold are not
      // ignored; only cadence_threshold has no built-in GPU detection.
      if (sceneProvided && sceneArg > 0.0) {
        FGLOG_I(FG_NS,
                "scene_threshold=%.3f on the GPU-resident path: scene/duplicate detection uses "
                "the built-in GPU measurement unless k7 GPU_SCENE frame properties are present",
                sceneArg);
      }
      if (resident != 2 && data->log) {
        FGLOG_I(FG_NS,
                "GPU-resident path selected: scene/duplicate detection uses the built-in GPU "
                "measurement unless k7 GPU_SCENE properties are present; cadence detection needs "
                "k7 GPU_CADENCE properties");
      }
      if (data->cadenceThreshold > 0.0) {
        FGLOG_W(FG_NS,
                "warning: cadence_threshold=%.3f is ignored on the GPU-resident path; cadence "
                "detection comes from k7 (GPU_CADENCE) frame properties",
                data->cadenceThreshold);
      }
    } else if (data->log && (data->sceneThreshold > 0.0 || data->cadenceThreshold > 0.0)) {
      FGLOG_I(FG_NS, "built-in detection on the CPU path: scene=%.3f cadence=%.3f",
              data->sceneThreshold, data->cadenceThreshold);
    }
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
  VDL_TRACE("create: registering (gpuStage=%p)", (void*)data->gpuStage);
#else
  VDL_TRACE("create: registering (no resident build)");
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
  VDL_TRACE("create: done");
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
