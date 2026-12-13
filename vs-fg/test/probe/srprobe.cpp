// One-off probe: can the sm86 DLSS 4.5 pack serve DLSS super resolution (SR)?
//
// The pack ships the frame-generation snippet (dlssg_sm86\runtime\nvngx_dlssg.dll) and no
// nvngx_dlss.dll, so the question is whether NGX can still create a Feature_SuperSampling feature.
// This builds a real D3D12 device, installs the proxy version.dll the same way vdlssg does, then:
//   1. initialises NGX and prints SuperSampling.Available from the capability parameters;
//   2. creates a 1280x720 feature from a 640x360 input and prints the result;
//   3. if that worked, evaluates it once and prints how the output differs from a plain bilinear
//      upscale of the same input (a real SR result is sharper, so the two cannot match).
// Every step prints its NGX code, so a failure says where it stopped.
//
// Two input modes:
//   srprobe.exe inW inH outW outH [adapter]          synthetic chess pattern
//   srprobe.exe --seq <bin> inW inH outW outH [adapter]  frames from sr_input.py
// The second one feeds real video content, which is the only honest test: the pack's super
// resolution route pins a preset and runs NVIDIA's own kernels for LDR (tone-mapped) input, so
// one evaluate on real frames says whether that path produces an image.
//
// Build (from vs-fg\test\probe):
//   cl /nologo /std:c++17 /utf-8 /EHsc /O2 /MD srprobe.cpp ^
//      /I"E:\code\dlssg-vfi\ngxsdk\include" /link ^
//      /LIBPATH:"E:\code\dlssg-vfi\ngxsdk\lib\Windows_x86_64\x64" ^
//      nvsdk_ngx_d.lib d3d12.lib dxgi.lib d3dcompiler.lib
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <Windows.h>

#include <algorithm>
#include <cmath>

// windows.h defines min/max as macros; this probe wants std::min/std::max.
#ifdef min
#undef min
#endif
#ifdef max
#undef max
#endif
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "nvsdk_ngx.h"
#include "nvsdk_ngx_helpers.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr unsigned long long kProjectId = 102100511;
const wchar_t* kPack = L"E:\\code\\dlssg-vfi\\vs-fg\\bin\\dlss45";

void NVSDK_CONV logToStderr(const char* message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) {
  std::fprintf(stderr, "[ngx] %s\n", message);
}

const char* failName(unsigned code) {
  // NGX codes are 0xbad00000 | ordinal. Only the ones a first SR run can hit are named.
  switch (code & 0xFFFFF) {
    case 1: return "OutOfDate";
    case 2: return "OutOfMemory";
    case 3: return "Unsupported";
    case 4: return "MissingInput";
    case 5: return "UnableToInitializeFeature";
    case 6: return "InvalidArg";
    case 7: return "DecryptFailed";
    case 8: return "UnsupportedInputFormat";
    case 9: return "RWFlagMissing";
    case 11: return "UnableToInitializeFeature(11)";
    case 12: return "OutOfDate(12)";
    case 14: return "UnsupportedFormat";
    case 16: return "UnsupportedParameter";
    case 17: return "Denied";
    case 18: return "NotImplemented";
    default: return "?";
  }
}

bool failed(NVSDK_NGX_Result r) { return NVSDK_NGX_FAILED(r); }

// Self-contained half helpers: the probe must not drag in d3d12_ctx.h just for these two.
uint16_t f2h(float v) {
  uint32_t bits = 0;
  std::memcpy(&bits, &v, 4);
  const uint32_t sign = (bits >> 16) & 0x8000u;
  int32_t exp = int32_t((bits >> 23) & 0xFF) - 127 + 15;
  uint32_t mant = bits & 0x7FFFFFu;
  if (exp <= 0) return uint16_t(sign);          // underflow/zero: good enough for a probe
  if (exp >= 0x1F) return uint16_t(sign | 0x7C00u);  // inf/nan
  return uint16_t(sign | (uint32_t(exp) << 10) | (mant >> 13));
}

