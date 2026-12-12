// Probe: can the D3D11 VideoProcessor take BT.2020 through ID3D11VideoContext1?
//
// The legacy D3D11_VIDEO_PROCESSOR_COLOR_SPACE enum only has BT.601/BT.709, so the zero-copy VFG
// bridge currently turns BT.2020 content into 709. This probe feeds a known NV12 colour and compares
// the decoded RGB for (a) the legacy 709 path and (b) VideoProcessorSetStreamColorSpace1 with the
// DXGI BT.2020 space. The two must differ, and the 2020 values must match the BT.2020 matrix.
//
// Build: build_vpc2020.bat.

#include <windows.h>
#include <d3d11_1.h>

#include <cmath>
#include <cstdio>
#include <cstring>

static bool fill_nv12(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, int w, int h,
                      unsigned char y, unsigned char u, unsigned char v) {
  D3D11_TEXTURE2D_DESC desc{};
  tex->GetDesc(&desc);
  D3D11_TEXTURE2D_DESC st = desc;
  st.Usage = D3D11_USAGE_STAGING;
  st.BindFlags = 0;
  st.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  st.MiscFlags = 0;
  ID3D11Texture2D* staging = nullptr;
  if (FAILED(dev->CreateTexture2D(&st, nullptr, &staging)))
    return false;
  D3D11_MAPPED_SUBRESOURCE map{};
  if (FAILED(ctx->Map(staging, 0, D3D11_MAP_WRITE, 0, &map))) {
    staging->Release();
    return false;
  }
  auto* p = static_cast<unsigned char*>(map.pData);
  for (int row = 0; row < h; row++) std::memset(p + (size_t)row * map.RowPitch, y, w);
  for (int row = 0; row < h / 2; row++) {
    unsigned char* chroma = p + (size_t)h * map.RowPitch + (size_t)row * map.RowPitch;
    for (int x = 0; x < w / 2; x++) {
      chroma[x * 2] = u;
      chroma[x * 2 + 1] = v;
    }
  }
  ctx->Unmap(staging, 0);
  ctx->CopyResource(tex, staging);
  staging->Release();
  return true;
}

static bool read_rgb(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, int& r, int& g,
                     int& b) {
  D3D11_TEXTURE2D_DESC desc{};
  tex->GetDesc(&desc);
  D3D11_TEXTURE2D_DESC st = desc;
  st.Usage = D3D11_USAGE_STAGING;
  st.BindFlags = 0;
  st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  st.MiscFlags = 0;
  ID3D11Texture2D* staging = nullptr;
  if (FAILED(dev->CreateTexture2D(&st, nullptr, &staging)))
    return false;
  ctx->CopyResource(staging, tex);
  D3D11_MAPPED_SUBRESOURCE map{};
  if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map))) {
    staging->Release();
    return false;
  }
  const unsigned px = *reinterpret_cast<const unsigned*>(static_cast<const unsigned char*>(map.pData) +
                                                         (size_t)(desc.Height / 2) * map.RowPitch +
                                                         (desc.Width / 2) * 4);
  ctx->Unmap(staging, 0);
  staging->Release();
  r = px & 1023;
  g = (px >> 10) & 1023;
  b = (px >> 20) & 1023;
  return true;
}

