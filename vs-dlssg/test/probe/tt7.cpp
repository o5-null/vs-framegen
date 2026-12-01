// tt7: the frame generator AND the plugin's own SrSession, in the plugin's own build, in one
// process -- no .lib, no second DLL.
//
// The plugin (vdlssg) fails every SR evaluate with
//   NGXCubinD3D12::Dispatch error: NvAPI_D3D12_LaunchCuKernelChain failed - nvapi status -1
//   EvaluateDlssSr failed (NGX 0xbad00002)
// srprobe and tt2-tt5 (copies of it) evaluate fine, in the plugin's own pack, on this machine. This
// probe puts the two sessions of the failing build side by side with nothing else in the process,
// which is the smallest thing that still has the plugin's shape:
//
//   tt7.exe --no-fg    SrSession alone
//   tt7.exe            frame generator (one pass), then SrSession
#include <Windows.h>

#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "fg_types.h"
#include "ngx_session.h"
#include "sr_session.h"

namespace {

fg::ColorFormat rgbSFloat() {
  fg::ColorFormat fmt;
  fmt.space = fg::ColorSpace::Rgb;
  fmt.bits = 32;
  fmt.subW = 1;
  fmt.subH = 1;
  return fmt;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  const bool withFg = !(argc > 1 && std::wcscmp(argv[1], L"--no-fg") == 0);
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  const uint32_t inW = 320, inH = 180, outW = 640, outH = 360;
  const std::wstring pack = L"E:\\code\\dlssg-vfi\\vs-dlssg\\bin\\dlss45";
  const fg::ColorFormat fmt = rgbSFloat();
  std::string error;
  // What the engine and the SR session share: the same shape a filter declares, so the SR session is
  // built at the target of the clip it serves.
  fg::Config srConfig;
  srConfig.width = inW;
  srConfig.height = inH;
  srConfig.format = fmt;
  srConfig.proxyDir = pack;
  srConfig.srWidth = outW;
  srConfig.srHeight = outH;
  srConfig.camera = 0;
  srConfig.log = true;

  // Keep the frame generator alive for the whole probe. It publishes its D3D12 device in init
  // (ngx_session.cpp:1723), which the standalone SrSession borrows. Releasing it early drops the
  // shared resources and the NGX context out from under the SR session -> crash in acquire.
  // Do NOT set srWidth/srHeight on this config: NgxSession::init would then build its own SR
  // feature (ngx_session.cpp:1724), colliding with the independent SrSession below (NGX 0xbad00007).
  // The independent SrSession is the sole SR feature owner here, matching the sr_order 0 contract.
  vdlssg::NgxSession* gen = nullptr;
  if (withFg) {
    fg::Config config = srConfig;
    config.srWidth = 0;
    config.srHeight = 0;
    gen = vdlssg::NgxSession::acquire(config, error);
    std::printf("frame generator %s (%s)\n", gen ? "up" : "failed", error.c_str());
    if (!gen) return 1;
  }

  vdlssg::SrSession* sr = vdlssg::SrSession::acquire(srConfig, error);
  std::printf("sr session %s (%s)\n", sr ? "up" : "failed", error.c_str());
  if (!sr) {
    if (gen) vdlssg::NgxSession::release(gen, false);
    return 1;
  }

  std::vector<float> color(size_t(inW) * inH * 4);
  for (size_t i = 0; i < color.size(); ++i) color[i] = float((i / 4) % 53) / 53.0f;
  fg::PlaneView view;
  view.data[0] = view.data[1] = view.data[2] = reinterpret_cast<const uint8_t*>(color.data());
  view.stride[0] = view.stride[1] = view.stride[2] = std::ptrdiff_t(inW) * 4;
  fg::GenerateResult srResult;
  const uint64_t stream = sr->newStream();
  if (!sr->evaluate(view, nullptr, 0, 0, stream, true, fmt, srResult, error)) {
    std::printf("sr evaluate failed: %s\n", error.c_str());
    return 2;
  }
  std::printf("sr evaluate ok (%.1f ms)\n", srResult.evaluateMs);
  vdlssg::SrSession::release(sr);
  if (gen) vdlssg::NgxSession::release(gen, false);
  return 0;
}