float h2f(uint16_t h) {
  const uint32_t sign = (h & 0x8000u) << 16;
  const uint32_t exp = (h >> 10) & 0x1Fu;
  const uint32_t mant = h & 0x3FFu;
  uint32_t bits;
  if (exp == 0) {
    bits = sign;  // subnormal/zero: the probe only uses 0.0 and 1.0
  } else if (exp == 0x1F) {
    bits = sign | 0x7F800000u | (mant << 13);
  } else {
    bits = sign | ((exp - 15 + 127) << 23) | (mant << 13);
  }
  float v = 0.0f;
  std::memcpy(&v, &bits, 4);
  return v;
}

std::string ngxText(const char* stage, NVSDK_NGX_Result r) {
  char buf[192];
  if (failed(r)) {
    std::snprintf(buf, sizeof(buf), "%s FAILED (0x%08x %s)", stage, unsigned(r), failName(unsigned(r)));
  } else {
    std::snprintf(buf, sizeof(buf), "%s OK", stage);
  }
  return buf;
}

// A tiny D3D12 host: one queue, one list, one fence. Only what an SR probe needs.
struct Host {
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  HANDLE event = nullptr;
  UINT64 fenceValue = 0;
  ComPtr<IDXGIAdapter1> adapter;
  // GPU-only timing: a pair of TIMESTAMP queries around the evaluate call, resolved to a
  // readback buffer so the measured interval is pure GPU time (no CPU submit wait).
  ComPtr<ID3D12QueryHeap> qheap;
  ComPtr<ID3D12Resource> tsReadback;
  UINT64 tsFreq = 0;

  bool init(int adapterIndex, std::string& error) {
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) {
      error = "CreateDXGIFactory2 failed";
      return false;
    }
    if (FAILED(factory->EnumAdapters1(UINT(adapterIndex), &adapter))) {
      error = "EnumAdapters1(" + std::to_string(adapterIndex) + ") failed";
      return false;
    }
    DXGI_ADAPTER_DESC1 desc{};
    adapter->GetDesc1(&desc);
    std::wprintf(L"[host] adapter %d: %s\n", adapterIndex, desc.Description);

    if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
      error = "D3D12CreateDevice failed";
      return false;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) {
      error = "CreateCommandQueue failed";
      return false;
    }
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                              IID_PPV_ARGS(&alloc)))) {
      error = "CreateCommandAllocator failed";
      return false;
    }
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, alloc.Get(), nullptr,
                                         IID_PPV_ARGS(&list)))) {
      error = "CreateCommandList failed";
      return false;
    }
    list->Close();
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
      error = "CreateFence failed";
      return false;
    }
    event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return true;
  }

  bool open() {
    if (FAILED(alloc->Reset())) return false;
    if (FAILED(list->Reset(alloc.Get(), nullptr))) return false;
    return true;
  }

  bool close(const char* what, std::string& error) {
    if (FAILED(list->Close())) {
      error = std::string(what) + ": Close failed";
      return false;
    }
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    const UINT64 v = ++fenceValue;
    if (FAILED(queue->Signal(fence.Get(), v))) {
      error = std::string(what) + ": Signal failed";
      return false;
    }
    if (fence->GetCompletedValue() < v) {
      if (FAILED(fence->SetEventOnCompletion(v, event))) {
        error = std::string(what) + ": SetEventOnCompletion failed";
        return false;
      }
      WaitForSingleObject(event, INFINITE);
    }
    return true;
  }

  bool initTimestamps(std::string& error) {
    D3D12_QUERY_HEAP_DESC qhd{};
    qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qhd.Count = 2;
    if (FAILED(device->CreateQueryHeap(&qhd, IID_PPV_ARGS(&qheap)))) {
      error = "CreateQueryHeap(timestamp) failed";
      return false;
    }
    if (FAILED(queue->GetTimestampFrequency(&tsFreq)) || tsFreq == 0) {
      error = "GetTimestampFrequency failed";
      return false;
    }
    D3D12_HEAP_PROPERTIES rb{};
    rb.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = sizeof(UINT64) * 2;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &d,
                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&tsReadback)))) {
      error = "CreateCommittedResource(timestamp readback) failed";
      return false;
    }
    return true;
  }

  // Reads the pair of timestamps resolved after an evaluate and returns its GPU time in ms.
  double lastEvaluateMs() {
    VOID* mapped = nullptr;
    D3D12_RANGE range{0, sizeof(UINT64) * 2};
    if (FAILED(tsReadback->Map(0, &range, &mapped))) return -1.0;
    const auto* ts = static_cast<const UINT64*>(mapped);
    const double ms = double(ts[1] - ts[0]) / double(tsFreq) * 1000.0;
    tsReadback->Unmap(0, nullptr);
    return ms;
  }
};

