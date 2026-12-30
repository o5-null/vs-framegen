// vfg_bridge_gpu.cpp - the D3D11/CUDA stage of the native-filter bridge.
//
// mpv hands the bridge NV12/P010 textures shared as NT handles and a shared ID3D11Fence. The frames
// never come to the CPU:
//   1. wait the filter's fence, run a VideoProcessor blit into a bridge-owned RGB texture,
//   2. cuMemcpy2D that texture into the lane's linear source surface (registered in the session's
//      cuD3D11CtxCreate context),
//   3. let VfgSession interpolate into its linear output surfaces,
//   4. cuMemcpy2D each output back into a bridge-owned RGB texture,
//   5. blit those, through the same video processor, straight into mpv's shared output textures.
//
// Shared textures cannot be registered with CUDA at all (CUDA_ERROR_INVALID_HANDLE), which is why the
// bridge owns the RGB textures in the middle. Everything here is measured in test/probe/vfgintexop.cpp
// and test/probe/vfgvp.cpp; see docs/playkit-native-filter-integration.md.

#include "common/fg_debug_log.h"
#include "common/fg_scene.h"
#include "engines/vfg/vfg_bridge.h"
#include "common/fg_log.h"

#include "engines/vfg/vfg_session.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace vfgb {
namespace {

using CUresult = int;
using CUdevice = int;
using CUcontext = void*;
using CUstream = void*;
using CUarray = void*;
using CUgraphicsResource = void*;
using CUdeviceptr = unsigned long long;

// CUDA 12 x64 layout of CUDA_MEMCPY2D. Field-for-field; the probe checks the copied bytes to prove it.
struct Memcpy2D {
  size_t srcXInBytes, srcY;
  int srcMemoryType;
  const void* srcHost;
  CUdeviceptr srcDevice;
  CUarray srcArray;
  size_t srcPitch;
  size_t dstXInBytes, dstY;
  int dstMemoryType;
  void* dstHost;
  CUdeviceptr dstDevice;
  CUarray dstArray;
  size_t dstPitch;
  size_t WidthInBytes, Height;
};
static_assert(sizeof(Memcpy2D) == 128, "CUDA_MEMCPY2D x64 layout");

constexpr int kMemDevice = 2;
constexpr int kMemArray = 3;
// PK_MAX_OUT = 7 (multi <= 8), plus the two source textures.
constexpr int kOutMax = 7;
constexpr int kTexMax = 2 + kOutMax;

// Scene measurement, ported from fg_scene.cpp so the native filter sees the same numbers as the VS
// plugin: luma is sampled every 4 px, the duplicate test is the largest |luma difference| over that
// grid, the cut test is the L1/2 distance of two 9-bin orientation histograms built from forward
// differences, plus the luma corr/mae fallback shared with the VS plugin. The 96-byte HOG buffer
// comes back along with one 6-float luma-sum record per 16x16 group; no pixel data does.
const char kMeasureCs[] = R"(
cbuffer P : register(b0) {
  uint Width; uint Height; uint Cols; uint Rows;
  float LumaOffset; float LumaScale; float CodeScale; float MinMag;
};
Texture2D<float> Prev : register(t0);
Texture2D<float> Cur : register(t1);
RWBuffer<uint> Out : register(u0);
RWBuffer<float> Partial : register(u1);

#define BINS 9
#define PI 3.14159265358979

groupshared uint histA[BINS];
groupshared uint histB[BINS];
groupshared uint coveredA;
groupshared uint coveredB;
groupshared uint maxDiff;
groupshared float gStats[6][256];

float luma(Texture2D<float> t, uint gx, uint gy) {
  uint sx = min(gx * 4u, Width - 1u);
  uint sy = min(gy * 4u, Height - 1u);
  float s = t.Load(int3((int)sx, (int)sy, 0));
  return (s * CodeScale - LumaOffset) * LumaScale;
}

void grad(float gx, float gy, out uint bin, out uint weight) {
  weight = 0u;
  bin = 0u;
  float mag = sqrt(gx * gx + gy * gy);
  if (!(mag > MinMag)) return;
  float ang = atan2(gy, gx);
  if (ang < 0.0) ang += PI;
  int b = (int)(ang * (float(BINS) / PI));
  if (b < 0) b = 0;
  if (b >= BINS) b = BINS - 1;
  bin = (uint)b;
  weight = (uint)(mag * 4096.0 + 0.5);
  if (weight == 0u) weight = 1u;
}

[numthreads(16, 16, 1)]
void main(uint3 dt : SV_DispatchThreadID, uint3 gt : SV_GroupID, uint gi : SV_GroupIndex) {
  if (gi < BINS) { histA[gi] = 0u; histB[gi] = 0u; }
  if (gi == 0u) { coveredA = 0u; coveredB = 0u; maxDiff = 0u; }
  GroupMemoryBarrierWithGroupSync();

  const uint x = dt.x;
  const uint y = dt.y;
  if (x < Cols && y < Rows) {
    const float a = luma(Prev, x, y);
    const float b = luma(Cur, x, y);
    gStats[0][gi] = a;
    gStats[1][gi] = b;
    gStats[2][gi] = a * a;
    gStats[3][gi] = b * b;
    gStats[4][gi] = a * b;
    gStats[5][gi] = abs(a - b);
    const float d = abs(a - b);
    if (d > 0.0) InterlockedMax(maxDiff, (uint)(d * 65535.0 + 0.5));
    if (x + 1u < Cols && y + 1u < Rows) {
      const float ax = luma(Prev, x + 1u, y) - a;
      const float ay = luma(Prev, x, y + 1u) - a;
      const float bx = luma(Cur, x + 1u, y) - b;
      const float by = luma(Cur, x, y + 1u) - b;
      uint bin, w;
      grad(ax, ay, bin, w);
      if (w) { InterlockedAdd(histA[bin], w); InterlockedAdd(coveredA, 1u); }
      grad(bx, by, bin, w);
      if (w) { InterlockedAdd(histB[bin], w); InterlockedAdd(coveredB, 1u); }
    }
  } else {
    for (uint k = 0u; k < 6u; k++) gStats[k][gi] = 0.0;
  }
  GroupMemoryBarrierWithGroupSync();

  // Tree-reduce the luma sums inside the group; the host combines the per-group floats in double.
  for (uint stride = 128u; stride > 0u; stride >>= 1u) {
    if (gi < stride) {
      for (uint k = 0u; k < 6u; k++) gStats[k][gi] += gStats[k][gi + stride];
    }
    GroupMemoryBarrierWithGroupSync();
  }

  if (gi == 0u) {
    const uint groupsX = (Cols + 15u) / 16u;
    const uint gid = gt.x + gt.y * groupsX;
    for (uint k = 0u; k < 6u; k++) Partial[gid * 6u + k] = gStats[k][0];
    for (uint i = 0u; i < BINS; i++) {
      if (histA[i]) InterlockedAdd(Out[i], histA[i]);
      if (histB[i]) InterlockedAdd(Out[BINS + i], histB[i]);
    }
    if (coveredA) InterlockedAdd(Out[2u * BINS], coveredA);
    if (coveredB) InterlockedAdd(Out[2u * BINS + 1u], coveredB);
    if (maxDiff) InterlockedMax(Out[2u * BINS + 2u], maxDiff);
  }
}
)";

