// Probe 2: D3D11 VideoProcessor as the YUV<->RGB stage of the zero-copy VFG bridge.
//
// The bridge cannot hand mpv's shared texture to CUDA (shared resources are rejected with
// CUDA_ERROR_INVALID_HANDLE), so the plan is:
//
//   mpv shared NV12/P010 --VP--> bridge-owned R10G10B10A2 (CUDA-registered)
//   bridge-owned R10G10B10A2 --VP--> bridge-owned NV12/P010 --CopyResource--> mpv shared output
//
// This probe answers: does the enumerator accept R10G10B10A2 in both directions, do views work on a
// texture opened from a shared NT handle, and is the color plausible (gray in -> gray out)?
//
// Build: build_vfgvp.bat.

#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>

#include <cstdio>
#include <cstring>
#include <vector>

#define HR_RUN(expr)                                                                    \
  do {                                                                                  \
    const HRESULT hr_ = (expr);                                                         \
    if (FAILED(hr_)) {                                                                  \
      std::printf("    %-48s FAILED hr=0x%08lx\n", #expr, (unsigned long)hr_);           \
      return false;                                                                     \
    }                                                                                   \
  } while (0)

struct Device {
  ID3D11Device* dev = nullptr;
  ID3D11DeviceContext* ctx = nullptr;
  IDXGIAdapter1* adapter = nullptr;
};

bool create_device(Device& d, IDXGIAdapter1* want) {
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  D3D_FEATURE_LEVEL got{};
  if (FAILED(D3D11CreateDevice(want, want ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2, D3D11_SDK_VERSION, &d.dev, &got,
                               &d.ctx)))
    return false;
  IDXGIDevice* dxgi_dev = nullptr;
  if (SUCCEEDED(d.dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi_dev))) {
    dxgi_dev->GetAdapter((IDXGIAdapter**)&d.adapter);
    dxgi_dev->Release();
  }
  return d.adapter != nullptr;
}

void destroy_device(Device& d) {
  if (d.adapter) d.adapter->Release();
  if (d.ctx) d.ctx->Release();
  if (d.dev) d.dev->Release();
  d = {};
}

struct SharedTex {
  ID3D11Texture2D* tex = nullptr;
  HANDLE handle = nullptr;
};

bool make_tex(Device& d, DXGI_FORMAT fmt, int w, int h, bool shared, SharedTex& out) {
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = w;
  desc.Height = h;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = fmt;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  desc.MiscFlags = shared ? (D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED) : 0;
  if (FAILED(d.dev->CreateTexture2D(&desc, nullptr, &out.tex)))
    return false;
  if (!shared)
    return true;
  IDXGIResource1* res = nullptr;
  if (FAILED(out.tex->QueryInterface(__uuidof(IDXGIResource1), (void**)&res)))
    return false;
  const HRESULT hr = res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                             nullptr, &out.handle);
  res->Release();
  return SUCCEEDED(hr);
}

ID3D11Texture2D* open_shared(Device& d, HANDLE handle) {
  ID3D11Device1* dev1 = nullptr;
  if (FAILED(d.dev->QueryInterface(__uuidof(ID3D11Device1), (void**)&dev1)))
    return nullptr;
  ID3D11Texture2D* tex = nullptr;
  dev1->OpenSharedResource1(handle, __uuidof(ID3D11Texture2D), (void**)&tex);
  dev1->Release();
  return tex;
}