// Creates one committed texture in the given state with the given usage flags.
ComPtr<ID3D12Resource> makeTexture(ID3D12Device* device, UINT64 w, UINT64 h, DXGI_FORMAT format,
                                   D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initial) {
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = w;
  desc.Height = h;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.Format = format;
  desc.SampleDesc.Count = 1;
  desc.Flags = flags;
  ComPtr<ID3D12Resource> r;
  if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, initial, nullptr,
                                             IID_PPV_ARGS(&r)))) {
    return nullptr;
  }
  return r;
}

// Uploads a CPU image (RGBA float or UNORM) into a texture through an upload buffer.
bool uploadTexture(Host& host, ID3D12Resource* dst, const std::vector<uint8_t>& pixels, UINT pitch,
                   std::string& error) {
  const D3D12_RESOURCE_DESC desc = dst->GetDesc();
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
  UINT rows = 0;
  UINT64 rowSize = 0;
  UINT64 total = 0;
  host.device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &rows, &rowSize, &total);
  D3D12_HEAP_PROPERTIES up{};
  up.Type = D3D12_HEAP_TYPE_UPLOAD;
  D3D12_RESOURCE_DESC buf{};
  buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  buf.Width = total;
  buf.Height = 1;
  buf.DepthOrArraySize = 1;
  buf.MipLevels = 1;
  buf.SampleDesc.Count = 1;
  buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> upload;
  if (FAILED(host.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &buf,
                                                  D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                  IID_PPV_ARGS(&upload)))) {
    error = "upload buffer failed";
    return false;
  }
  void* mapped = nullptr;
  if (FAILED(upload->Map(0, nullptr, &mapped))) {
    error = "map upload failed";
    return false;
  }
  for (UINT y = 0; y < rows; ++y) {
    std::memcpy(static_cast<uint8_t*>(mapped) + fp.Offset + size_t(y) * fp.Footprint.RowPitch,
                pixels.data() + size_t(y) * pitch, std::min<size_t>(pitch, rowSize));
  }
  upload->Unmap(0, nullptr);

  if (!host.open()) {
    error = "open failed";
    return false;
  }
  D3D12_TEXTURE_COPY_LOCATION src{};
  src.pResource = upload.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  src.PlacedFootprint = fp;
  D3D12_TEXTURE_COPY_LOCATION d{};
  d.pResource = dst;
  d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  d.SubresourceIndex = 0;
  host.list->CopyTextureRegion(&d, 0, 0, 0, &src, nullptr);
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition.pResource = dst;
  b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
  // SRPROBE_SAMEASPROJ mimics the plugin: every upload is followed by a full-texture copy in the
  // same pass, which leaves the source at COPY_SOURCE instead of NON_PIXEL_SHADER_RESOURCE.
  b.Transition.StateAfter = std::getenv("SRPROBE_SAMEASPROJ")
                                ? D3D12_RESOURCE_STATE_COPY_SOURCE
                                : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  host.list->ResourceBarrier(1, &b);
  return host.close("upload", error);
}

}  // namespace

// Reads sr_input.py's SRSEQ001 file: N frames of colour/depth/motion at the render size.
struct Seq {
  std::vector<std::vector<uint8_t>> color, depth, motion;
  unsigned w = 0, h = 0;
};

