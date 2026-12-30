// vfgbridge.cpp - drives the ABI 4 exports of vvfg.dll without mpv.
//
// Creates its own D3D11 device, two shared NV12 inputs and one shared NV12 output per pair (the same
// shape vf_playkit uses), submits pairs through the bridge and checks the in-between lands between the
// two sources. Usage:
//   vfgbridge.exe [dll] [proxy_dir] [width] [height] [pairs]
// Defaults: ..\..\bin\vvfg.dll, ..\..\..\dev\mpv\vs-plugins\vfg, 640x360, 20 pairs.

#include "../../src/common/pk_abi.h"

#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <type_traits>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

struct Api {
  HMODULE lib = nullptr;
  int (*query)(uint32_t, vdlssg_bridge_caps*, uint32_t) = nullptr;
  void* (*open)(const vdlssg_bridge_desc*, vdlssg_bridge_caps*, char*, uint32_t) = nullptr;
  int (*configure)(void*, const vdlssg_bridge_format*, const vdlssg_bridge_format*, char*,
                   uint32_t) = nullptr;
  int (*submit)(void*, const vdlssg_bridge_input*, uint64_t*, char*, uint32_t) = nullptr;
  int (*poll)(void*, uint64_t) = nullptr;
  int (*wait)(void*, uint64_t, uint32_t, char*, uint32_t) = nullptr;
  int (*result)(void*, uint64_t, vdlssg_bridge_result*) = nullptr;
  int (*cancel)(void*, uint64_t) = nullptr;
  int (*reset)(void*, char*, uint32_t) = nullptr;
  int (*stream)(void*, uint64_t*) = nullptr;
  const char* (*last_error)(void*) = nullptr;
  void (*close)(void*) = nullptr;

  bool load(const wchar_t* path) {
    lib = LoadLibraryW(path);
    if (!lib) {
      std::wprintf(L"cannot load %s (error %lu)\n", path, GetLastError());
      return false;
    }
    const auto get = [&](auto& fn, const char* name) {
      fn = reinterpret_cast<std::decay_t<decltype(fn)>>(GetProcAddress(lib, name));
      if (!fn) std::printf("missing export %s\n", name);
      return fn != nullptr;
    };
    bool ok = true;
    ok &= get(query, "vdlssg_bridge_query");
    ok &= get(open, "vdlssg_bridge_open");
    ok &= get(configure, "vdlssg_bridge_configure");
    ok &= get(submit, "vdlssg_bridge_submit");
    ok &= get(poll, "vdlssg_bridge_poll");
    ok &= get(wait, "vdlssg_bridge_wait");
    ok &= get(result, "vdlssg_bridge_result");
    ok &= get(cancel, "vdlssg_bridge_cancel");
    ok &= get(reset, "vdlssg_bridge_reset");
    ok &= get(stream, "vdlssg_bridge_stream");
    ok &= get(last_error, "vdlssg_bridge_last_error");
    ok &= get(close, "vdlssg_bridge_close");
    return ok;
  }
};

struct Frame {
  ComPtr<ID3D11Texture2D> tex;
  HANDLE handle = nullptr;
};

bool makeNv12(ID3D11Device* dev, int w, int h, bool shared, Frame& out) {
  D3D11_TEXTURE2D_DESC td{};
  td.Width = static_cast<UINT>(w);
  td.Height = static_cast<UINT>(h);
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_NV12;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  if (shared) {
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  }
  if (FAILED(dev->CreateTexture2D(&td, nullptr, &out.tex))) {
    std::printf("CreateTexture2D failed\n");
    return false;
  }
  if (shared) {
    ComPtr<IDXGIResource1> res;
    if (FAILED(out.tex.As(&res)) ||
        FAILED(res->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &out.handle))) {
      std::printf("CreateSharedHandle failed\n");
      return false;
    }
  }
  return true;
}

