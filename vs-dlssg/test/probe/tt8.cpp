// tt8: the plugin's frame generator, upscaling through the SR session on the same path the filter
// takes (stageUpscale -> srSession->upload -> upscale -> handOff), without VapourSynth.
//
// tt7 (--no-fg) proves SrSession evaluates on its own. The filter still crashes, and the crash lands
// inside the plugin's host-side loops rather than in NGX, so this probe reproduces the hand-off in
// the same build and lets the debugger name the function.
//
//   tt8.exe           FG session at 640x360 with sr=1280x720, sr_order 0, one pair upscaled
//   tt8.exe --no-sr   the same pass without super resolution (control)
#include <Windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "fg_types.h"
#include "ngx_session.h"

namespace {

fg::ColorFormat rgbSFloat() {
  fg::ColorFormat fmt;
  fmt.space = fg::ColorSpace::Rgb;
  fmt.bits = 32;
  fmt.subW = 1;
  fmt.subH = 1;
  return fmt;
}

// One RGBS frame of `w`x`h` float pixels: three planar float planes of w*h floats each, which is
// what the filter hands the session (RGBS float32 has one full-size plane per channel, 4 bytes per
// sample).
std::vector<uint8_t> makePlane(uint32_t w, uint32_t h, int seed) {
  std::vector<uint8_t> plane(size_t(w) * h * 4 * 3);
  float* base = reinterpret_cast<float*>(plane.data());
  for (size_t i = 0; i < size_t(w) * h; ++i) {
    base[i] = float((i + size_t(seed) * 7) % 97) / 97.0f;
    base[size_t(w) * h + i] = float((i + size_t(seed) * 13) % 89) / 89.0f;
    base[size_t(w) * h * 2 + i] = float((i + size_t(seed) * 29) % 83) / 83.0f;
  }
  return plane;
}

fg::PlaneView viewOf(std::vector<uint8_t>& plane, uint32_t w, uint32_t h) {
  fg::PlaneView v;
  const size_t bytes = size_t(w) * h * 4;
  v.data[0] = plane.data();
  v.data[1] = plane.data() + bytes;
  v.data[2] = plane.data() + bytes * 2;
  v.stride[0] = v.stride[1] = v.stride[2] = std::ptrdiff_t(w) * 4;
  return v;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  const bool withSr = !(argc > 1 && std::wcscmp(argv[1], L"--no-sr") == 0);
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  const uint32_t inW = 640, inH = 360, outW = 1280, outH = 720;
  const std::wstring pack = L"E:\\code\\dlssg-vfi\\vs-dlssg\\bin\\dlss45";
  const fg::ColorFormat fmt = rgbSFloat();
  std::string error;

  fg::Config config;
  config.width = inW;
  config.height = inH;
  config.format = fmt;
  config.proxyDir = pack;
  config.log = true;
  if (withSr) {
    // Exactly what fg_create does for sr_order 0: `sr` is the target, the engine runs at the target,
    // and the planes handed in stay at the clip size -- which srSrcWidth records.
    config.srWidth = outW;
    config.srHeight = outH;
    config.srSrcWidth = inW;
    config.srSrcHeight = inH;
    config.srOrder = 0;
    config.camera = 0;
    config.width = outW;
    config.height = outH;
  }
  vdlssg::NgxSession* gen = vdlssg::NgxSession::acquire(config, error);
  std::printf("frame generator %s (%s)\n", gen ? "up" : "failed", error.c_str());
  if (!gen) return 1;

  std::vector<uint8_t> prevPlane = makePlane(inW, inH, 0);
  std::vector<uint8_t> curPlane = makePlane(inW, inH, 1);
  const fg::PlaneView prev = viewOf(prevPlane, inW, inH);
  const fg::PlaneView cur = viewOf(curPlane, inW, inH);

  // The output frame is the session's size: with sr_order 0 the engine runs at the SR target.
  const uint32_t ofW = withSr ? outW : inW;
  const uint32_t ofH = withSr ? outH : inH;
  std::vector<uint8_t> outPlane(size_t(ofW) * ofH * 4);
  fg::PlaneSink sink;
  sink.data[0] = sink.data[1] = sink.data[2] = outPlane.data();
  sink.stride[0] = sink.stride[1] = sink.stride[2] = std::ptrdiff_t(ofW) * 4;

  fg::GenerateResult result;
  if (!gen->generate(prev, cur, nullptr, nullptr, 7, 0, 1, 1, fmt, sink, result, error)) {
    std::printf("pass failed: %s\n", error.c_str());
    return 2;
  }
  std::printf("pass ok: sr=%.2f ms wall=%.2f ms gpu=%.2f ms\n", result.srMs, result.wallMs,
              result.gpuMs);
  vdlssg::NgxSession::release(gen, false);
  std::printf("released\n");
  return 0;
}
