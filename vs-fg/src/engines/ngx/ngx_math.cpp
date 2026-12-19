// NGX/DLSS-G session. The call order mirrors spike/main.cpp, which is proven against the
// dlssg_for_sm86 proxy on an sm_86 card:
//   Init -> GetCapabilityParameters -> AllocateParameters -> CREATE_DLSSG -> two Eval passes.
// Never switch to the static nvsdk_ngx_s.lib: the dynamic loader is what brings the real
// _nvngx.dll in from the DriverStore so the proxy can hook Feature creation.

#include "engines/ngx/ngx_session.h"
#include "engines/ngx/ngx_internal.h"

#include "gpu/d3d12/d3d12_ctx.h"
#include "common/fg_debug_log.h"
#include "common/fg_props.h"
#include "common/color_pack.h"
#include "common/mat4.h"
#include "engines/ngx/ngx_lease.h"
#if defined(FG_PLUGIN_VDLSSG)
#include "engines/ngx/sr_session.h"
#endif
#include "gpu/d3d12/nvof_motion.h"
#include "common/yuv.h"

using fg::fromLinear;
using fg::toLinear;
using fg::transferIsHdr;
using fg::YuvCoefficients;
using fg::YuvQuant;
using fg::YuvRowWriter;
using fg::yuvCoefficients;
using fg::yuvQuant;
using fg::yuvRowToRgb;
using fg::yuvStoreSample;
using fg::yuvWriteClamp;

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <emmintrin.h>
#include <wrl/client.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers_dlssg.h>
#include <nvsdk_ngx_helpers_dlssg_d3d.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <thread>
#include <vector>

// The camera side of the feature: jitter, the global-affine fit from the motion field, and the
// NGX eval options that carry it. Split out of ngx_session.cpp.
namespace vdlssg {

using Microsoft::WRL::ComPtr;
float haltonSample(int index, int base) {
  float f = 1.0f;
  float r = 0.0f;
  int i = index;
  while (i > 0) {
    f /= float(base);
    r += f * float(i % base);
    i /= base;
  }
  return r;
}


bool solve3(const double m[3][3], const double b[3], double out[3]) {
  const auto det3 = [](const double a[3][3]) {
    return a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) -
           a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
           a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
  };
  const double d = det3(m);
  if (std::fabs(d) < 1e-12) return false;
  for (int col = 0; col < 3; ++col) {
    double t[3][3];
    std::memcpy(t, m, sizeof(t));
    for (int r = 0; r < 3; ++r) t[r][col] = b[r];
    out[col] = det3(t) / d;
  }
  return true;
}

