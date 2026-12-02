// Probe: can a D3D11 texture shared by mpv be consumed by CUDA (driver API) under the same context the
// VFG session owns? This decides the zero-copy design for the native filter bridge:
//
//   mpv D3D11 device --(shared NT handle)--> bridge D3D11 device --(cuGraphicsD3D11RegisterResource)-->
//   CUarray --cuMemcpy2DAsync--> linear CUdeviceptr that VfgSession can bind to the effect.
//
// R10G10B10A2_UNORM is the format VFG wants (10 bits, packed). A forum report claims registration of that
// format fails, so test it together with the fallbacks (RGBA8, BGRA8, R32_UINT) and a plain buffer.
//
// Build: build_vfgintexop.bat (no CUDA SDK needed; nvcuda.dll is loaded by name).

#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>

#include <cstdio>
#include <cstring>
#include <type_traits>
#include <vector>

namespace cu {

using CUresult = int;
using CUdevice = int;
using CUcontext = void*;
using CUstream = void*;
using CUarray = void*;
using CUgraphicsResource = void*;
using CUdeviceptr = unsigned long long;
using CUgraphicsRegisterFlags = unsigned;

// CUDA 12 layout (x64). Kept field-for-field; the probe verifies it by checking the copied bytes.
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

constexpr int kMemHost = 1, kMemDevice = 2, kMemArray = 3;

struct Api {
  HMODULE lib = nullptr;
  CUresult(WINAPI* init)(unsigned) = nullptr;
  CUresult(WINAPI* deviceGetCount)(int*) = nullptr;
  CUresult(WINAPI* deviceGet)(CUdevice*, int) = nullptr;
  CUresult(WINAPI* deviceGetName)(char*, int, CUdevice) = nullptr;
  CUresult(WINAPI* ctxCreate)(CUcontext*, unsigned, CUdevice) = nullptr;
  CUresult(WINAPI* d3d11CtxCreate)(CUcontext*, CUdevice*, unsigned, ID3D11Device*) = nullptr;
  CUresult(WINAPI* ctxGetCurrent)(CUcontext*) = nullptr;
  CUresult(WINAPI* ctxDestroy)(CUcontext) = nullptr;
  CUresult(WINAPI* memAlloc)(CUdeviceptr*, size_t) = nullptr;
  CUresult(WINAPI* memFree)(CUdeviceptr) = nullptr;
  CUresult(WINAPI* memcpyHtoD)(CUdeviceptr, const void*, size_t) = nullptr;
  CUresult(WINAPI* memcpyDtoH)(void*, CUdeviceptr, size_t) = nullptr;
  CUresult(WINAPI* d3d11GetDevice)(CUdevice*, IDXGIAdapter*) = nullptr;
  CUresult(WINAPI* graphicsD3D11Register)(CUgraphicsResource*, ID3D11Resource*, CUgraphicsRegisterFlags) = nullptr;
  CUresult(WINAPI* graphicsUnregister)(CUgraphicsResource) = nullptr;
  CUresult(WINAPI* graphicsMap)(unsigned, CUgraphicsResource*, CUstream) = nullptr;
  CUresult(WINAPI* graphicsUnmap)(unsigned, CUgraphicsResource*, CUstream) = nullptr;
  CUresult(WINAPI* subResourceGetMappedArray)(CUarray*, CUgraphicsResource, unsigned, unsigned) = nullptr;
  CUresult(WINAPI* graphicsResourceGetMappedPointer)(CUdeviceptr*, size_t*, CUgraphicsResource) = nullptr;
  CUresult(WINAPI* memcpy2DAsync)(const Memcpy2D*, CUstream) = nullptr;
  CUresult(WINAPI* streamCreate)(CUstream*, unsigned) = nullptr;
  CUresult(WINAPI* streamDestroy)(CUstream) = nullptr;
  CUresult(WINAPI* streamSynchronize)(CUstream) = nullptr;
  CUresult(WINAPI* getErrorName)(CUresult, const char**) = nullptr;