double nowMs() {
  static LARGE_INTEGER freq = [] {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    return f;
  }();
  LARGE_INTEGER t{};
  QueryPerformanceCounter(&t);
  return static_cast<double>(t.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

}  // namespace

// CuApi and Gpu are the header's opaque types; the helpers below stay in an anonymous namespace.
struct CuApi {
  HMODULE lib = nullptr;
  CUresult (*ctxPushCurrent)(CUcontext) = nullptr;
  CUresult (*ctxPopCurrent)(CUcontext*) = nullptr;
  CUresult (*graphicsRegister)(CUgraphicsResource*, ID3D11Resource*, unsigned) = nullptr;
  CUresult (*graphicsUnregister)(CUgraphicsResource) = nullptr;
  CUresult (*graphicsMap)(unsigned, CUgraphicsResource*, CUstream) = nullptr;
  CUresult (*graphicsUnmap)(unsigned, CUgraphicsResource*, CUstream) = nullptr;
  CUresult (*subResourceArray)(CUarray*, CUgraphicsResource, unsigned, unsigned) = nullptr;
  CUresult (*memcpy2DAsync)(const Memcpy2D*, CUstream) = nullptr;
  CUresult (*streamSynchronize)(CUstream) = nullptr;
  CUresult (*getErrorName)(CUresult, const char**) = nullptr;

  bool load() {
    if (lib)
      return true;
    lib = LoadLibraryW(L"nvcuda.dll");
    if (!lib)
      return false;
    const auto sym = [&](auto& fn, const char* name, const char* alt = nullptr) {
      FARPROC p = GetProcAddress(lib, name);
      if (!p && alt)
        p = GetProcAddress(lib, alt);
      using T = std::decay_t<decltype(fn)>;
      fn = reinterpret_cast<T>(p);
      return fn != nullptr;
    };
    bool ok = true;
    ok &= sym(ctxPushCurrent, "cuCtxPushCurrent_v2", "cuCtxPushCurrent");
    ok &= sym(ctxPopCurrent, "cuCtxPopCurrent_v2", "cuCtxPopCurrent");
    ok &= sym(graphicsRegister, "cuGraphicsD3D11RegisterResource");
    ok &= sym(graphicsUnregister, "cuGraphicsUnregisterResource");
    ok &= sym(graphicsMap, "cuGraphicsMapResources");
    ok &= sym(graphicsUnmap, "cuGraphicsUnmapResources");
    ok &= sym(subResourceArray, "cuGraphicsSubResourceGetMappedArray");
    // _v2 takes today's CUDA_MEMCPY2D; the unversioned export kept the CUDA 3.1 layout.
    ok &= sym(memcpy2DAsync, "cuMemcpy2DAsync_v2", "cuMemcpy2DAsync");
    ok &= sym(streamSynchronize, "cuStreamSynchronize");
    ok &= sym(getErrorName, "cuGetErrorName");
    return ok;
  }

  const char* err(int rc) {
    const char* name = nullptr;
    return (getErrorName && getErrorName(rc, &name) == 0 && name) ? name : "CUDA error";
  }
};

struct Gpu {
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  ComPtr<ID3D11Device1> dev1;
  ComPtr<ID3D11Device5> dev5;
  ComPtr<ID3D11DeviceContext4> ctx4;
  ComPtr<ID3D11VideoDevice> vdev;
  ComPtr<ID3D11VideoContext> vctx;
  ComPtr<ID3D11VideoContext1> vctx1;  // DXGI colour spaces: the only way to ask the VP for BT.2020
  ComPtr<ID3D11VideoProcessorEnumerator> vpEnum;
  ComPtr<ID3D11VideoProcessor> vp;
  ComPtr<ID3D11Query> idle;
  // Scene measurement: a compute pass reads both luma planes and writes 21 counters (96 bytes)
  // plus one 6-float luma-sum record per 16x16 group. Only those counters come back; the frames
  // themselves never leave the GPU.
  ComPtr<ID3D11ComputeShader> measureCs;
  ComPtr<ID3D11Buffer> measureParams;
  ComPtr<ID3D11Buffer> measureResult;
  ComPtr<ID3D11Buffer> measureStaging;
  ComPtr<ID3D11UnorderedAccessView> measureUav;
  ComPtr<ID3D11Buffer> measurePartial;
  ComPtr<ID3D11Buffer> measurePartialStaging;
  ComPtr<ID3D11UnorderedAccessView> measurePartialUav;
  uint32_t measurePartialFloats = 0;
  bool measureAvailable = false;
  double cutThreshold = 0.12;
  double dupThreshold = 0.005;  // same defaults as fg_create.cpp (VS vfg)
  bool quiet = false;           // desc.flags QUIET: force per-pair debug lines off
  vfg::VfgSession* session = nullptr;
  vdlssg_bridge_format in{};
  vdlssg_bridge_format out{};
  int width = 0;
  int height = 0;
  DXGI_FORMAT rgbFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
  ComPtr<ID3D11Texture2D> rgb[kTexMax];  // 0/1 sources, 2..8 outputs
  CUgraphicsResource registered[kTexMax] = {};
  int regCount = 0;
  CuApi cu;
  std::unordered_map<void*, ComPtr<ID3D11Texture2D>> opened;
  std::unordered_map<void*, ComPtr<ID3D11Fence>> fences;
  std::unordered_map<void*, uint64_t> fenceMax;
  bool debug = false;

  ~Gpu() {
    if (session) {
      CUcontext prev = nullptr;
      if (cu.ctxPushCurrent && cu.ctxPushCurrent(session->cudaContext()) == 0) {
        for (int i = 0; i < regCount; i++)
          if (registered[i] && cu.graphicsUnregister)
            cu.graphicsUnregister(registered[i]);
        cu.ctxPopCurrent(&prev);
      }
    }
  }
};

namespace {

std::string hrText(const char* what, HRESULT hr) {
  char buf[256];
  std::snprintf(buf, sizeof buf, "%s failed (0x%08lx)", what, static_cast<unsigned long>(hr));
  return buf;
}

bool create_device(Gpu& g, int adapterIndex, std::string& error) {
  ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
    error = "CreateDXGIFactory1 failed";
    return false;
  }
  ComPtr<IDXGIAdapter1> adapter;
  if (factory->EnumAdapters1(static_cast<UINT>(adapterIndex), &adapter) == DXGI_ERROR_NOT_FOUND) {
    error = "the requested adapter does not exist";
    return false;
  }
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  D3D_FEATURE_LEVEL got{};
  const HRESULT hr = D3D11CreateDevice(
      adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2,
      D3D11_SDK_VERSION, &g.dev, &got, &g.ctx);
  if (FAILED(hr)) {
    error = hrText("D3D11CreateDevice", hr);
    return false;
  }
  if (FAILED(g.dev.As(&g.dev1)) || FAILED(g.dev.As(&g.dev5)) || FAILED(g.ctx.As(&g.ctx4)) ||
      FAILED(g.dev.As(&g.vdev)) || FAILED(g.ctx.As(&g.vctx))) {
    error = "the bridge device has no D3D11.4 video interfaces";
    return false;
  }
  // Optional on older runtimes; when present it carries the BT.2020 colour spaces the legacy
  // D3D11_VIDEO_PROCESSOR_COLOR_SPACE enum cannot express.
  g.ctx.As(&g.vctx1);
  D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
  cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
  cd.InputWidth = static_cast<UINT>(g.width);
  cd.InputHeight = static_cast<UINT>(g.height);
  cd.OutputWidth = static_cast<UINT>(g.width);
  cd.OutputHeight = static_cast<UINT>(g.height);
  cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
  if (FAILED(g.vdev->CreateVideoProcessorEnumerator(&cd, &g.vpEnum)) ||
      FAILED(g.vdev->CreateVideoProcessor(g.vpEnum.Get(), 0, &g.vp))) {
    error = "the bridge video processor could not be created";
    return false;
  }
  return true;
}

D3D11_VIDEO_PROCESSOR_COLOR_SPACE yuvSpace(const vdlssg_bridge_format& f) {
  D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs{};
  cs.Usage = 0;  // playback
  // BT.601 (5/6) is 0, BT.709 (1/7) is 1. The legacy enum has no BT.2020; yuvSpace1 below is used
  // when ID3D11VideoContext1 is available, and this path only sees 2020 on old runtimes.
  cs.YCbCr_Matrix = (f.matrix == 5 || f.matrix == 6) ? 0u : 1u;
  cs.Nominal_Range = f.full_range ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255
                                  : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
  return cs;
}

// BT.2020 (and BT.601/709) as DXGI colour spaces, for VideoProcessorSet*ColorSpace1.
// The transfer function decides which variant: PQ (H.273 16) is only defined as G2084 studio,
// HLG (18) has studio/full, everything else uses the G22 variants.
bool p2020(const vdlssg_bridge_format& f) {
  return f.matrix == 9 || f.matrix == 10 || f.primaries == 9;
}

DXGI_COLOR_SPACE_TYPE yuvSpace1(const vdlssg_bridge_format& f) {
  const bool full = f.full_range != 0;
  if (p2020(f)) {
    if (f.transfer == 16) return DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020;
    if (f.transfer == 18)
      return full ? DXGI_COLOR_SPACE_YCBCR_FULL_GHLG_TOPLEFT_P2020
                  : DXGI_COLOR_SPACE_YCBCR_STUDIO_GHLG_TOPLEFT_P2020;
    return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020
                : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020;
  }
  if (f.matrix == 5 || f.matrix == 6)
    return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601
                : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601;
  return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709
              : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
}

// RGB end of the same conversion. PQ keeps its transfer (G2084); HLG has no RGB GHLG enum, so it
// stays in the G22 P2020 space as an approximation.
DXGI_COLOR_SPACE_TYPE rgbSpace1(const vdlssg_bridge_format& f) {
  if (p2020(f)) {
    if (f.transfer == 16) return DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020;
  }
  return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
}

D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgbSpace() {
  D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs{};
  cs.Usage = 0;
  cs.RGB_Range = 1;  // full
  cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
  return cs;
}

bool waitIdle(Gpu& g) {
  if (!g.idle) {
    D3D11_QUERY_DESC qd{};
    qd.Query = D3D11_QUERY_EVENT;
    if (FAILED(g.dev->CreateQuery(&qd, &g.idle)))
      return false;
  }
  g.ctx->End(g.idle.Get());
  g.ctx->Flush();
  while (g.ctx->GetData(g.idle.Get(), nullptr, 0, 0) == S_FALSE)
    Sleep(0);
  return true;
}

ComPtr<ID3D11Texture2D> openShared(Gpu& g, void* handle) {
  auto it = g.opened.find(handle);
  if (it != g.opened.end())
    return it->second;
  ComPtr<ID3D11Texture2D> tex;
  if (FAILED(g.dev1->OpenSharedResource1(static_cast<HANDLE>(handle), IID_PPV_ARGS(&tex))))
    return nullptr;
  g.opened.emplace(handle, tex);
  return tex;
}

// One blit of the full frame. Views must stay alive until the GPU has finished with them, so they are
// returned to the caller and released after waitIdle().
bool blit(Gpu& g, ID3D11Texture2D* src, ID3D11Texture2D* dst, bool srcIsYuv, std::string& error,
          std::vector<ComPtr<ID3D11VideoProcessorInputView>>& inputViews,
          std::vector<ComPtr<ID3D11VideoProcessorOutputView>>& outputViews) {
  // The source's colour space follows what it holds: YUV for the input pass, the lane's RGB otherwise,
  // and the destination gets the opposite. Skipping this yields a wrong colour (probe: R=0/G=337/B=0).
  if (g.vctx1) {
    // The lane texture holds whatever the input pass wrote, so the RGB side follows g.in in both
    // directions; only the YUV target describes what the output handle expects.
    const DXGI_COLOR_SPACE_TYPE stream = srcIsYuv ? yuvSpace1(g.in) : rgbSpace1(g.in);
    const DXGI_COLOR_SPACE_TYPE target = srcIsYuv ? rgbSpace1(g.in) : yuvSpace1(g.out);
    static bool logged[2] = {false, false};
    const int slot = srcIsYuv ? 0 : 1;
    if (g.debug && !logged[slot]) {
      logged[slot] = true;
      FGLOG_I("vvfg",
                   "colorspace %s: prim=%u trc=%u matrix=%d full=%d stream=%d target=%d",
                   srcIsYuv ? "in" : "out", g.in.primaries, g.in.transfer, g.in.matrix,
                   g.in.full_range ? 1 : 0, static_cast<int>(stream), static_cast<int>(target));
    }
    g.vctx1->VideoProcessorSetStreamColorSpace1(g.vp.Get(), 0, stream);
    g.vctx1->VideoProcessorSetOutputColorSpace1(g.vp.Get(), target);
  } else {
    const D3D11_VIDEO_PROCESSOR_COLOR_SPACE streamSpace = srcIsYuv ? yuvSpace(g.in) : rgbSpace();
    g.vctx->VideoProcessorSetStreamColorSpace(g.vp.Get(), 0, &streamSpace);
    const D3D11_VIDEO_PROCESSOR_COLOR_SPACE outSpace = srcIsYuv ? rgbSpace() : yuvSpace(g.out);
    g.vctx->VideoProcessorSetOutputColorSpace(g.vp.Get(), &outSpace);
  }

  RECT full{0, 0, g.width, g.height};
  g.vctx->VideoProcessorSetOutputTargetRect(g.vp.Get(), TRUE, &full);
  g.vctx->VideoProcessorSetStreamSourceRect(g.vp.Get(), 0, TRUE, &full);
  g.vctx->VideoProcessorSetStreamDestRect(g.vp.Get(), 0, TRUE, &full);
  g.vctx->VideoProcessorSetStreamFrameFormat(g.vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);

  ComPtr<ID3D11VideoProcessorInputView> inView;
  D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv{};
  iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
  HRESULT hr = g.vdev->CreateVideoProcessorInputView(src, g.vpEnum.Get(), &iv, &inView);
  if (FAILED(hr)) {
    error = hrText("CreateVideoProcessorInputView", hr);
    return false;
  }
  ComPtr<ID3D11VideoProcessorOutputView> outView;
  D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov{};
  ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
  hr = g.vdev->CreateVideoProcessorOutputView(dst, g.vpEnum.Get(), &ov, &outView);
  if (FAILED(hr)) {
    error = hrText("CreateVideoProcessorOutputView", hr);
    return false;
  }
  D3D11_VIDEO_PROCESSOR_STREAM s{};
  s.Enable = TRUE;
  s.pInputSurface = inView.Get();
  hr = g.vctx->VideoProcessorBlt(g.vp.Get(), outView.Get(), 0, 1, &s);
  if (FAILED(hr)) {
    error = hrText("VideoProcessorBlt", hr);
    return false;
  }
  inputViews.push_back(inView);
  outputViews.push_back(outView);
  return true;
}

bool mapCopy(Gpu& g, int slot, CUdeviceptr linear, bool toLinear, std::string& error) {
  CUarray arr = nullptr;
  CUstream stream = static_cast<CUstream>(g.session->cudaStream());
  int rc = g.cu.graphicsMap(1, &g.registered[slot], stream);
  // Only a resource that was actually mapped may be unmapped; calling cuGraphicsUnmapResources on a
  // failed map leaves the interop state undefined.
  const bool mapped = rc == 0;
  if (mapped)
    rc = g.cu.subResourceArray(&arr, g.registered[slot], 0, 0);
  if (rc == 0) {
    Memcpy2D m{};
    if (toLinear) {
      m.srcMemoryType = kMemArray;
      m.srcArray = arr;
      m.dstMemoryType = kMemDevice;
      m.dstDevice = linear;
      m.dstPitch = static_cast<size_t>(g.width) * 4;
    } else {
      m.srcMemoryType = kMemDevice;
      m.srcDevice = linear;
      m.srcPitch = static_cast<size_t>(g.width) * 4;
      m.dstMemoryType = kMemArray;
      m.dstArray = arr;
    }
    m.WidthInBytes = static_cast<size_t>(g.width) * 4;
    m.Height = static_cast<size_t>(g.height);
    rc = g.cu.memcpy2DAsync(&m, stream);
  }
  // The unmap below drains the stream itself, so a separate streamSynchronize would only add a wait.
  if (rc != 0) {
    char buf[192];
    std::snprintf(buf, sizeof buf, "CUDA %s copy failed: %d (%s)", toLinear ? "texture->linear" : "linear->texture",
                  rc, g.cu.err(rc));
    error = buf;
  }
  if (mapped)
    g.cu.graphicsUnmap(1, &g.registered[slot], stream);
  return rc == 0;
}

// Compiles the scene-measurement shader and its HOG result buffer plus per-group luma sums.
// Failure is not fatal: the bridge keeps interpolating, just without cut/duplicate handling.
bool initMeasure(Gpu& g, std::string& error) {
  ComPtr<ID3DBlob> code;
  ComPtr<ID3DBlob> log;
  const HRESULT hr = D3DCompile(kMeasureCs, sizeof(kMeasureCs) - 1, "vfg_measure", nullptr, nullptr,
                                "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &log);
  if (FAILED(hr)) {
    const char* text = log ? static_cast<const char*>(log->GetBufferPointer()) : "D3DCompile failed";
    error = text;
    return false;
  }
  if (FAILED(g.dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr,
                                        &g.measureCs))) {
    error = "CreateComputeShader failed";
    return false;
  }
  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = 32;
  bd.Usage = D3D11_USAGE_DYNAMIC;
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  if (FAILED(g.dev->CreateBuffer(&bd, nullptr, &g.measureParams))) {
    error = "the measure constant buffer could not be created";
    return false;
  }
  bd = {};
  bd.ByteWidth = 96;  // 24 uints; 21 are used
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
  if (FAILED(g.dev->CreateBuffer(&bd, nullptr, &g.measureResult))) {
    error = "the measure result buffer could not be created";
    return false;
  }
  D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
  ud.Format = DXGI_FORMAT_R32_UINT;
  ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
  ud.Buffer.NumElements = 24;
  if (FAILED(g.dev->CreateUnorderedAccessView(g.measureResult.Get(), &ud, &g.measureUav))) {
    error = "the measure UAV could not be created";
    return false;
  }
  bd = {};
  bd.ByteWidth = 96;
  bd.Usage = D3D11_USAGE_STAGING;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  if (FAILED(g.dev->CreateBuffer(&bd, nullptr, &g.measureStaging))) {
    error = "the measure staging buffer could not be created";
    return false;
  }
  const uint32_t cols = (static_cast<uint32_t>(g.width) + 3u) / 4u;
  const uint32_t rows = (static_cast<uint32_t>(g.height) + 3u) / 4u;
  const uint32_t groups = ((cols + 15u) / 16u) * ((rows + 15u) / 16u);
  g.measurePartialFloats = groups * 6u;
  bd = {};
  bd.ByteWidth = g.measurePartialFloats * sizeof(float);
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
  if (FAILED(g.dev->CreateBuffer(&bd, nullptr, &g.measurePartial))) {
    error = "the measure luma-sum buffer could not be created";
    return false;
  }
  ud = {};
  ud.Format = DXGI_FORMAT_R32_FLOAT;
  ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
  ud.Buffer.NumElements = g.measurePartialFloats;
  if (FAILED(g.dev->CreateUnorderedAccessView(g.measurePartial.Get(), &ud, &g.measurePartialUav))) {
    error = "the measure luma-sum UAV could not be created";
    return false;
  }
  bd = {};
  bd.ByteWidth = g.measurePartialFloats * sizeof(float);
  bd.Usage = D3D11_USAGE_STAGING;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  if (FAILED(g.dev->CreateBuffer(&bd, nullptr, &g.measurePartialStaging))) {
    error = "the measure luma-sum staging buffer could not be created";
    return false;
  }
  return true;
}

// Port of fg_scene.cpp::measureScene to a compute pass over the two luma planes. Fills the same
// SceneMeasure as the VS plugin: hog/blockMax plus the luma corr/mae/whiteFlash fallback.
bool measurePair(Gpu& g, ID3D11Texture2D* prev, ID3D11Texture2D* cur, fg::SceneMeasure& out,
                 std::string& error) {
  const bool p010 = g.in.dxgi_format == 104;
  D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
  sd.Format = p010 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
  sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  sd.Texture2D.MipLevels = 1;
  ComPtr<ID3D11ShaderResourceView> srv[2];
  for (int i = 0; i < 2; i++) {
    if (FAILED(g.dev->CreateShaderResourceView(i == 0 ? prev : cur, &sd, &srv[i]))) {
      error = "the luma plane cannot be viewed as a shader resource";
      return false;
    }
  }

  struct Params {
    uint32_t width, height, cols, rows;
    float offset, scale, code, minMag;
  } p{};
  p.width = static_cast<uint32_t>(g.width);
  p.height = static_cast<uint32_t>(g.height);
  p.cols = (p.width + 3) / 4;
  p.rows = (p.height + 3) / 4;
  const int bits = p010 ? 10 : 8;
  const float step = static_cast<float>(1 << (bits - 8));
  if (g.in.full_range) {
    p.offset = 0.0f;
    p.scale = 1.0f / static_cast<float>((1 << bits) - 1);
  } else {
    p.offset = 16.0f * step;
    p.scale = 1.0f / (219.0f * step);
  }
  // P010 stores 10-bit codes left-aligned in 16 bits; R16_UNORM reads raw/65535, so scale back to
  // code units. NV12's R8_UNORM already reads code units.
  p.code = p010 ? 65535.0f / 64.0f : 255.0f;
  p.minMag = 0.02f;

  D3D11_MAPPED_SUBRESOURCE map{};
  if (FAILED(g.ctx->Map(g.measureParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) {
    error = "the measure parameters could not be mapped";
    return false;
  }
  std::memcpy(map.pData, &p, sizeof p);
  g.ctx->Unmap(g.measureParams.Get(), 0);

  const UINT zeros[4] = {};
  g.ctx->ClearUnorderedAccessViewUint(g.measureUav.Get(), zeros);

  ID3D11ShaderResourceView* srvs[2] = {srv[0].Get(), srv[1].Get()};
  ID3D11Buffer* cb = g.measureParams.Get();
  ID3D11UnorderedAccessView* uavs[2] = {g.measureUav.Get(), g.measurePartialUav.Get()};
  g.ctx->CSSetShader(g.measureCs.Get(), nullptr, 0);
  g.ctx->CSSetConstantBuffers(0, 1, &cb);
  g.ctx->CSSetShaderResources(0, 2, srvs);
  g.ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
  g.ctx->Dispatch((p.cols + 15) / 16, (p.rows + 15) / 16, 1);
  ID3D11UnorderedAccessView* noUavs[2] = {nullptr, nullptr};
  g.ctx->CSSetUnorderedAccessViews(0, 2, noUavs, nullptr);
  ID3D11ShaderResourceView* noSrvs[2] = {nullptr, nullptr};
  g.ctx->CSSetShaderResources(0, 2, noSrvs);
  g.ctx->CSSetShader(nullptr, nullptr, 0);

  g.ctx->CopyResource(g.measureStaging.Get(), g.measureResult.Get());
  g.ctx->CopyResource(g.measurePartialStaging.Get(), g.measurePartial.Get());
  if (FAILED(g.ctx->Map(g.measureStaging.Get(), 0, D3D11_MAP_READ, 0, &map))) {
    error = "the measure result could not be read back";
    return false;
  }
  uint32_t r[24] = {};
  std::memcpy(r, map.pData, sizeof r);
  g.ctx->Unmap(g.measureStaging.Get(), 0);

  std::vector<float> partial(g.measurePartialFloats);
  if (FAILED(g.ctx->Map(g.measurePartialStaging.Get(), 0, D3D11_MAP_READ, 0, &map))) {
    error = "the measure luma sums could not be read back";
    return false;
  }
  std::memcpy(partial.data(), map.pData, partial.size() * sizeof(float));
  g.ctx->Unmap(g.measurePartialStaging.Get(), 0);

  double sumA = 0.0, sumB = 0.0, sumA2 = 0.0, sumB2 = 0.0, sumAB = 0.0, sumAbsDiff = 0.0;
  for (std::size_t i = 0; i + 5 < partial.size(); i += 6) {
    sumA += partial[i];
    sumB += partial[i + 1];
    sumA2 += partial[i + 2];
    sumB2 += partial[i + 3];
    sumAB += partial[i + 4];
    sumAbsDiff += partial[i + 5];
  }

  fg::SceneMeasure measure;
  const double nSamples = double(p.cols) * double(p.rows);
  const double meanA = sumA / nSamples;
  const double meanB = sumB / nSamples;
  const double varA = (std::max)(0.0, sumA2 / nSamples - meanA * meanA);
  const double varB = (std::max)(0.0, sumB2 / nSamples - meanB * meanB);
  const double stdA = std::sqrt(varA);
  const double stdB = std::sqrt(varB);
  const double cov = sumAB / nSamples - meanA * meanB;
  measure.mae = sumAbsDiff / nSamples;
  measure.whiteFlash = fg::isWhiteFlash(meanA, stdA) || fg::isWhiteFlash(meanB, stdB);
  if (stdA < 1e-6 || stdB < 1e-6)
    measure.corr = std::fabs(meanA - meanB) < 1e-6 ? 1.0 : 0.0;
  else
    measure.corr = std::clamp(cov / (stdA * stdB), -1.0, 1.0);
  measure.blockMax = r[20] / 65535.0;

  const int sampleCount = (static_cast<int>(p.cols) - 1) * (static_cast<int>(p.rows) - 1);
  double histA[9] = {};
  double histB[9] = {};
  double totalA = 0.0;
  double totalB = 0.0;
  for (int i = 0; i < 9; i++) {
    histA[i] = r[i] / 4096.0;
    histB[i] = r[9 + i] / 4096.0;
    totalA += histA[i];
    totalB += histB[i];
  }
  measure.hog = 0.0;
  if (p.cols >= 3 && p.rows >= 3 && sampleCount > 0 && totalA > 1e-8 && totalB > 1e-8 &&
      r[18] >= 0.05 * sampleCount && r[19] >= 0.05 * sampleCount) {
    double distance = 0.0;
    for (int i = 0; i < 9; i++)
      distance += std::fabs(histA[i] / totalA - histB[i] / totalB);
    measure.hog = 0.5 * distance;
  }
  out = measure;
  return true;
}

}  // namespace

Gpu* create(const vdlssg_bridge_desc* desc, const vdlssg_bridge_format& in,
            const vdlssg_bridge_format& out, int& adapter_index, std::string& error) {
  int index = 0;
  if (desc->adapter_index != 0xFFFFFFFFu) {
    index = static_cast<int>(desc->adapter_index);
  } else {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
      error = "CreateDXGIFactory1 failed";
      return nullptr;
    }
    bool found = false;
    for (UINT i = 0;; i++) {
      ComPtr<IDXGIAdapter1> adapter;
      if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND)
        break;
      DXGI_ADAPTER_DESC1 ad{};
      if (FAILED(adapter->GetDesc1(&ad)))
        continue;
      if (ad.AdapterLuid.LowPart == desc->luid_low &&
          static_cast<int32_t>(ad.AdapterLuid.HighPart) == static_cast<int32_t>(desc->luid_high)) {
        index = static_cast<int>(i);
        found = true;
        break;
      }
    }
    if (!found) {
      error = "no DXGI adapter matches the filter's LUID";
      return nullptr;
    }
  }
  adapter_index = index;

  auto* g = new Gpu();
  g->in = in;
  g->out = out;
  g->width = static_cast<int>(in.width);
  g->height = static_cast<int>(in.height);
  if (!g->cu.load()) {
    error = "nvcuda.dll is missing the CUDA/D3D11 interop entry points";
    delete g;
    return nullptr;
  }
  if (!create_device(*g, index, error)) {
    delete g;
    return nullptr;
  }
  return g;
}