// Fill NV12/P010 with flat luma and neutral chroma through a staging texture.
bool fill_yuv(Device& d, ID3D11Texture2D* tex, int w, int h, unsigned char yv, unsigned char uvv) {
  D3D11_TEXTURE2D_DESC desc{};
  tex->GetDesc(&desc);
  D3D11_TEXTURE2D_DESC st = desc;
  st.Usage = D3D11_USAGE_STAGING;
  st.BindFlags = 0;
  st.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  st.MiscFlags = 0;
  ID3D11Texture2D* staging = nullptr;
  if (FAILED(d.dev->CreateTexture2D(&st, nullptr, &staging)))
    return false;
  D3D11_MAPPED_SUBRESOURCE map{};
  if (FAILED(d.ctx->Map(staging, 0, D3D11_MAP_WRITE, 0, &map))) {
    staging->Release();
    return false;
  }
  unsigned char* p = (unsigned char*)map.pData;
  for (int y = 0; y < h; y++)
    std::memset(p + (size_t)y * map.RowPitch, yv, w);
  for (int y = 0; y < h / 2; y++)
    std::memset(p + (size_t)h * map.RowPitch + (size_t)y * map.RowPitch, uvv, w);
  d.ctx->Unmap(staging, 0);
  d.ctx->CopyResource(tex, staging);
  staging->Release();
  return true;
}

bool read_pixel_center(Device& d, ID3D11Texture2D* tex, unsigned& out) {
  D3D11_TEXTURE2D_DESC desc{};
  tex->GetDesc(&desc);
  D3D11_TEXTURE2D_DESC st = desc;
  st.Usage = D3D11_USAGE_STAGING;
  st.BindFlags = 0;
  st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  st.MiscFlags = 0;
  ID3D11Texture2D* staging = nullptr;
  if (FAILED(d.dev->CreateTexture2D(&st, nullptr, &staging)))
    return false;
  d.ctx->CopyResource(staging, tex);
  D3D11_MAPPED_SUBRESOURCE map{};
  if (FAILED(d.ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map))) {
    staging->Release();
    return false;
  }
  out = *(const unsigned*)((const unsigned char*)map.pData + (size_t)(desc.Height / 2) * map.RowPitch +
                           (desc.Width / 2) * 4);
  d.ctx->Unmap(staging, 0);
  staging->Release();
  return true;
}

bool read_y_center(Device& d, ID3D11Texture2D* tex, unsigned char& out) {
  D3D11_TEXTURE2D_DESC desc{};
  tex->GetDesc(&desc);
  D3D11_TEXTURE2D_DESC st = desc;
  st.Usage = D3D11_USAGE_STAGING;
  st.BindFlags = 0;
  st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  st.MiscFlags = 0;
  ID3D11Texture2D* staging = nullptr;
  if (FAILED(d.dev->CreateTexture2D(&st, nullptr, &staging)))
    return false;
  d.ctx->CopyResource(staging, tex);
  D3D11_MAPPED_SUBRESOURCE map{};
  if (FAILED(d.ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map))) {
    staging->Release();
    return false;
  }
  out = *((const unsigned char*)map.pData + (size_t)(desc.Height / 2) * map.RowPitch + desc.Width / 2);
  d.ctx->Unmap(staging, 0);
  staging->Release();
  return true;
}

struct Vp {
  ID3D11VideoDevice* vdev = nullptr;
  ID3D11VideoContext* vctx = nullptr;
  ID3D11VideoProcessorEnumerator* enumerator = nullptr;
  ID3D11VideoProcessor* proc = nullptr;
  ID3D11VideoProcessorInputView* in = nullptr;
  ID3D11VideoProcessorOutputView* out = nullptr;

  ~Vp() {
    if (in) in->Release();
    if (out) out->Release();
    if (proc) proc->Release();
    if (enumerator) enumerator->Release();
    if (vctx) vctx->Release();
    if (vdev) vdev->Release();
  }
};

bool vp_init(Device& d, int w, int h, Vp& vp) {
  HR_RUN(d.dev->QueryInterface(__uuidof(ID3D11VideoDevice), (void**)&vp.vdev));
  HR_RUN(d.ctx->QueryInterface(__uuidof(ID3D11VideoContext), (void**)&vp.vctx));
  D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
  cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
  cd.InputWidth = w;
  cd.InputHeight = h;
  cd.OutputWidth = w;
  cd.OutputHeight = h;
  cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
  HR_RUN(vp.vdev->CreateVideoProcessorEnumerator(&cd, &vp.enumerator));
  HR_RUN(vp.vdev->CreateVideoProcessor(vp.enumerator, 0, &vp.proc));
  return true;
}