bool readSeq(const char* path, Seq& seq, std::string& error) {
  FILE* f = std::fopen(path, "rb");
  if (!f) {
    error = std::string("cannot open ") + path;
    return false;
  }
  char magic[8]{};
  unsigned frames = 0, w = 0, h = 0, ow = 0, oh = 0;
  if (std::fread(magic, 1, 8, f) != 8 || std::memcmp(magic, "SRSEQ001", 8) != 0 ||
      std::fread(&frames, 4, 1, f) != 1 || std::fread(&w, 4, 1, f) != 1 ||
      std::fread(&h, 4, 1, f) != 1 || std::fread(&ow, 4, 1, f) != 1 ||
      std::fread(&oh, 4, 1, f) != 1) {
    error = "bad header";
    std::fclose(f);
    return false;
  }
  seq.w = w;
  seq.h = h;
  const size_t colorBytes = size_t(w) * h * 8, planeBytes = size_t(w) * h * 4;
  for (unsigned i = 0; i < frames; ++i) {
    unsigned bytes = 0;
    if (std::fread(&bytes, 4, 1, f) != 1 || bytes != colorBytes + planeBytes * 2) {
      error = "bad frame " + std::to_string(i);
      std::fclose(f);
      return false;
    }
    std::vector<uint8_t> c(colorBytes), d(planeBytes), m(planeBytes);
    if (std::fread(c.data(), 1, colorBytes, f) != colorBytes ||
        std::fread(d.data(), 1, planeBytes, f) != planeBytes ||
        std::fread(m.data(), 1, planeBytes, f) != planeBytes) {
      error = "short frame " + std::to_string(i);
      std::fclose(f);
      return false;
    }
    seq.color.push_back(std::move(c));
    seq.depth.push_back(std::move(d));
    seq.motion.push_back(std::move(m));
  }
  std::fclose(f);
  return true;
}

// Dumps the last SR frame as RGB float32, so the image can be looked at and not only measured.
void dumpFrame(const char* path, const uint8_t* base, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp,
               UINT outW, UINT outH) {
  FILE* f = std::fopen(path, "wb");
  if (!f) return;
  for (UINT y = 0; y < outH; ++y) {
    const auto* row = reinterpret_cast<const uint16_t*>(base + fp.Offset + size_t(y) * fp.Footprint.RowPitch);
    for (UINT x = 0; x < outW; ++x) {
      const float px[3] = {h2f(row[x * 4]), h2f(row[x * 4 + 1]), h2f(row[x * 4 + 2])};
      std::fwrite(px, sizeof(float), 3, f);
    }
  }
  std::fclose(f);
  std::printf("wrote %s (%ux%u RGB float32)\n", path, outW, outH);
  std::fflush(stdout);
  if (std::getenv("SRPROBE_CRASH_GUARD")) {
    // Bisect helper: the SR evaluator runs against the loaded DLLs (no chain-loading shim), so the
    // process may die on the runtime's own free. Hang here instead of exiting, to tell a crash
    // inside NGX from one in the probe's clean-up.
    std::FILE* f = std::fopen("crash_guard.txt", "wb");
    if (f) {
      std::fprintf(f, "reached the guard\n");
      std::fclose(f);
    }
    std::printf("crash guard: hanging instead of exiting\n");
    std::fflush(stdout);
    for (;;) Sleep(1000);
  }
}