// Fits p_prev = A * p_cur (affine, in pixels) from one frame's motion field: the field already
// describes exactly that displacement. A single global fit keeps camera rotation/zoom and discards
// most object motion, so the solution is refined once on the samples that agree with it.
// out = {a0, a1, a2, b0, b1, b2}, identity = all zeros.
bool fitGlobalAffineLocal(const PlaneView& mv, uint32_t width, uint32_t height, float out[6]) {
  if (!mv.data[0] || !mv.data[1] || width == 0 || height == 0) return false;
  const float* pu = reinterpret_cast<const float*>(mv.data[0]);
  const float* pv = reinterpret_cast<const float*>(mv.data[1]);
  const std::ptrdiff_t su = mv.stride[0] / std::ptrdiff_t(sizeof(float));
  const std::ptrdiff_t sv = mv.stride[1] / std::ptrdiff_t(sizeof(float));
  constexpr uint32_t kStep = 16;

  // Coordinates are centred on the sample mean so the normal equations stay well conditioned.
  double mx = 0.0, my = 0.0, mtx = 0.0, mty = 0.0;
  long long count = 0;
  for (uint32_t y = 0; y < height; y += kStep) {
    for (uint32_t x = 0; x < width; x += kStep) {
      const double u = double(pu[std::ptrdiff_t(y) * su + x]);
      const double v = double(pv[std::ptrdiff_t(y) * sv + x]);
      if (!std::isfinite(u) || !std::isfinite(v)) continue;
      if (std::fabs(u) > 1000.0 || std::fabs(v) > 1000.0) continue;
      mx += double(x);
      my += double(y);
      mtx += double(x) + u;
      mty += double(y) + v;
      ++count;
    }
  }
  if (count < 64) return false;
  mx /= double(count);
  my /= double(count);
  mtx /= double(count);
  mty /= double(count);

  double sol[6] = {0, 0, 0, 0, 0, 0};
  int samples = 0;
  for (int pass = 0; pass < 2; ++pass) {
    double nn[3][3] = {};
    double bx[3] = {}, by[3] = {};
    int kept = 0;
    for (uint32_t y = 0; y < height; y += kStep) {
      for (uint32_t x = 0; x < width; x += kStep) {
        const double u = double(pu[std::ptrdiff_t(y) * su + x]);
        const double v = double(pv[std::ptrdiff_t(y) * sv + x]);
        if (!std::isfinite(u) || !std::isfinite(v)) continue;
        if (std::fabs(u) > 1000.0 || std::fabs(v) > 1000.0) continue;
        const double px = double(x) - mx;
        const double py = double(y) - my;
        const double tx = double(x) + u - mtx;
        const double ty = double(y) + v - mty;
        if (pass > 0) {
          // Second pass: drop samples the first solution does not explain (object motion).
          const double ex = sol[1] * px + sol[2] * py + sol[0];
          const double ey = sol[4] * px + sol[5] * py + sol[3];
          if (std::hypot(tx - ex, ty - ey) > 3.0) continue;
        }
        const double r[3] = {1.0, px, py};
        for (int i = 0; i < 3; ++i) {
          for (int j = 0; j < 3; ++j) nn[i][j] += r[i] * r[j];
          bx[i] += r[i] * tx;
          by[i] += r[i] * ty;
        }
        ++kept;
      }
    }
    if (kept < 64) return false;
    double sx[3], sy[3];
    if (!solve3(nn, bx, sx) || !solve3(nn, by, sy)) return false;
    sol[0] = sx[0];
    sol[1] = sx[1];
    sol[2] = sx[2];
    sol[3] = sy[0];
    sol[4] = sy[1];
    sol[5] = sy[2];
    samples = kept;
  }
  (void)samples;

  // Undo the centring: shift back into pixel space.
  out[0] = float(sol[0] + mtx - sol[1] * mx - sol[2] * my);
  out[1] = float(sol[1]);
  out[2] = float(sol[2]);
  out[3] = float(sol[3] + mty - sol[4] * mx - sol[5] * my);
  out[4] = float(sol[4]);
  out[5] = float(sol[5]);
  return true;
}

// Per-pass evaluation state, identical to the spike recipe.
void buildEvalOptions(NVSDK_NGX_DLSSG_Opt_Eval_Params& o, uint32_t width, uint32_t height,
                      bool reset, int camera, const float affine[6]) {
  for (int i = 0; i < 4; ++i) {
    o.cameraViewToClip[i][i] = 1.0f;
    o.clipToCameraView[i][i] = 1.0f;
    o.clipToLensClip[i][i] = 1.0f;
    o.clipToPrevClip[i][i] = 1.0f;
    o.prevClipToClip[i][i] = 1.0f;
  }
  o.mvecScale[0] = 1.0f / float(width);
  o.mvecScale[1] = 1.0f / float(height);
  o.cameraUp[1] = 1.0f;
  o.cameraRight[0] = 1.0f;
  o.cameraFwd[2] = 1.0f;
  o.cameraNear = 0.1f;
  o.cameraFar = 100.0f;
  o.cameraFOV = 1.04719755f;
  o.cameraAspectRatio = float(width) / float(height);
  o.cameraMotionIncluded = true;
  o.orthoProjection = true;
  o.depthInverted = false;
  o.motionVectorsInvalidValue = 65504.0f;
  o.mvecsSubrectSize = {width, height};
  o.depthSubrectSize = {width, height};
  o.hudLessSubrectSize = {width, height};
  o.backbufferSubrectSize = {width, height};
  o.outputInterpSubrectSize = {width, height};

  // Camera modes. The default (0) is what a caller with no camera to describe does: identity
  // matrices and an orthographic flag, which makes the runtime ignore near/far separation. Modes
  // 1-3 hand it a real perspective camera so the depth path has something to work with, and 2-3
  // also say how the camera itself moved between the two frames.
  constexpr float kFovY = 1.04719755f;  // same as cameraFOV above (60 degrees)
  if (camera >= 1) {
    float p[16];
    float pinv[16];
    perspectiveRH(kFovY, float(width) / float(height), o.cameraNear, o.cameraFar, p);
    if (invert4(p, pinv)) {
      for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
          o.cameraViewToClip[r][c] = p[r * 4 + c];
          o.clipToCameraView[r][c] = pinv[r * 4 + c];
        }
      }
      o.orthoProjection = false;
    }
  }
  if (camera >= 2) {
    // Pixel -> clip (row-vector convention): x = 2px/w - 1, y = 1 - 2py/h.
    const float s[16] = {2.0f / float(width), 0.0f, -1.0f, 0.0f,
                         0.0f, -2.0f / float(height), 1.0f, 0.0f,
                         0.0f, 0.0f, 1.0f, 0.0f,
                         0.0f, 0.0f, 0.0f, 1.0f};
    float sinv[16];
    // The affine maps the current frame's pixels onto the previous frame's pixels.
    const float a4[16] = {affine[1], affine[4], 0.0f, 0.0f,
                          affine[2], affine[5], 0.0f, 0.0f,
                          0.0f, 0.0f, 1.0f, 0.0f,
                          affine[0], affine[3], 0.0f, 1.0f};
    float tmp[16];
    float m[16];
    mul4(a4, s, tmp);
    if (invert4(s, sinv)) {
      mul4(sinv, tmp, m);
      float minv[16];
      for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) o.clipToPrevClip[r][c] = m[r * 4 + c];
      }
      if (invert4(m, minv)) {
        for (int r = 0; r < 4; ++r) {
          for (int c = 0; c < 4; ++c) o.prevClipToClip[r][c] = minv[r * 4 + c];
        }
      }
    }
    if (camera >= 3) o.cameraMotionIncluded = false;
  }
  o.reset = reset;
}