bool vp_bind_in(Device& d, Vp& vp, ID3D11Texture2D* tex) {
  D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv{};
  iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
  HR_RUN(vp.vdev->CreateVideoProcessorInputView(tex, vp.enumerator, &iv, &vp.in));
  return true;
}

bool vp_bind_out(Device& d, Vp& vp, ID3D11Texture2D* tex) {
  D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov{};
  ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
  HR_RUN(vp.vdev->CreateVideoProcessorOutputView(tex, vp.enumerator, &ov, &vp.out));
  return true;
}

bool vp_blt(Device& d, Vp& vp, int w, int h) {
  RECT full{0, 0, w, h};
  vp.vctx->VideoProcessorSetOutputTargetRect(vp.proc, TRUE, &full);
  vp.vctx->VideoProcessorSetStreamFrameFormat(vp.proc, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
  D3D11_VIDEO_PROCESSOR_STREAM s{};
  s.Enable = TRUE;
  s.pInputSurface = vp.in;
  HR_RUN(vp.vctx->VideoProcessorBlt(vp.proc, vp.out, 0, 1, &s));
  return true;
}

void print_support(ID3D11VideoProcessorEnumerator* e, DXGI_FORMAT fmt, const char* name) {
  UINT flags = 0;
  const HRESULT hr = e->CheckVideoProcessorFormat(fmt, &flags);
  std::printf("    %-22s hr=0x%08lx in=%d out=%d\n", name, (unsigned long)hr,
              (flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) != 0,
              (flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) != 0);
}

bool run(bool shared_input, bool shared_output) {
  const int W = 1920, H = 1080;
  std::printf("  input=%s output=%s\n", shared_input ? "shared" : "own", shared_output ? "shared" : "own");
  Device mpv{}, bridge{};
  if (!create_device(mpv, nullptr) || !create_device(bridge, mpv.adapter)) {
    std::printf("    device creation failed\n");
    return false;
  }

  SharedTex nv12_mpv{}, rgb{}, yuv_out{};
  if (!make_tex(mpv, DXGI_FORMAT_NV12, W, H, shared_input, nv12_mpv) ||
      !make_tex(bridge, DXGI_FORMAT_R10G10B10A2_UNORM, W, H, false, rgb)) {
    std::printf("    texture creation failed\n");
    return false;
  }
  fill_yuv(mpv, nv12_mpv.tex, W, H, 126, 128);
  unsigned char filled_y = 0;
  read_y_center(mpv, nv12_mpv.tex, filled_y);
  std::printf("    filled NV12 center Y = %u\n", filled_y);

  ID3D11Texture2D* nv12_in = shared_input ? open_shared(bridge, nv12_mpv.handle) : nv12_mpv.tex;
  if (!nv12_in) {
    std::printf("    open shared input failed\n");
    return false;
  }

  Vp vp{};
  if (!vp_init(bridge, W, H, vp)) {
    std::printf("    video processor creation failed\n");
    return false;
  }
  print_support(vp.enumerator, DXGI_FORMAT_NV12, "NV12");
  print_support(vp.enumerator, DXGI_FORMAT_P010, "P010");
  print_support(vp.enumerator, DXGI_FORMAT_R10G10B10A2_UNORM, "R10G10B10A2");
  print_support(vp.enumerator, DXGI_FORMAT_B8G8R8A8_UNORM, "BGRA8");

  // ---- YUV -> RGB
  if (!vp_bind_in(bridge, vp, nv12_in) || !vp_bind_out(bridge, vp, rgb.tex)) {
    std::printf("    RGB output view failed\n");
    return false;
  }
  {
    RECT full{0, 0, W, H};
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};
    in_cs.Usage = 0;  // playback
    in_cs.YCbCr_Matrix = 1;  // BT.709
    in_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    vp.vctx->VideoProcessorSetStreamColorSpace(vp.proc, 0, &in_cs);
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs{};
    out_cs.Usage = 0;
    out_cs.RGB_Range = 1;  // full
    vp.vctx->VideoProcessorSetOutputColorSpace(vp.proc, &out_cs);
    vp.vctx->VideoProcessorSetStreamSourceRect(vp.proc, 0, TRUE, &full);
    vp.vctx->VideoProcessorSetStreamDestRect(vp.proc, 0, TRUE, &full);
  }
  if (!vp_blt(bridge, vp, W, H)) {
    std::printf("    YUV->RGB blt failed\n");
    return false;
  }
  unsigned px = 0;
  read_pixel_center(bridge, rgb.tex, px);
  std::printf("    YUV->RGB center px = 0x%08x (r=%u g=%u b=%u)\n", px, px & 1023, (px >> 10) & 1023,
              (px >> 20) & 1023);

  // ---- RGB -> YUV, then hand the result to the mpv device
  if (!make_tex(shared_output ? mpv : bridge, DXGI_FORMAT_NV12, W, H, shared_output, yuv_out)) {
    std::printf("    output YUV creation failed\n");
    return false;
  }
  vp.in->Release();
  vp.in = nullptr;
  vp.out->Release();
  vp.out = nullptr;
  if (!vp_bind_in(bridge, vp, rgb.tex)) {
    std::printf("    RGB input view failed\n");
    return false;
  }
  ID3D11Texture2D* yuv_out_tex = shared_output ? open_shared(bridge, yuv_out.handle) : yuv_out.tex;
  if (!yuv_out_tex) {
    std::printf("    open shared output failed\n");
    return false;
  }
  // Try the output view directly on the opened shared texture first; fall back to a bridge-owned
  // texture plus CopyResource.
  const HRESULT hr_view = [&] {
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov{};
    ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    return vp.vdev->CreateVideoProcessorOutputView(yuv_out_tex, vp.enumerator, &ov, &vp.out);
  }();
  if (FAILED(hr_view)) {
    std::printf("    output view on %s texture failed hr=0x%08lx; using CopyResource\n",
                shared_output ? "shared" : "own", (unsigned long)hr_view);
    SharedTex tmp{};
    if (!make_tex(bridge, DXGI_FORMAT_NV12, W, H, false, tmp))
      return false;
    if (!vp_bind_out(bridge, vp, tmp.tex)) {
      std::printf("    fallback output view failed\n");
      return false;
    }
    if (!vp_blt(bridge, vp, W, H)) {
      std::printf("    RGB->YUV blt failed\n");
      return false;
    }
    bridge.ctx->CopyResource(yuv_out_tex, tmp.tex);
  } else {
    if (!vp_blt(bridge, vp, W, H)) {
      std::printf("    RGB->YUV blt (direct) failed\n");
      return false;
    }
  }
  bridge.ctx->Flush();

  unsigned char yv = 0;
  Device& rd = shared_output ? mpv : bridge;
  ID3D11Texture2D* out_tex = shared_output ? yuv_out.tex : yuv_out_tex;
  read_y_center(rd, out_tex, yv);
  std::printf("    RGB->YUV center Y = %u (expected near 126 for neutral gray)\n", yv);

  destroy_device(mpv);
  destroy_device(bridge);
  return true;
}

int main() {
  std::printf("VideoProcessor round trip, R10G10B10A2 <-> NV12\n");
  int bad = 0;
  bad += run(true, false) ? 0 : 1;
  bad += run(true, true) ? 0 : 1;
  std::printf("\n%s\n", bad ? "some paths failed" : "all paths ok");
  return bad;
}