bool fillNv12(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* dst, int w, int h,
              int luma, int pattern = 0) {
  D3D11_TEXTURE2D_DESC sd{};
  dst->GetDesc(&sd);
  sd.Usage = D3D11_USAGE_STAGING;
  sd.BindFlags = 0;
  sd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  sd.MiscFlags = 0;
  ComPtr<ID3D11Texture2D> staging;
  if (FAILED(dev->CreateTexture2D(&sd, nullptr, &staging))) {
    std::printf("staging create failed\n");
    return false;
  }
  D3D11_MAPPED_SUBRESOURCE map{};
  if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_WRITE, 0, &map))) {
    std::printf("staging map failed\n");
    return false;
  }
  for (int y = 0; y < h; y++) {
    auto* row = static_cast<unsigned char*>(map.pData) + static_cast<size_t>(y) * map.RowPitch;
    for (int x = 0; x < w; x++) {
      int v = luma;
      if (pattern == 1)  // vertical stripes: strong gradients along x
        v = ((x / 8) & 1) ? 200 : 40;
      else if (pattern == 2)  // horizontal stripes: strong gradients along y
        v = ((y / 8) & 1) ? 200 : 40;
      row[x] = static_cast<unsigned char>(v > 255 ? 255 : v);
    }
  }
  for (int y = h; y < h + h / 2; y++) {
    auto* row = static_cast<unsigned char*>(map.pData) + static_cast<size_t>(y) * map.RowPitch;
    for (int x = 0; x < w; x++) row[x] = 128;
  }
  ctx->Unmap(staging.Get(), 0);
  ctx->CopyResource(dst, staging.Get());
  return true;
}

// Average luma of the Y plane, read through a staging texture.
bool averageLuma(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* src, int w, int h,
                 double& avg) {
  D3D11_TEXTURE2D_DESC sd{};
  src->GetDesc(&sd);
  sd.Usage = D3D11_USAGE_STAGING;
  sd.BindFlags = 0;
  sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  sd.MiscFlags = 0;
  ComPtr<ID3D11Texture2D> staging;
  if (FAILED(dev->CreateTexture2D(&sd, nullptr, &staging)))
    return false;
  ctx->CopyResource(staging.Get(), src);
  D3D11_MAPPED_SUBRESOURCE map{};
  if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map)))
    return false;
  double sum = 0;
  for (int y = 0; y < h; y++) {
    const auto* row = static_cast<const unsigned char*>(map.pData) + static_cast<size_t>(y) * map.RowPitch;
    for (int x = 0; x < w; x++) sum += row[x];
  }
  ctx->Unmap(staging.Get(), 0);
  avg = sum / (static_cast<double>(w) * h);
  return true;
}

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