int wmain(int argc, wchar_t** argv) {
  int adapterIndex = 0;
  unsigned inW = 640, inH = 360, outW = 1280, outH = 720;
  const wchar_t* seqPath = nullptr;
  int argBase = 1;
  if (argc > 2 && std::wcscmp(argv[1], L"--seq") == 0) {
    seqPath = argv[2];
    argBase = 3;
  }
  if (argc > argBase) inW = unsigned(_wtoi(argv[argBase]));
  if (argc > argBase + 1) inH = unsigned(_wtoi(argv[argBase + 1]));
  if (argc > argBase + 2) outW = unsigned(_wtoi(argv[argBase + 2]));
  if (argc > argBase + 3) outH = unsigned(_wtoi(argv[argBase + 3]));
  if (argc > argBase + 4) adapterIndex = _wtoi(argv[argBase + 4]);

  Seq seq;
  std::string error;
  if (seqPath) {
    char narrow[512]{};
    WideCharToMultiByte(CP_ACP, 0, seqPath, -1, narrow, sizeof(narrow), nullptr, nullptr);
    if (!readSeq(narrow, seq, error)) {
      std::printf("seq: %s\n", error.c_str());
      return 1;
    }
    inW = seq.w;
    inH = seq.h;
    std::printf("seq: %zu frames %ux%u\n", seq.color.size(), inW, inH);
  }
  std::printf("probe %ux%u -> %ux%u on adapter %d, pack %ls\n", inW, inH, outW, outH, adapterIndex,
              kPack);

  Host host;
  if (!host.init(adapterIndex, error)) {
    std::printf("host: %s\n", error.c_str());
    return 1;
  }
  if (!host.initTimestamps(error)) {
    std::printf("timestamps: %s\n", error.c_str());
    return 1;
  }
  std::printf("host ready, proxy %ls\n", (std::wstring(kPack) + L"\\version.dll").c_str());

  // The proxy has to be in the process before NGX looks for version.dll, exactly like vdlssg's
  // loadProxy(): without it the real driver NGX is used and the pack's snippets never load.
  const std::wstring proxy = std::wstring(kPack) + L"\\version.dll";
  if (GetFileAttributesW(proxy.c_str()) == INVALID_FILE_ATTRIBUTES) {
    std::printf("proxy missing: %ls\n", proxy.c_str());
    return 1;
  }
  if (!LoadLibraryW(proxy.c_str())) {
    std::printf("LoadLibraryW(version.dll) failed: %lu\n", GetLastError());
    return 1;
  }
  std::printf("proxy loaded\n");

  const std::wstring runtimeDir = std::wstring(kPack) + L"\\dlssg_sm86\\runtime";
  const wchar_t* searchPaths[] = {kPack, runtimeDir.c_str()};
  NVSDK_NGX_FeatureCommonInfo common{};
  common.PathListInfo = {searchPaths, 2};
  common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
  common.LoggingInfo.DisableOtherLoggingSinks = true;
  common.LoggingInfo.LoggingCallback = &logToStderr;

  wchar_t temp[MAX_PATH + 1]{};
  GetTempPathW(MAX_PATH, temp);

  NVSDK_NGX_Result r =
      NVSDK_NGX_D3D12_Init(kProjectId, temp, host.device.Get(), &common, NVSDK_NGX_Version_API);
  std::printf("%s\n", ngxText("NVSDK_NGX_D3D12_Init", r).c_str());
  if (failed(r)) return 1;

  NVSDK_NGX_Parameter* capabilities = nullptr;
  r = NVSDK_NGX_D3D12_GetCapabilityParameters(&capabilities);
  std::printf("%s\n", ngxText("GetCapabilityParameters", r).c_str());
  if (failed(r) || !capabilities) return 1;

  int srAvailable = 0;
  r = capabilities->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &srAvailable);
  std::printf("SuperSampling.Available -> %s, value %d\n",
              ngxText("Get(SuperSampling.Available)", r).c_str(), srAvailable);

  // Which snippets does the runtime see? The pack only ships the frame-generation one, so a DLSS
  // feature request is the honest test of whether the sm86 backend also provides SR.
  NVSDK_NGX_Parameter* params = nullptr;
  r = NVSDK_NGX_D3D12_AllocateParameters(&params);
  std::printf("%s\n", ngxText("AllocateParameters", r).c_str());
  if (failed(r) || !params) return 1;

  NVSDK_NGX_DLSS_Create_Params create{};
  create.Feature.InWidth = inW;
  create.Feature.InHeight = inH;
  create.Feature.InTargetWidth = outW;
  create.Feature.InTargetHeight = outH;
  // Quality mode drives which DLSS preset the runtime picks by default (Quality/Balanced/DLAA -> K,
  // Performance -> M in DLSS 4.x). Default keeps the old MaxPerf behaviour; SRPROBE_QUALITY selects
  // another mode so a native run (Mode=Off) can be compared against the pack's forced M/L presets.
  NVSDK_NGX_PerfQuality_Value perfQuality = NVSDK_NGX_PerfQuality_Value_MaxPerf;
  if (const char* q = std::getenv("SRPROBE_QUALITY")) {
    const std::string qs(q);
    if (qs == "quality") perfQuality = NVSDK_NGX_PerfQuality_Value_MaxQuality;
    else if (qs == "balanced") perfQuality = NVSDK_NGX_PerfQuality_Value_Balanced;
    else if (qs == "dlaa") perfQuality = NVSDK_NGX_PerfQuality_Value_DLAA;
    else if (qs == "ultraperf") perfQuality = NVSDK_NGX_PerfQuality_Value_UltraPerformance;
  }
  create.Feature.InPerfQualityValue = perfQuality;
  // The int8 kernel set covers family mvlo_hdr (low-res MV + HDR). Setting both flags makes the
  // backend route to it instead of the LDR (mvhi_ldr) family it refuses by design.
  create.InFeatureCreateFlags =
      NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
  create.InEnableOutputSubrects = false;

  NVSDK_NGX_Handle* feature = nullptr;
  if (!host.open()) {
    std::printf("open failed\n");
    return 1;
  }
  r = NGX_D3D12_CREATE_DLSS_EXT(host.list.Get(), 1, 1, &feature, params, &create);
  if (!host.close("create", error)) {
    std::printf("create: %s\n", error.c_str());
    return 1;
  }
  std::printf("%s\n", ngxText("NGX_D3D12_CREATE_DLSS_EXT", r).c_str());
  if (failed(r) || !feature) {
    std::printf("=> the pack cannot create a DLSS SR feature here\n");
    return 2;
  }

  // Inputs: colour + depth + motion, all at the render resolution, as helpers_d3d.h expects.
  const DXGI_FORMAT colorFmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
  auto color = makeTexture(host.device.Get(), inW, inH, colorFmt, D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_COPY_DEST);
  auto depth = makeTexture(host.device.Get(), inW, inH, DXGI_FORMAT_R32_FLOAT,
                           D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
  auto motion = makeTexture(host.device.Get(), inW, inH, DXGI_FORMAT_R16G16_FLOAT,
                            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
  auto output = makeTexture(host.device.Get(), outW, outH, colorFmt, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  if (!color || !depth || !motion || !output) {
    std::printf("texture creation failed\n");
    return 1;
  }

  // Synthetic mode: a hard-edged pattern. "Black/white thin stripes" cannot survive a bilinear
  // upscale unchanged, so comparing the SR result with bilinear says whether anything was
  // reconstructed. Sequence mode replaces this with real frames below.
  std::vector<uint8_t> cpx(size_t(inW) * inH * 8), dpx(size_t(inW) * inH * 4),
      mpx(size_t(inW) * inH * 4);
  if (seq.color.empty()) {
    const uint16_t oneHalf = f2h(1.0f);
    for (UINT y = 0; y < inH; ++y) {
      for (UINT x = 0; x < inW; ++x) {
        const bool white = ((x / 2) + (y / 2)) % 2 == 0;
        uint16_t* p = reinterpret_cast<uint16_t*>(cpx.data() + (size_t(y) * inW + x) * 8);
        p[0] = p[1] = p[2] = white ? oneHalf : 0;
        p[3] = oneHalf;  // alpha 1.0
        float* d = reinterpret_cast<float*>(dpx.data() + (size_t(y) * inW + x) * 4);
        *d = 0.5f;
        uint16_t* m = reinterpret_cast<uint16_t*>(mpx.data() + (size_t(y) * inW + x) * 4);
        m[0] = m[1] = 0;
      }
    }
    seq.color.push_back(cpx);
    seq.depth.push_back(dpx);
    seq.motion.push_back(mpx);
  }

  // One evaluate per frame: SR needs a short history, so a single frame is not representative of
  // what a video pipeline would get.
  // Synthetic mode has a single frame; SRPROBE_FRAMES lets it run a longer sequence so the
  // kernels warm up and per-frame GPU time is representative of steady state.
  size_t frames = seq.color.size();
  if (const char* e = std::getenv("SRPROBE_FRAMES")) {
    const int v = std::atoi(e);
    if (v > int(frames)) frames = size_t(v);
  }
  std::vector<float> lastOut;
  std::vector<double> gpuMsamples;
  gpuMsamples.reserve(frames);
  for (size_t i = 0; i < frames; ++i) {
    const size_t src = i % seq.color.size();
    if (!uploadTexture(host, color.Get(), seq.color[src], inW * 8, error) ||
        !uploadTexture(host, depth.Get(), seq.depth[src], inW * 4, error) ||
        !uploadTexture(host, motion.Get(), seq.motion[src], inW * 4, error)) {
      std::printf("upload frame %zu: %s\n", i, error.c_str());
      return 1;
    }

    NVSDK_NGX_D3D12_DLSS_Eval_Params eval{};
    eval.Feature.pInColor = color.Get();
    eval.Feature.pInOutput = output.Get();
    eval.Feature.InSharpness = 0.0f;
    eval.pInDepth = depth.Get();
    eval.pInMotionVectors = motion.Get();
    eval.InJitterOffsetX = 0.0f;
    eval.InJitterOffsetY = 0.0f;
    eval.InReset = i == 0 ? 1 : 0;
    eval.InMVScaleX = 1.0f;  // already in pixels
    eval.InMVScaleY = 1.0f;
    eval.InPreExposure = 1.0f;
    // The helpers always set these, and a 0x0 render subrect is rejected by the dynamic-res check
    // ("RenderSubrect (0x0) outside of Min .. Max"), so fill them like a real renderer would.
    eval.InRenderSubrectDimensions.Width = inW;
    eval.InRenderSubrectDimensions.Height = inH;
    if (!host.open()) {
      std::printf("open failed\n");
      return 1;
    }
    host.list->EndQuery(host.qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
    r = NGX_D3D12_EVALUATE_DLSS_EXT(host.list.Get(), feature, params, &eval);
    host.list->EndQuery(host.qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
    host.list->ResolveQueryData(host.qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2,
                                host.tsReadback.Get(), 0);
    if (!host.close("evaluate", error)) {
      std::printf("evaluate frame %zu: %s\n", i, error.c_str());
      return 1;
    }
    gpuMsamples.push_back(host.lastEvaluateMs());
    std::printf("frame %zu: %s (gpu %.3f ms)\n", i,
                ngxText("NGX_D3D12_EVALUATE_DLSS_EXT", r).c_str(), gpuMsamples.back());
    if (failed(r)) return 3;
  }

  // GPU-only timing summary; the first frames are warm-up (kernel loading, allocation).
  if (!gpuMsamples.empty()) {
    const size_t warm = std::min<size_t>(4, gpuMsamples.size() - 1);
    double sum = 0.0;
    for (size_t i = warm; i < gpuMsamples.size(); ++i) sum += gpuMsamples[i];
    const size_t cnt = gpuMsamples.size() - warm;
    std::printf("gpu_ms per frame:");
    for (double v : gpuMsamples) std::printf(" %.3f", v);
    std::printf("\ngpu_ms_mean (skip %zu warmup) = %.3f ms over %zu frames\n", warm,
                cnt ? sum / double(cnt) : 0.0, cnt);
  }

  // Read the result back and compare with a bilinear upscale of the same input.
  D3D12_RESOURCE_STATES outState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition.pResource = output.Get();
  b.Transition.StateBefore = outState;
  b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
  b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

  const D3D12_RESOURCE_DESC odesc = output->GetDesc();
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
  UINT rows = 0;
  UINT64 rowSize = 0, total = 0;
  host.device->GetCopyableFootprints(&odesc, 0, 1, 0, &fp, &rows, &rowSize, &total);
  D3D12_HEAP_PROPERTIES rb{};
  rb.Type = D3D12_HEAP_TYPE_READBACK;
  D3D12_RESOURCE_DESC rbd{};
  rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  rbd.Width = total;
  rbd.Height = 1;
  rbd.DepthOrArraySize = 1;
  rbd.MipLevels = 1;
  rbd.SampleDesc.Count = 1;
  rbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> readback;
  if (FAILED(host.device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &rbd,
                                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                  IID_PPV_ARGS(&readback)))) {
    std::printf("readback allocation failed\n");
    return 1;
  }
  if (!host.open()) return 1;
  host.list->ResourceBarrier(1, &b);
  D3D12_TEXTURE_COPY_LOCATION src{};
  src.pResource = output.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.SubresourceIndex = 0;
  D3D12_TEXTURE_COPY_LOCATION dst{};
  dst.pResource = readback.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint = fp;
  host.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  if (!host.close("readback", error)) {
    std::printf("readback: %s\n", error.c_str());
    return 1;
  }

  VOID* mapped = nullptr;
  D3D12_RANGE range{0, size_t(total)};
  if (FAILED(readback->Map(0, &range, &mapped))) {
    std::printf("map readback failed\n");
    return 1;
  }
  const auto* base = static_cast<const uint8_t*>(mapped);
  double srVsBilinear = 0.0, srMin = 1e9, srMax = -1e9, srMean = 0.0, srVsBicubic = 0.0;
  // The synthetic mode compares against the chess pattern; a real frame compares against a
  // bicubic upscale of the very same colour it was given, which is the honest "did it invent
  // detail or just interpolate" test.
  const float* srcFrame = nullptr;
  std::vector<float> srcLuma;
  if (seqPath) {
    const std::vector<uint8_t>& raw = seq.color.back();
    srcLuma.resize(size_t(inW) * inH);
    for (size_t i = 0; i < srcLuma.size(); ++i) {
      const auto* p = reinterpret_cast<const uint16_t*>(raw.data() + i * 8);
      srcLuma[i] = (h2f(p[0]) + h2f(p[1]) + h2f(p[2])) / 3.0f;
    }
    srcFrame = srcLuma.data();
  }
  auto sample = [&](float fx, float fy) {
    if (srcFrame) {
      const int x0 = std::max(0, std::min(int(inW) - 1, int(std::floor(fx))));
      const int y0 = std::max(0, std::min(int(inH) - 1, int(std::floor(fy))));
      const int x1 = std::min(int(inW) - 1, x0 + 1), y1 = std::min(int(inH) - 1, y0 + 1);
      const float tx = fx - std::floor(fx), ty = fy - std::floor(fy);
      const auto at = [&](int x, int y) { return srcFrame[size_t(y) * inW + size_t(x)]; };
      return (1 - ty) * ((1 - tx) * at(x0, y0) + tx * at(x1, y0)) +
             ty * ((1 - tx) * at(x0, y1) + tx * at(x1, y1));
    }
    int ix = int(fx), iy = int(fy);
    ix = std::max(0, std::min(int(inW) - 1, ix));
    iy = std::max(0, std::min(int(inH) - 1, iy));
    return (((ix / 2) + (iy / 2)) % 2 == 0) ? 1.0f : 0.0f;
  };
  for (UINT y = 0; y < outH; ++y) {
    const auto* row = reinterpret_cast<const uint16_t*>(base + fp.Offset + size_t(y) * fp.Footprint.RowPitch);
    for (UINT x = 0; x < outW; ++x) {
      const float sr = (h2f(row[x * 4]) + h2f(row[x * 4 + 1]) + h2f(row[x * 4 + 2])) / 3.0f;
      srMin = std::min(srMin, double(sr));
      srMax = std::max(srMax, double(sr));
      srMean += sr;
      const float fx = (x + 0.5f) * float(inW) / float(outW) - 0.5f;
      const float fy = (y + 0.5f) * float(inH) / float(outH) - 0.5f;
      srVsBilinear += std::fabs(double(sr) - sample(fx, fy));
      // Catmull-Rom, the usual "a good classical upscale" yardstick.
      const int x0 = int(std::floor(fx)), y0 = int(std::floor(fy));
      auto cr = [&](float t) {
        t = std::fabs(t);
        if (t < 1.0f) return 1.5f * t * t * t - 2.5f * t * t + 1.0f;
        if (t < 2.0f) return -0.5f * t * t * t + 2.5f * t * t - 4.0f * t + 2.0f;
        return 0.0f;
      };
      float acc = 0.0f, wsum = 0.0f;
      for (int dy = -1; dy <= 2; ++dy) {
        for (int dx = -1; dx <= 2; ++dx) {
          const float wt = cr(fx - float(x0 + dx)) * cr(fy - float(y0 + dy));
          acc += wt * sample(float(x0 + dx), float(y0 + dy));
          wsum += wt;
        }
      }
      srVsBicubic += std::fabs(double(sr) - double(acc / (wsum == 0.0f ? 1.0f : wsum)));
    }
  }
  readback->Unmap(0, nullptr);
  const double n = double(outW) * outH;
  std::printf("SR output: min %.3f max %.3f mean %.3f | mean|sr - bilinear| = %.4f | "
              "mean|sr - catmullrom| = %.4f\n",
              srMin, srMax, srMean / n, srVsBilinear / n, srVsBicubic / n);
  std::printf("=> feature created and evaluated; see docs for how the numbers were read\n");

  dumpFrame("sr_out.bin", base, fp, outW, outH);

  NVSDK_NGX_D3D12_ReleaseFeature(feature);
  NVSDK_NGX_D3D12_DestroyParameters(params);
  NVSDK_NGX_D3D12_DestroyParameters(capabilities);
  NVSDK_NGX_D3D12_Shutdown1(host.device.Get());
  return 0;
}