  bool load() {
    lib = LoadLibraryW(L"nvcuda.dll");
    if (!lib)
      return false;
    auto sym = [&](auto& fn, const char* name, const char* alt = nullptr) {
      FARPROC p = GetProcAddress(lib, name);
      if (!p && alt)
        p = GetProcAddress(lib, alt);
      fn = reinterpret_cast<std::decay_t<decltype(fn)>>(p);
      return fn != nullptr;
    };
    bool ok = true;
    ok &= sym(init, "cuInit");
    ok &= sym(deviceGetCount, "cuDeviceGetCount");
    ok &= sym(deviceGet, "cuDeviceGet");
    ok &= sym(deviceGetName, "cuDeviceGetName");
    ok &= sym(ctxCreate, "cuCtxCreate_v2", "cuCtxCreate");
    ok &= sym(d3d11CtxCreate, "cuD3D11CtxCreate_v2", "cuD3D11CtxCreate");
    ok &= sym(ctxGetCurrent, "cuCtxGetCurrent");
    ok &= sym(ctxDestroy, "cuCtxDestroy_v2", "cuCtxDestroy");
    ok &= sym(memAlloc, "cuMemAlloc_v2", "cuMemAlloc");
    ok &= sym(memFree, "cuMemFree_v2", "cuMemFree");
    ok &= sym(memcpyHtoD, "cuMemcpyHtoD_v2", "cuMemcpyHtoD");
    ok &= sym(memcpyDtoH, "cuMemcpyDtoH_v2", "cuMemcpyDtoH");
    ok &= sym(d3d11GetDevice, "cuD3D11GetDevice");
    ok &= sym(graphicsD3D11Register, "cuGraphicsD3D11RegisterResource");
    ok &= sym(graphicsUnregister, "cuGraphicsUnregisterResource");
    ok &= sym(graphicsMap, "cuGraphicsMapResources");
    ok &= sym(graphicsUnmap, "cuGraphicsUnmapResources");
    ok &= sym(subResourceGetMappedArray, "cuGraphicsSubResourceGetMappedArray");
    ok &= sym(graphicsResourceGetMappedPointer, "cuGraphicsResourceGetMappedPointer_v2",
              "cuGraphicsResourceGetMappedPointer");
    // _v2 takes today's CUDA_MEMCPY2D (with pitches); the unversioned export kept the CUDA 3.1 layout and
    // reads our struct wrongly (it returned CUDA_ERROR_INVALID_CONTEXT).
    ok &= sym(memcpy2DAsync, "cuMemcpy2DAsync_v2", "cuMemcpy2DAsync");
    ok &= sym(streamCreate, "cuStreamCreate");
    ok &= sym(streamDestroy, "cuStreamDestroy_v2", "cuStreamDestroy");
    ok &= sym(streamSynchronize, "cuStreamSynchronize");
    ok &= sym(getErrorName, "cuGetErrorName");
    return ok;
  }