vdlssg_bridge_format nv12Format(int w, int h) {
  vdlssg_bridge_format f{};
  f.struct_size = sizeof(f);
  f.width = static_cast<uint32_t>(w);
  f.height = static_cast<uint32_t>(h);
  f.dxgi_format = 103;  // NV12
  f.bits = 8;
  f.sub_w = 2;
  f.sub_h = 2;
  f.full_range = 0;
  f.matrix = 1;  // BT.709, what the probe's gradients assume
  return f;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  const wchar_t* dll = argc > 1 ? argv[1] : L"..\\..\\bin\\vvfg.dll";
  const wchar_t* proxy = argc > 2 ? argv[2] : L"..\\..\\..\\dev\\mpv\\vs-plugins\\vfg";
  const int w = argc > 3 ? _wtoi(argv[3]) : 640;
  const int h = argc > 4 ? _wtoi(argv[4]) : 360;
  const int pairs = argc > 5 ? _wtoi(argv[5]) : 20;
  const int prevY = argc > 6 ? _wtoi(argv[6]) : 64;
  const int curY = argc > 7 ? _wtoi(argv[7]) : 192;
  const int multi = argc > 8 ? _wtoi(argv[8]) : 2;
  const int pattern = argc > 9 ? _wtoi(argv[9]) : 0;
  // pattern 1: perpendicular stripes (HOG cut); 3: uniform luma change (corr/mae fallback cut);
  // 4: uniform white flash (must not be read as a cut).
  const bool cutPattern = pattern == 1 || pattern == 3;
  const bool whiteFlashPattern = pattern == 4;
  const int prevFillPattern = pattern == 1 ? 1 : 0;
  const int curFillPattern = pattern == 1 ? 2 : 0;

  Api api;
  if (!api.load(dll))
    return 1;

  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  D3D_FEATURE_LEVEL got{};
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2, D3D11_SDK_VERSION,
                               &dev, &got, &ctx))) {
    std::printf("D3D11CreateDevice failed\n");
    return 1;
  }
  ComPtr<ID3D11Device5> dev5;
  ComPtr<ID3D11DeviceContext4> ctx4;
  if (FAILED(dev.As(&dev5)) || FAILED(ctx.As(&ctx4))) {
    std::printf("no D3D11.4 interfaces\n");
    return 1;
  }
  ComPtr<IDXGIDevice> dxgiDev;
  ComPtr<IDXGIAdapter> adapter;
  DXGI_ADAPTER_DESC ad{};
  dev.As(&dxgiDev);
  dxgiDev->GetAdapter(&adapter);
  adapter->GetDesc(&ad);

  vdlssg_bridge_caps caps{};
  caps.struct_size = sizeof(caps);
  int rc = api.query(VDLSSG_BRIDGE_ABI, &caps, sizeof(caps));
  if (rc != VDLSSG_OK) {
    std::printf("query failed: %d\n", rc);
    return 1;
  }
  std::printf("caps: abi=%u engine=%u max_multi=%u outstanding=%u fmts=0x%x flags=0x%x\n",
              caps.abi, caps.engine, caps.max_multi, caps.max_outstanding, caps.out_format_mask,
              caps.flags);
  if (caps.engine != VDLSSG_ENGINE_VFG || (caps.flags & VDLSSG_CAP_FENCE) == 0) {
    std::printf("unexpected caps\n");
    return 1;
  }

  const vdlssg_bridge_format fmt = nv12Format(w, h);
  vdlssg_bridge_desc desc{};
  desc.struct_size = sizeof(desc);
  desc.abi = VDLSSG_BRIDGE_ABI;
  desc.proxy_dir = proxy;
  desc.luid_low = ad.AdapterLuid.LowPart;
  desc.luid_high = static_cast<uint32_t>(ad.AdapterLuid.HighPart);
  desc.adapter_index = 0xFFFFFFFFu;
  desc.in = fmt;
  desc.out = fmt;
  desc.max_multi = static_cast<uint32_t>(multi);
  // ABI 5 settings: the scene/duplicate probes rely on the same VS defaults as the filter.
  desc.scene_threshold = 0.12f;
  desc.duplicate_threshold = 0.005f;
  desc.mode = 1;

  char error[512] = {};
  const double tOpen = nowMs();
  void* bridge = api.open(&desc, &caps, error, sizeof(error));
  if (!bridge) {
    std::printf("open failed: %s\n", error);
    return 1;
  }
  std::printf("open: %.0f ms\n", nowMs() - tOpen);
  if (api.configure(bridge, &fmt, &fmt, error, sizeof(error)) != VDLSSG_OK) {
    std::printf("configure failed: %s\n", error);
    return 1;
  }

  ComPtr<ID3D11Fence> fence;
  HANDLE fenceHandle = nullptr;
  if (FAILED(dev5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence))) ||
      FAILED(fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fenceHandle))) {
    std::printf("shared fence creation failed\n");
    return 1;
  }

  Frame prev, cur;
  std::vector<Frame> outs(static_cast<size_t>(multi - 1));
  if (!makeNv12(dev.Get(), w, h, true, prev) || !makeNv12(dev.Get(), w, h, true, cur)) {
    std::printf("shared textures failed\n");
    return 1;
  }
  for (Frame& f : outs) {
    if (!makeNv12(dev.Get(), w, h, true, f)) {
      std::printf("shared output textures failed\n");
      return 1;
    }
  }

  uint64_t fenceValue = 0;
  uint64_t ticket = 0;
  double total = 0;
  int checked = 0;
  for (int i = 0; i < pairs; i++) {
    if (!fillNv12(dev.Get(), ctx.Get(), prev.tex.Get(), w, h, prevY, prevFillPattern) ||
        !fillNv12(dev.Get(), ctx.Get(), cur.tex.Get(), w, h, curY, curFillPattern)) {
      std::printf("fill failed\n");
      return 1;
    }
    // Order the bridge's reads behind the uploads, exactly as vf_playkit does after its copies.
    ctx4->Signal(fence.Get(), ++fenceValue);

    vdlssg_bridge_input in{};
    in.prev_handle = prev.handle;
    in.cur_handle = cur.handle;
    std::vector<void*> handles;
    for (Frame& f : outs) handles.push_back(f.handle);
    in.out_handles = handles.data();
    in.out_count = static_cast<uint32_t>(outs.size());
    in.multi = static_cast<uint32_t>(multi);
    in.pair_index = i;
    in.stream_id = 1;
    in.flags = VDLSSG_IN_FENCE;
    in.fence_handle = fenceHandle;
    in.fence_value = fenceValue;

    const double t0 = nowMs();
    rc = api.submit(bridge, &in, &ticket, error, sizeof(error));
    if (rc != VDLSSG_OK) {
      std::printf("submit failed: %d %s\n", rc, error);
      return 1;
    }
    rc = api.wait(bridge, ticket, 10000, error, sizeof(error));
    if (rc != VDLSSG_OK) {
      std::printf("wait failed: %d %s\n", rc, error);
      return 1;
    }
    vdlssg_bridge_result res{};
    res.struct_size = sizeof(res);
    rc = api.result(bridge, ticket, &res);
    if (rc != VDLSSG_OK) {
      std::printf("result failed: %d %s\n", rc, api.last_error(bridge));
      return 1;
    }
    const double ms = nowMs() - t0;
    if (i > 2)
      total += ms;

    double avg = 0;
    if (!averageLuma(dev.Get(), ctx.Get(), outs.front().tex.Get(), w, h, avg)) {
      std::printf("readback failed\n");
      return 1;
    }
    if (i < 3 || i == pairs - 1) {
      std::printf("pair %d: %.2f ms frames=%u", i, ms, res.frames_written);
      for (Frame& f : outs) {
        double luma = 0;
        if (!averageLuma(dev.Get(), ctx.Get(), f.tex.Get(), w, h, luma))
          return 1;
        std::printf(" %.1f", luma);
      }
      std::printf("  (prev %d, cur %d)\n", prevY, curY);
    }
    if (res.frames_written != outs.size()) {
      std::printf("FAIL: frames_written %u, expected %zu\n", res.frames_written, outs.size());
      return 2;
    }
    if (whiteFlashPattern) {
      if (res.scene_cut) {
        std::printf("FAIL: white flash was read as a scene cut at pair %d (diff %.3f)\n", i,
                    res.cut_diff);
        return 2;
      }
      checked++;
      continue;
    }
    if (cutPattern) {
      if (!res.scene_cut) {
        std::printf("FAIL: expected a scene cut, got diff %.3f\n", res.cut_diff);
        return 2;
      }
      if (i < 3 || i == pairs - 1)
        std::printf("pair %d: scene cut, diff %.3f, frames=%u\n", i, res.cut_diff,
                    res.frames_written);
      checked++;
      continue;
    }
    if (res.scene_cut) {
      std::printf("FAIL: unexpected scene cut at pair %d\n", i);
      return 2;
    }
    if (i > 0) {
      for (Frame& f : outs) {
        double luma = 0;
        if (!averageLuma(dev.Get(), ctx.Get(), f.tex.Get(), w, h, luma))
          return 1;
        if (luma < prevY - 30.0 || luma > curY + 30.0) {
          std::printf("FAIL: luma %.1f is outside the sources\n", luma);
          return 2;
        }
      }
      checked++;
    }
  }

  api.close(bridge);
  std::printf("OK: %d pairs checked, %.2f ms/pair average\n", checked,
              total / (pairs > 3 ? pairs - 3 : 1));
  return 0;
}
