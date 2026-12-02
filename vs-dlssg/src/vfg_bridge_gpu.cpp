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

#include "vfg_bridge.h"

#include "vfg_session.h"

#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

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
// PK_MAX_OUT = 5 (multi <= 6), plus the two source textures.
constexpr int kOutMax = 5;
constexpr int kTexMax = 2 + kOutMax;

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
  ComPtr<ID3D11VideoProcessorEnumerator> vpEnum;
  ComPtr<ID3D11VideoProcessor> vp;
  ComPtr<ID3D11Query> idle;
  vfg::VfgSession* session = nullptr;
  vdlssg_bridge_format in{};
  vdlssg_bridge_format out{};
  int width = 0;
  int height = 0;
  DXGI_FORMAT rgbFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
  ComPtr<ID3D11Texture2D> rgb[kTexMax];  // 0/1 sources, 2..6 outputs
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
  // BT.601 (5/6) is 0, BT.709 (1/7) is 1; the VP has no BT.2020 matrix, 2020 also takes 709 here.
  cs.YCbCr_Matrix = (f.matrix == 5 || f.matrix == 6) ? 0u : 1u;
  cs.Nominal_Range = f.full_range ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255
                                  : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
  return cs;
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
  const D3D11_VIDEO_PROCESSOR_COLOR_SPACE streamSpace = srcIsYuv ? yuvSpace(g.in) : rgbSpace();
  g.vctx->VideoProcessorSetStreamColorSpace(g.vp.Get(), 0, &streamSpace);
  const D3D11_VIDEO_PROCESSOR_COLOR_SPACE outSpace = srcIsYuv ? rgbSpace() : yuvSpace(g.out);
  g.vctx->VideoProcessorSetOutputColorSpace(g.vp.Get(), &outSpace);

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
  int rc = g.cu.graphicsMap(1, &g.registered[slot], static_cast<CUstream>(g.session->cudaStream()));
  if (rc == 0)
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
    rc = g.cu.memcpy2DAsync(&m, static_cast<CUstream>(g.session->cudaStream()));
  }
  if (rc == 0)
    rc = g.cu.streamSynchronize(static_cast<CUstream>(g.session->cudaStream()));
  if (rc != 0) {
    char buf[192];
    std::snprintf(buf, sizeof buf, "CUDA %s copy failed: %d (%s)", toLinear ? "texture->linear" : "linear->texture",
                  rc, g.cu.err(rc));
    error = buf;
  }
  g.cu.graphicsUnmap(1, &g.registered[slot], static_cast<CUstream>(g.session->cudaStream()));
  return rc == 0;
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

void* device(Gpu* gpu) { return gpu ? gpu->dev.Get() : nullptr; }

bool attach(Gpu* gpu, vfg::VfgSession* session, std::string& error) {
  Gpu& g = *gpu;
  if (!session) {
    error = "no session";
    return false;
  }
  g.session = session;
  g.debug = std::getenv("PLAYKIT_DEBUG") != nullptr &&
            (std::strtoul(std::getenv("PLAYKIT_DEBUG"), nullptr, 0) & 0x40u) != 0;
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
  g.in = in;
  g.out = out;
  return true;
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
  for (int i = 0; i < 2; i++) {
    ComPtr<ID3D11Texture2D> src = openShared(g, i == 0 ? work.prev : work.cur);
    if (!src) {
      fail(VDLSSG_E_FORMAT, "an input handle cannot be opened on the bridge device");
      return;
    }
    if (!blit(g, src.Get(), g.rgb[i].Get(), true, error, viewsIn, viewsOut)) {
      fail(VDLSSG_E_ENGINE, error);
      return;
    }
  }
  if (!waitIdle(g)) {
    fail(VDLSSG_E_DEVICE_REMOVED, "the input blits did not complete");
    return;
  }
  viewsIn.clear();
  viewsOut.clear();

  // 3. RGB textures -> the lane's linear source surfaces. The session's context must be current.
  CUcontext prevCtx = nullptr;
  if (g.cu.ctxPushCurrent(g.session->cudaContext()) != 0) {
    fail(VDLSSG_E_ENGINE, "the session's CUDA context could not be bound");
    return;
  }
  bool ok = mapCopy(g, 0, g.session->deviceSrcSlot(0), true, error) &&
            mapCopy(g, 1, g.session->deviceSrcSlot(1), true, error);
  g.cu.ctxPopCurrent(&prevCtx);
  if (!ok) {
    fail(VDLSSG_E_ENGINE, error);
    return;
  }

  // 4. Interpolate; VfgSession drains its stream before returning.
  if (!g.session->generateDevice(count, error)) {
    ID3D11Device* removed = g.dev.Get();
    const bool lost = removed && FAILED(removed->GetDeviceRemovedReason());
    fail(lost ? VDLSSG_E_DEVICE_REMOVED : VDLSSG_E_ENGINE, error);
    return;
  }

  // 5. Linear outputs -> the bridge's RGB textures, then RGB -> the shared output textures.
  if (g.cu.ctxPushCurrent(g.session->cudaContext()) != 0) {
    fail(VDLSSG_E_ENGINE, "the session's CUDA context could not be bound");
    return;
  }
  for (uint32_t i = 0; i < count && ok; i++)
    ok = mapCopy(g, 2 + static_cast<int>(i), g.session->deviceDstSlot(static_cast<int>(i)), false, error);
  g.cu.ctxPopCurrent(&prevCtx);
  if (!ok) {
    fail(VDLSSG_E_ENGINE, error);
    return;
  }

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
  viewsIn.clear();
  viewsOut.clear();

  result.status = VDLSSG_OK;
  result.frames_written = count;
  result.scene_cut = 0;  // v1 does not compute a shot-change score
  result.cut_diff = 0.0f;
  result.wall_ms = static_cast<float>(nowMs() - t0);
  result.evaluate_ms = result.wall_ms;
  if (g.debug) {
    std::fprintf(stderr, "[vvfg] bridge pair=%lld multi=%u count=%u %.2f ms\n",
                 static_cast<long long>(work.pair_index), work.multi, count, result.wall_ms);
  }
}

void destroy(Gpu* gpu) { delete gpu; }

}  // namespace vfgb