void settings(Gpu* gpu, float cut, float duplicate) {
  if (!gpu) return;
  // 0 disables the check, matching the VS filter's scene_threshold semantics.
  if (cut >= 0.0f && cut <= 1.0f) gpu->cutThreshold = cut;
  if (duplicate >= 0.0f && duplicate <= 1.0f) gpu->dupThreshold = duplicate;
}

void set_quiet(Gpu* gpu, bool quiet) {
  if (gpu) gpu->quiet = quiet;
}

void* device(Gpu* gpu) { return gpu ? gpu->dev.Get() : nullptr; }

bool attach(Gpu* gpu, vfg::VfgSession* session, std::string& error) {
  Gpu& g = *gpu;
  if (!session) {
    error = "no session";
    return false;
  }
  g.session = session;
  g.debug = std::getenv("PLAYKIT_DEBUG") != nullptr &&
            (std::strtoul(std::getenv("PLAYKIT_DEBUG"), nullptr, 0) & 0x40u) != 0 && !g.quiet;
  g.rgbFormat = session->eightBit() ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R10G10B10A2_UNORM;
  const int count = 2 + kOutMax;
  for (int i = 0; i < count; i++) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(g.width);
    td.Height = static_cast<UINT>(g.height);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = g.rgbFormat;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    // Deliberately not shared: CUDA refuses shared resources at registration.
    if (FAILED(g.dev->CreateTexture2D(&td, nullptr, &g.rgb[i]))) {
      error = "the bridge's RGB texture could not be created";
      return false;
    }
  }
  CUcontext prev = nullptr;
  if (g.cu.ctxPushCurrent(session->cudaContext()) != 0) {
    error = "the session's CUDA context could not be bound";
    return false;
  }
  for (int i = 0; i < count; i++) {
    const int rc = g.cu.graphicsRegister(&g.registered[i], g.rgb[i].Get(), 0);
    if (rc != 0) {
      char buf[192];
      std::snprintf(buf, sizeof buf, "cuGraphicsD3D11RegisterResource failed: %d (%s)", rc, g.cu.err(rc));
      error = buf;
      g.cu.ctxPopCurrent(&prev);
      return false;
    }
    g.regCount = i + 1;
  }
  g.cu.ctxPopCurrent(&prev);

  const char* cut = std::getenv("VDLSSG_CUT");
  const char* dup = std::getenv("VDLSSG_DUP");
  const char* measure = std::getenv("VDLSSG_MEASURE");
  // Desc values arrived through vfgb::settings; the env vars stay as a debugging override.
  if (cut) g.cutThreshold = std::atof(cut);
  if (dup) g.dupThreshold = std::atof(dup);
  std::string measureError;
  g.measureAvailable = !(measure && std::atoi(measure) == 0) && initMeasure(g, measureError);
  if (!g.measureAvailable && (!measure || std::atoi(measure) != 0))
    FGLOG_I("vvfg", "scene measurement disabled: %s", measureError.c_str());
  return true;
}