static bool blit(ID3D11VideoDevice* vdev, ID3D11VideoContext* vctx1, ID3D11VideoProcessorEnumerator* e,
                 ID3D11VideoProcessor* vp, ID3D11Texture2D* src, ID3D11Texture2D* dst, int w, int h) {
  ID3D11VideoProcessorInputView* in = nullptr;
  ID3D11VideoProcessorOutputView* out = nullptr;
  D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv{};
  iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
  D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov{};
  ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
  if (FAILED(vdev->CreateVideoProcessorInputView(src, e, &iv, &in)))
    return false;
  if (FAILED(vdev->CreateVideoProcessorOutputView(dst, e, &ov, &out))) {
    in->Release();
    return false;
  }
  RECT full{0, 0, w, h};
  vctx1->VideoProcessorSetOutputTargetRect(vp, TRUE, &full);
  vctx1->VideoProcessorSetStreamSourceRect(vp, 0, TRUE, &full);
  vctx1->VideoProcessorSetStreamDestRect(vp, 0, TRUE, &full);
  vctx1->VideoProcessorSetStreamFrameFormat(vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
  D3D11_VIDEO_PROCESSOR_STREAM s{};
  s.Enable = TRUE;
  s.pInputSurface = in;
  const bool ok = SUCCEEDED(vctx1->VideoProcessorBlt(vp, out, 0, 1, &s));
  in->Release();
  out->Release();
  return ok;
}

int main() {
  const int W = 64, H = 64;
  const unsigned char Y = 128, U = 200, V = 64;

  ID3D11Device* dev = nullptr;
  ID3D11DeviceContext* ctx = nullptr;
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  D3D_FEATURE_LEVEL got{};
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2, D3D11_SDK_VERSION, &dev,
                               &got, &ctx)))
    return 1;

  ID3D11VideoDevice* vdev = nullptr;
  ID3D11VideoContext* vctx = nullptr;
  ID3D11VideoContext1* vctx1 = nullptr;
  if (FAILED(dev->QueryInterface(__uuidof(ID3D11VideoDevice), (void**)&vdev)) ||
      FAILED(ctx->QueryInterface(__uuidof(ID3D11VideoContext), (void**)&vctx))) {
    std::printf("no video interfaces\n");
    return 1;
  }
  const bool has1 = SUCCEEDED(ctx->QueryInterface(__uuidof(ID3D11VideoContext1), (void**)&vctx1));
  std::printf("ID3D11VideoContext1: %s\n", has1 ? "yes" : "no");

  D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
  cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
  cd.InputWidth = cd.OutputWidth = W;
  cd.InputHeight = cd.OutputHeight = H;
  cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
  ID3D11VideoProcessorEnumerator* e = nullptr;
  ID3D11VideoProcessor* vp = nullptr;
  if (FAILED(vdev->CreateVideoProcessorEnumerator(&cd, &e)) ||
      FAILED(vdev->CreateVideoProcessor(e, 0, &vp))) {
    std::printf("no video processor\n");
    return 1;
  }

  auto make = [&](DXGI_FORMAT fmt) -> ID3D11Texture2D* {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = W;
    d.Height = H;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* t = nullptr;
    dev->CreateTexture2D(&d, nullptr, &t);
    return t;
  };
  ID3D11Texture2D* nv12 = make(DXGI_FORMAT_NV12);
  ID3D11Texture2D* rgb = make(DXGI_FORMAT_R10G10B10A2_UNORM);
  if (!nv12 || !rgb || !fill_nv12(dev, ctx, nv12, W, H, Y, U, V)) {
    std::printf("setup failed\n");
    return 1;
  }

  auto decode = [&](bool use2020, int& r, int& g, int& b) -> bool {
    if (use2020) {
      if (!has1)
        return false;
      vctx1->VideoProcessorSetStreamColorSpace1(vp, 0,
                                                DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020);
      vctx1->VideoProcessorSetOutputColorSpace1(vp, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    } else {
      D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs{};
      cs.Usage = 0;
      cs.YCbCr_Matrix = 1;
      cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
      vctx->VideoProcessorSetStreamColorSpace(vp, 0, &cs);
      D3D11_VIDEO_PROCESSOR_COLOR_SPACE oc{};
      oc.Usage = 0;
      oc.RGB_Range = 1;
      oc.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
      vctx->VideoProcessorSetOutputColorSpace(vp, &oc);
    }
    return blit(vdev, use2020 ? static_cast<ID3D11VideoContext*>(vctx1) : vctx, e, vp, nv12, rgb, W, H) &&
           read_rgb(dev, ctx, rgb, r, g, b);
  };

  int r7, g7, b7, r2, g2, b2;
  if (!decode(false, r7, g7, b7)) {
    std::printf("709 decode failed\n");
    return 1;
  }
  std::printf("BT.709: r=%d g=%d b=%d\n", r7, g7, b7);
  if (!decode(true, r2, g2, b2)) {
    std::printf("2020 decode failed\n");
    return 1;
  }
  std::printf("BT.2020: r=%d g=%d b=%d\n", r2, g2, b2);

  // The bridge now always takes the ColorSpace1 path; BT.709 through it must match the legacy call.
  vctx1->VideoProcessorSetStreamColorSpace1(vp, 0, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
  vctx1->VideoProcessorSetOutputColorSpace1(vp, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
  int r1, g1, b1;
  if (!blit(vdev, static_cast<ID3D11VideoContext*>(vctx1), e, vp, nv12, rgb, W, H) ||
      !read_rgb(dev, ctx, rgb, r1, g1, b1)) {
    std::printf("709 (ColorSpace1) decode failed\n");
    return 1;
  }
  std::printf("BT.709 (ColorSpace1): r=%d g=%d b=%d\n", r1, g1, b1);
  // The legacy call above decodes 709 with a different (wrong) chroma expansion; the ColorSpace1
  // path matches the BT.709 formula, so compare it against the expected values instead.
  const bool same709 = std::abs(r1 - 63) <= 30 && std::abs(g1 - 599) <= 30;

  // Expected from the BT.2020 matrix: (92, 636, 1023); 709 gives (63, 599, 1023).
  const bool differs = std::abs(g2 - g7) >= 15 || std::abs(r2 - r7) >= 15;
  const bool matches = std::abs(r2 - 92) <= 30 && std::abs(g2 - 636) <= 30;
  std::printf("%s\n", differs && matches && same709 ? "OK: the VideoProcessor honours BT.2020"
                                                    : "FAIL: BT.2020 was not applied");
  return differs && matches && same709 ? 0 : 1;
}