  const char* err(int rc) {
    const char* name = nullptr;
    return (getErrorName && getErrorName(rc, &name) == 0 && name) ? name : "CUDA error";
  }
};

Api g;

#define CU_RUN(expr)                                                                \
  do {                                                                              \
    const int rc_ = (expr);                                                         \
    if (rc_ != 0) {                                                                 \
      std::printf("    %-49s FAILED  %d (%s)\n", #expr, rc_, g.err(rc_));           \
      return false;                                                                 \
    }                                                                               \
  } while (0)
#define HR_RUN(expr)                                                                \
  do {                                                                              \
    const HRESULT hr_ = (expr);                                                     \
    if (FAILED(hr_)) {                                                              \
      std::printf("    %-49s FAILED  hr=0x%08lx\n", #expr, (unsigned long)hr_);      \
      return false;                                                                 \
    }                                                                               \
  } while (0)

// ---------------------------------------------------------------- D3D11 helpers
struct Device {
  ID3D11Device* dev = nullptr;
  ID3D11DeviceContext* ctx = nullptr;
  IDXGIAdapter1* adapter = nullptr;
};

bool create_device(Device& d, IDXGIAdapter1* want) {
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  D3D_FEATURE_LEVEL got{};
  const HRESULT hr = D3D11CreateDevice(want, want ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2, D3D11_SDK_VERSION, &d.dev,
                                       &got, &d.ctx);
  if (FAILED(hr))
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
  int w = 0, h = 0;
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
  out.w = w;
  out.h = h;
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

bool read_texture(Device& d, ID3D11Texture2D* tex, std::vector<unsigned>& out) {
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
  out.assign((size_t)desc.Width * desc.Height, 0);
  for (UINT y = 0; y < desc.Height; y++)
    std::memcpy(out.data() + (size_t)y * desc.Width, (const unsigned char*)map.pData + (size_t)y * map.RowPitch,
                (size_t)desc.Width * 4);
  d.ctx->Unmap(staging, 0);
  staging->Release();
  return true;
}

bool diff_report(const char* what, const std::vector<unsigned>& got, const std::vector<unsigned>& want) {
  size_t bad = 0, first = 0;
  for (size_t i = 0; i < got.size(); i++)
    if (got[i] != want[i]) {
      if (!bad)
        first = i;
      bad++;
    }
  if (bad)
    std::printf("    %s: %zu/%zu differ (first #%zu: 0x%08x vs 0x%08x)\n", what, bad, got.size(), first, got[first],
                want[first]);
  else
    std::printf("    %s: %zu pixels identical\n", what, got.size());
  return bad == 0;
}

// ---------------------------------------------------------------- per-format test
bool test_texture(const char* name, DXGI_FORMAT fmt, bool shared_path) {
  std::printf("  %s [%s]\n", name, shared_path ? "shared handle" : "same-device");
  const int W = 1920, H = 1080;

  Device mpv{}, bridge{};
  if (!create_device(mpv, nullptr) || (shared_path && !create_device(bridge, mpv.adapter))) {
    std::printf("    device creation failed\n");
    destroy_device(mpv);
    destroy_device(bridge);
    return false;
  }

  SharedTex tex{};
  if (!make_tex(mpv, fmt, W, H, shared_path, tex)) {
    std::printf("    shared texture creation failed\n");
    destroy_device(mpv);
    destroy_device(bridge);
    return false;
  }

  std::vector<unsigned> pattern((size_t)W * H);
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      pattern[(size_t)y * W + x] = ((unsigned)((x * 7) & 1023)) | (((unsigned)((y * 3) & 1023)) << 10) |
                                   (512u << 20) | (3u << 30);
  if (fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM)
    for (auto& v : pattern) v = (v & 0xFF) | ((v >> 2) & 0xFF00) | ((v >> 4) & 0xFF0000) | 0xFF000000u;
  mpv.ctx->UpdateSubresource(tex.tex, 0, nullptr, pattern.data(), W * 4, 0);
  mpv.ctx->Flush();

  Device& interop_dev = shared_path ? bridge : mpv;
  ID3D11Texture2D* shared_tex = shared_path ? open_shared(interop_dev, tex.handle) : tex.tex;
  if (!shared_tex) {
    std::printf("    OpenSharedResource1 failed\n");
    CloseHandle(tex.handle);
    tex.tex->Release();
    destroy_device(mpv);
    destroy_device(bridge);
    return false;
  }
  if (!shared_path)
    shared_tex->AddRef();

  CUdevice cudev = -1;
  CU_RUN(g.d3d11GetDevice(&cudev, interop_dev.adapter));
  char dev_name[128] = {};
  g.deviceGetName(dev_name, sizeof(dev_name), cudev);
  std::printf("    cuda device %d: %s\n", cudev, dev_name);

  // Interop needs a context created for this very D3D11 device; a plain cuCtxCreate context rejects every
  // resource with CUDA_ERROR_INVALID_HANDLE (that was the first probe run's result).
  CUcontext ctx = nullptr;
  CUdevice ctx_dev = -1;
  CU_RUN(g.d3d11CtxCreate(&ctx, &ctx_dev, 0, interop_dev.dev));
  CUstream stream = nullptr;
  CU_RUN(g.streamCreate(&stream, 0));
  CUdeviceptr linear = 0;
  CU_RUN(g.memAlloc(&linear, (size_t)W * H * 4));

  CUgraphicsResource res = nullptr;
  // Registering a *shared* texture opened on the bridge device is the real bridge path.
  CU_RUN(g.graphicsD3D11Register(&res, shared_tex, 0));
  std::printf("    register shared texture: OK\n");

  // ---- GPU -> linear (input path)
  CUarray arr = nullptr;
  CU_RUN(g.graphicsMap(1, &res, stream));
  CU_RUN(g.subResourceGetMappedArray(&arr, res, 0, 0));
  {
    CUcontext cur = nullptr;
    g.ctxGetCurrent(&cur);
    std::printf("    current ctx after map: %p (owned %p)\n", cur, ctx);
  }
  Memcpy2D to_linear{};
  to_linear.srcMemoryType = kMemArray;
  to_linear.srcArray = arr;
  to_linear.dstMemoryType = kMemDevice;
  to_linear.dstDevice = linear;
  to_linear.dstPitch = (size_t)W * 4;
  to_linear.WidthInBytes = (size_t)W * 4;
  to_linear.Height = H;
  {
    // First copy: NULL stream. If this works while the stream version fails, the stream is the problem.
    int rc = g.memcpy2DAsync(&to_linear, nullptr);
    if (rc != 0) {
      std::printf("    copy on NULL stream failed %d (%s), sizeof(CUDA_MEMCPY2D)=%zu\n", rc, g.err(rc),
                  sizeof(Memcpy2D));
      return false;
    }
  }
  CU_RUN(g.streamSynchronize(stream));

  LARGE_INTEGER freq{}, t0{}, t1{};
  QueryPerformanceFrequency(&freq);
  const int kIters = 20;
  QueryPerformanceCounter(&t0);
  for (int i = 0; i < kIters; i++)
    CU_RUN(g.memcpy2DAsync(&to_linear, stream));
  CU_RUN(g.streamSynchronize(stream));
  QueryPerformanceCounter(&t1);
  const double ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / freq.QuadPart / kIters;
  CU_RUN(g.graphicsUnmap(1, &res, stream));

  std::vector<unsigned> back(pattern.size());
  CU_RUN(g.memcpyDtoH(back.data(), linear, back.size() * 4));
  if (!diff_report("texture->linear", back, pattern))
    return false;
  std::printf("    texture->linear 1080p: %.3f ms\n", ms);

  // ---- linear -> GPU (output path), with a modified pattern
  std::vector<unsigned> next = pattern;
  for (size_t i = 0; i < next.size(); i++)
    next[i] ^= 0x00000123u;
  CU_RUN(g.memcpyHtoD(linear, next.data(), next.size() * 4));
  CU_RUN(g.graphicsMap(1, &res, stream));
  CU_RUN(g.subResourceGetMappedArray(&arr, res, 0, 0));
  Memcpy2D to_tex{};
  to_tex.srcMemoryType = kMemDevice;
  to_tex.srcDevice = linear;
  to_tex.srcPitch = (size_t)W * 4;
  to_tex.dstMemoryType = kMemArray;
  to_tex.dstArray = arr;
  to_tex.WidthInBytes = (size_t)W * 4;
  to_tex.Height = H;
  CU_RUN(g.memcpy2DAsync(&to_tex, stream));
  CU_RUN(g.streamSynchronize(stream));
  QueryPerformanceCounter(&t0);
  for (int i = 0; i < kIters; i++)
    CU_RUN(g.memcpy2DAsync(&to_tex, stream));
  CU_RUN(g.streamSynchronize(stream));
  QueryPerformanceCounter(&t1);
  CU_RUN(g.graphicsUnmap(1, &res, stream));

  std::vector<unsigned> written;
  if (!read_texture(interop_dev, shared_tex, written) || !diff_report("linear->texture", written, next))
    return false;
  std::printf("    linear->texture 1080p: %.3f ms\n", (t1.QuadPart - t0.QuadPart) * 1000.0 / freq.QuadPart / kIters);

  g.graphicsUnregister(res);
  g.memFree(linear);
  g.streamDestroy(stream);
  g.ctxDestroy(ctx);
  shared_tex->Release();
  CloseHandle(tex.handle);
  tex.tex->Release();
  destroy_device(mpv);
  destroy_device(bridge);
  return true;
}

// Registration of a plain buffer: the fallback if no 10-bit texture format works.
bool test_buffer() {
  std::printf("  ID3D11Buffer (raw bytes)\n");
  Device d{};
  if (!create_device(d, nullptr))
    return false;
  D3D11_BUFFER_DESC desc{};
  desc.ByteWidth = 1920 * 1080 * 4;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
  ID3D11Buffer* buf = nullptr;
  if (FAILED(d.dev->CreateBuffer(&desc, nullptr, &buf))) {
    std::printf("    CreateBuffer failed\n");
    destroy_device(d);
    return false;
  }
  CUdevice cudev = -1;
  CU_RUN(g.d3d11GetDevice(&cudev, d.adapter));
  CUcontext ctx = nullptr;
  CU_RUN(g.ctxCreate(&ctx, 0, cudev));
  CUstream stream = nullptr;
  CU_RUN(g.streamCreate(&stream, 0));
  CUgraphicsResource res = nullptr;
  CU_RUN(g.graphicsD3D11Register(&res, buf, 0));
  CUdeviceptr ptr = 0;
  size_t bytes = 0;
  CU_RUN(g.graphicsMap(1, &res, stream));
  CU_RUN(g.graphicsResourceGetMappedPointer(&ptr, &bytes, res));
  std::printf("    register: OK, mapped %zu bytes at 0x%llx\n", bytes, ptr);
  CU_RUN(g.graphicsUnmap(1, &res, stream));
  CU_RUN(g.streamSynchronize(stream));
  g.graphicsUnregister(res);
  g.streamDestroy(stream);
  g.ctxDestroy(ctx);
  buf->Release();
  destroy_device(d);
  return true;
}

}  // namespace cu

int main() {
  if (!cu::g.load()) {
    std::printf("nvcuda.dll load failed (missing entry points)\n");
    return 1;
  }
  int rc = cu::g.init(0);
  if (rc != 0) {
    std::printf("cuInit failed %d (%s)\n", rc, cu::g.err(rc));
    return 1;
  }
  int count = 0;
  if ((rc = cu::g.deviceGetCount(&count)) != 0 || count == 0) {
    std::printf("no CUDA device (%d)\n", rc);
    return 1;
  }
  std::printf("%d CUDA device(s)\n", count);

  struct Test {
    const char* name;
    DXGI_FORMAT fmt;
  } tests[] = {
      {"R10G10B10A2_UNORM (VFG input)", DXGI_FORMAT_R10G10B10A2_UNORM},
      {"R8G8B8A8_UNORM", DXGI_FORMAT_R8G8B8A8_UNORM},
      {"B8G8R8A8_UNORM", DXGI_FORMAT_B8G8R8A8_UNORM},
      {"R32_UINT (no video processor path, format check only)", DXGI_FORMAT_R32_UINT},
  };
  int ok = 0, bad = 0;
  for (const auto& t : tests) {
    (cu::test_texture(t.name, t.fmt, false) ? ok : bad)++;
    (cu::test_texture(t.name, t.fmt, true) ? ok : bad)++;
  }
  cu::test_buffer() ? ok++ : bad++;
  std::printf("\n%d passed, %d failed\n", ok, bad);
  return bad ? 1 : 0;
}