bool configure(Gpu* gpu, const vdlssg_bridge_format& in, const vdlssg_bridge_format& out,
               std::string& error) {
  Gpu& g = *gpu;
  if (in.width != static_cast<uint32_t>(g.width) || in.height != static_cast<uint32_t>(g.height) ||
      out.width != in.width || out.height != in.height) {
    error = "E_UNSUPPORTED: changing size needs a new bridge";
    return false;
  }
  // The opened shared textures belong to the previous stream; a reconfigure means new ones.
  g.opened.clear();
  g.fences.clear();
  g.fenceMax.clear();
  g.in = in;
  g.out = out;
  return true;
}

// A seek: the pair history is meaningless and mpv's frame pool hands out fresh shared handles next, so
// the caches keyed by the old handles go. Only called after the dispatcher drained, so no execution can
// still be holding one of them.
void reset_caches(Gpu* gpu) {
  if (!gpu)
    return;
  gpu->opened.clear();
  gpu->fences.clear();
  gpu->fenceMax.clear();
}

bool check_output(Gpu* gpu, void* handle, const vdlssg_bridge_format& out, std::string& error) {
  Gpu& g = *gpu;
  ComPtr<ID3D11Texture2D> tex;
  if (FAILED(g.dev1->OpenSharedResource1(static_cast<HANDLE>(handle), IID_PPV_ARGS(&tex)))) {
    error = "an out handle cannot be opened on the bridge device";
    return false;
  }
  D3D11_TEXTURE2D_DESC td{};
  tex->GetDesc(&td);
  if (td.Width != out.width || td.Height != out.height ||
      static_cast<int>(td.Format) != out.dxgi_format) {
    char buf[192];
    std::snprintf(buf, sizeof buf, "out handle is %ux%u fmt=%d, declared %ux%u fmt=%d",
                  static_cast<unsigned>(td.Width), static_cast<unsigned>(td.Height),
                  static_cast<int>(td.Format), out.width, out.height, out.dxgi_format);
    error = buf;
    return false;
  }
  return true;
}