// jitter and the SR camera description are shared with sr_session.cpp, so they live at namespace
// scope.
void haltonJitter(int index, float& x, float& y) {
  x = haltonSample(index + 1, 2) - 0.5f;
  y = haltonSample(index + 1, 3) - 0.5f;
}

// The same camera description for DLSS SR, which takes the matrices in plain float[16] form rather
// than a per-feature option struct. Modes and the affine fit match buildEvalOptions exactly, so a
// script that is happy with `camera` for the frame generator gets the same camera for SR.
void buildSrCamera(int camera, uint32_t width, uint32_t height, const float affine[6],
                   SrCameraParams& out) {
  for (int i = 0; i < 4; ++i) {
    out.cameraViewToClip[i * 5] = 1.0f;
    out.clipToCameraView[i * 5] = 1.0f;
    out.clipToPrevClip[i * 5] = 1.0f;
  }
  out.jitterX = 0.0f;
  out.jitterY = 0.0f;
  out.cameraMotionIncluded = true;
  out.orthoProjection = true;

  constexpr float kFovY = 1.04719755f;
  if (camera >= 1) {
    float p[16];
    float pinv[16];
    perspectiveRH(kFovY, float(width) / float(height), 0.1f, 100.0f, p);
    if (invert4(p, pinv)) {
      for (int i = 0; i < 16; ++i) {
        out.cameraViewToClip[i] = p[i];
        out.clipToCameraView[i] = pinv[i];
      }
      out.orthoProjection = false;
    }
  }
  if (camera >= 2 && affine) {
    // Pixel -> clip (row-vector convention): x = 2px/w - 1, y = 1 - 2py/h.
    const float s[16] = {2.0f / float(width), 0.0f, -1.0f, 0.0f,
                         0.0f, -2.0f / float(height), 1.0f, 0.0f,
                         0.0f, 0.0f, 1.0f, 0.0f,
                         0.0f, 0.0f, 0.0f, 1.0f};
    const float a4[16] = {affine[1], affine[4], 0.0f, 0.0f,
                          affine[2], affine[5], 0.0f, 0.0f,
                          0.0f, 0.0f, 1.0f, 0.0f,
                          affine[0], affine[3], 0.0f, 1.0f};
    float sinv[16];
    float tmp[16];
    float m[16];
    mul4(a4, s, tmp);
    if (invert4(s, sinv)) {
      mul4(sinv, tmp, m);
      for (int i = 0; i < 16; ++i) out.clipToPrevClip[i] = m[i];
    }
  }
  if (camera >= 3) out.cameraMotionIncluded = false;
}

// ---------------------------------------------------------------- shared host-side transfer
// The frame generator and the SR session move the same kind of planes; only the texture family they
// address differs (the `sr` argument). The implementations live in the anonymous namespace above, so
// these are thin public entry points for sr_session.cpp.

// The camera fit walks the field at the field's own geometry: a half-size estimator output (one
// vector per 2x2 block) covers the same picture with half as many samples, so reading it at the
// frame size would run off the end of its rows.
bool fitGlobalAffine(const PlaneView& mv, uint32_t mvWidth, uint32_t mvHeight, uint32_t width,
                     uint32_t height, float out[6]) {
  (void)width;
  (void)height;
  return fitGlobalAffineLocal(mv, mvWidth, mvHeight, out);
}

}  // namespace vdlssg