void execute(Gpu* gpu, const vdlssg::WorkItem& work, vdlssg::TicketResult& result) {
  Gpu& g = *gpu;
  const double t0 = nowMs();
  double blitInMs = 0, copyInMs = 0, generateMs = 0, copyOutMs = 0, blitOutMs = 0;
  std::string error;
  const auto fail = [&](int status, const std::string& why) {
    result.status = status;
    std::snprintf(result.error, sizeof result.error, "%s", why.c_str());
    result.wall_ms = static_cast<float>(nowMs() - t0);
  };
  if (!g.session) {
    fail(VDLSSG_E_INVALID_ARG, "bridge is not attached");
    return;
  }
  const uint32_t count = work.multi > 1 ? work.multi - 1 : 1;
  if (count > kOutMax) {
    fail(VDLSSG_E_INVALID_ARG, "too many in-betweens for one pair");
    return;
  }

  // 1. The filter signalled its fence after copying the pair into its shared inputs. Waiting on the
  //    immediate context orders every blit below behind that copy.
  if (work.fence_handle) {
    ComPtr<ID3D11Fence> fence;
    auto it = g.fences.find(work.fence_handle);
    if (it == g.fences.end()) {
      if (FAILED(g.dev5->OpenSharedFence(static_cast<HANDLE>(work.fence_handle), IID_PPV_ARGS(&fence)))) {
        fail(VDLSSG_E_FORMAT, "fence_handle cannot be opened as ID3D11Fence");
        return;
      }
      g.fences.emplace(work.fence_handle, fence);
    } else {
      fence = it->second;
    }
    g.ctx4->Wait(fence.Get(), work.fence_value);
  }

  std::vector<ComPtr<ID3D11VideoProcessorInputView>> viewsIn;
  std::vector<ComPtr<ID3D11VideoProcessorOutputView>> viewsOut;

  // 2. Shared NV12/P010 -> the bridge's own RGB, on the GPU.
  ComPtr<ID3D11Texture2D> prevTex = openShared(g, work.prev);
  ComPtr<ID3D11Texture2D> curTex = openShared(g, work.cur);
  if (!prevTex || !curTex) {
    fail(VDLSSG_E_FORMAT, "an input handle cannot be opened on the bridge device");
    return;
  }

  // 2.5 Scene measurement, the same metric as the VS plugin (fg_scene.cpp). Only a 96-byte HOG
  // counter buffer and per-group luma sums are read back; the frames stay on the GPU. A cut holds
  // the previous frame, a duplicate pair is served by copying it, both matching what VS vfg does
  // before it touches the engine.
  fg::SceneMeasure measure;
  if (g.measureAvailable) {
    std::string measureError;
    if (!measurePair(g, prevTex.Get(), curTex.Get(), measure, measureError)) {
      g.measureAvailable = false;
      FGLOG_I("vvfg", "scene measurement disabled: %s", measureError.c_str());
    } else {
      if (g.debug)
        std::fprintf(fglog::debug_stream(),
                     "[vvfg] pair=%lld hog=%.4f blockMax=%.5f mae=%.4f corr=%.4f white=%d\n",
                     static_cast<long long>(work.pair_index), measure.hog, measure.blockMax,
                     measure.mae, measure.corr, measure.whiteFlash ? 1 : 0);
      if (fg::sceneCutFromMeasure(measure, g.cutThreshold)) {
        result.status = VDLSSG_OK;
        // pk_ring requires frames_written == out_expected even on a cut; it then emits the source
        // frame alone instead of copying these (untouched) outputs.
        result.frames_written = count;
        result.scene_cut = 1;
        result.cut_diff = static_cast<float>(measure.hog);
        result.wall_ms = static_cast<float>(nowMs() - t0);
        result.evaluate_ms = result.wall_ms;
        if (g.debug)
          std::fprintf(fglog::debug_stream(),
                       "[vvfg] scene cut pair=%lld hog=%.4f mae=%.4f corr=%.4f %.2f ms\n",
                       static_cast<long long>(work.pair_index), measure.hog, measure.mae,
                       measure.corr, result.wall_ms);
        return;
      }
      if (g.dupThreshold > 0.0 && measure.blockMax < g.dupThreshold) {
        for (uint32_t i = 0; i < count; i++) {
          ComPtr<ID3D11Texture2D> dst = openShared(g, work.outs[i]);
          if (!dst) {
            fail(VDLSSG_E_FORMAT, "an out handle cannot be opened on the bridge device");
            return;
          }
          g.ctx->CopyResource(dst.Get(), prevTex.Get());
        }
        if (!waitIdle(g)) {
          fail(VDLSSG_E_DEVICE_REMOVED, "the duplicate copies did not complete");
          return;
        }
        result.status = VDLSSG_OK;
        result.frames_written = count;
        result.scene_cut = 0;
        result.cut_diff = static_cast<float>(measure.hog);
        result.wall_ms = static_cast<float>(nowMs() - t0);
        result.evaluate_ms = result.wall_ms;
        if (g.debug)
          std::fprintf(fglog::debug_stream(), "[vvfg] duplicate pair=%lld blockMax=%.5f %.2f ms\n",
                       static_cast<long long>(work.pair_index), measure.blockMax, result.wall_ms);
        return;
      }
    }
  }

  const double blitStart = nowMs();
  for (int i = 0; i < 2; i++) {
    ID3D11Texture2D* src = i == 0 ? prevTex.Get() : curTex.Get();
    if (!blit(g, src, g.rgb[i].Get(), true, error, viewsIn, viewsOut)) {
      fail(VDLSSG_E_ENGINE, error);
      return;
    }
  }
  if (!waitIdle(g)) {
    fail(VDLSSG_E_DEVICE_REMOVED, "the input blits did not complete");
    return;
  }
  blitInMs = nowMs() - blitStart;
  viewsIn.clear();
  viewsOut.clear();

  // 3. RGB textures -> the lane's linear source surfaces. The session's context must be current.
  CUcontext prevCtx = nullptr;
  const double copyInStart = nowMs();
  if (g.cu.ctxPushCurrent(g.session->cudaContext()) != 0) {
    fail(VDLSSG_E_ENGINE, "the session's CUDA context could not be bound");
    return;
  }
  bool ok = mapCopy(g, 0, g.session->deviceSrcSlot(0), true, error) &&
            mapCopy(g, 1, g.session->deviceSrcSlot(1), true, error);
  g.cu.ctxPopCurrent(&prevCtx);
  copyInMs = nowMs() - copyInStart;
  if (!ok) {
    fail(VDLSSG_E_ENGINE, error);
    return;
  }

  // 4. Interpolate; VfgSession drains its stream before returning.
  const double generateStart = nowMs();
  if (!g.session->generateDevice(count, error)) {
    ID3D11Device* removed = g.dev.Get();
    const bool lost = removed && FAILED(removed->GetDeviceRemovedReason());
    fail(lost ? VDLSSG_E_DEVICE_REMOVED : VDLSSG_E_ENGINE, error);
    return;
  }
  generateMs = nowMs() - generateStart;

  // 5. Linear outputs -> the bridge's RGB textures, then RGB -> the shared output textures.
  const double copyOutStart = nowMs();
  if (g.cu.ctxPushCurrent(g.session->cudaContext()) != 0) {
    fail(VDLSSG_E_ENGINE, "the session's CUDA context could not be bound");
    return;
  }
  for (uint32_t i = 0; i < count && ok; i++)
    ok = mapCopy(g, 2 + static_cast<int>(i), g.session->deviceDstSlot(static_cast<int>(i)), false, error);
  g.cu.ctxPopCurrent(&prevCtx);
  copyOutMs = nowMs() - copyOutStart;
  if (!ok) {
    fail(VDLSSG_E_ENGINE, error);
    return;
  }

  const double blitOutStart = nowMs();
  for (uint32_t i = 0; i < count; i++) {
    ComPtr<ID3D11Texture2D> dst = openShared(g, work.outs[i]);
    if (!dst) {
      fail(VDLSSG_E_FORMAT, "an out handle cannot be opened on the bridge device");
      return;
    }
    if (!blit(g, g.rgb[2 + i].Get(), dst.Get(), false, error, viewsIn, viewsOut)) {
      fail(VDLSSG_E_ENGINE, error);
      return;
    }
  }
  // The ABI promises the outputs are written when result() returns; this is that promise for the VP.
  if (!waitIdle(g)) {
    fail(VDLSSG_E_DEVICE_REMOVED, "the output blits did not complete");
    return;
  }
  blitOutMs = nowMs() - blitOutStart;
  viewsIn.clear();
  viewsOut.clear();

  result.status = VDLSSG_OK;
  result.frames_written = count;
  result.scene_cut = 0;
  result.cut_diff = static_cast<float>(measure.hog);
  result.wall_ms = static_cast<float>(nowMs() - t0);
  result.evaluate_ms = result.wall_ms;
  if (g.debug) {
    std::fprintf(fglog::debug_stream(),
                 "[vvfg] bridge pair=%lld multi=%u count=%u %.2f ms "
                 "(blit_in=%.1f copy_in=%.1f gen=%.1f copy_out=%.1f blit_out=%.1f)\n",
                 static_cast<long long>(work.pair_index), work.multi, count, result.wall_ms,
                 blitInMs, copyInMs, generateMs, copyOutMs, blitOutMs);
  }
}

void destroy(Gpu* gpu) { delete gpu; }

}  // namespace vfgb
