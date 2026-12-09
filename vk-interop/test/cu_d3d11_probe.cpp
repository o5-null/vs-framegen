// Does CUDA still import D3D11 shared NT textures on this driver? If D3D12 resources fail and
// D3D11 succeeds, a D3D11 texture is a usable mid-buffer between CUDA and the D3D12 engine.
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3d12.h>
#include <cstdio>

typedef void* CUdeviceptr;
typedef int CUdevice;
typedef int CUresult;
typedef struct CUexternalMemory_st* CUexternalMemory;
struct HandleDesc {
  int type;
  union { struct { void* handle; const void* name; } win32; } handle;
  unsigned long long size;
  unsigned flags;
  unsigned reserved[16];
};
struct BufferDesc { unsigned long long offset; unsigned long long size; unsigned flags; unsigned reserved[4]; };

int main() {
  HMODULE cu = LoadLibraryW(L"nvcuda.dll");
  auto init = (CUresult(*)(unsigned))GetProcAddress(cu, "cuInit");
  auto get = (CUresult(*)(CUdevice*, int))GetProcAddress(cu, "cuDeviceGet");
  auto retain = (CUresult(*)(void**, CUdevice))GetProcAddress(cu, "cuDevicePrimaryCtxRetain");
  auto setcur = (CUresult(*)(void*))GetProcAddress(cu, "cuCtxSetCurrent");
  auto import = (CUresult(*)(CUexternalMemory*, const HandleDesc*))GetProcAddress(cu, "cuImportExternalMemory");
  auto map = (CUresult(*)(CUdeviceptr*, CUexternalMemory, const BufferDesc*))GetProcAddress(cu, "cuExternalMemoryGetMappedBuffer");
  auto name = (const char*(*)(CUresult, const char**))GetProcAddress(cu, "cuGetErrorName");
  auto nm = [&](CUresult r) { const char* s = "?"; name(r, &s); return s ? s : "?"; };

  init(0);
  CUdevice d = 0;
  get(&d, 0);
  void* ctx = nullptr;
  retain(&ctx, d);
  setcur(ctx);

  DXGI_ADAPTER_DESC1 ad{};
  // D3D11 device on the default adapter, then a shared NT texture.
  IDXGIFactory1* f = nullptr;
  CreateDXGIFactory1(IID_PPV_ARGS(&f));
  IDXGIAdapter1* a = nullptr;
  f->EnumAdapters1(0, &a);
  a->GetDesc1(&ad);
  printf("adapter 0 luid %08lx:%08lx\n", (unsigned long)ad.AdapterLuid.HighPart,
         (unsigned long)ad.AdapterLuid.LowPart);

  ID3D11Device* d11 = nullptr;
  ID3D11DeviceContext* c11 = nullptr;
  D3D_FEATURE_LEVEL fl{};
  HRESULT hr = D3D11CreateDevice(a, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
                                 D3D11_SDK_VERSION, &d11, &fl, &c11);
  printf("D3D11CreateDevice %08lx\n", (unsigned long)hr);
  if (FAILED(hr)) return 1;

  D3D11_TEXTURE2D_DESC td{};
  td.Width = 640;
  td.Height = 360;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
  td.SampleDesc = {1, 0};
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;
  td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
  ID3D11Texture2D* tex = nullptr;
  hr = d11->CreateTexture2D(&td, nullptr, &tex);
  printf("CreateTexture2D %08lx\n", (unsigned long)hr);
  if (FAILED(hr)) return 1;
  IDXGIResource1* res = nullptr;
  tex->QueryInterface(IID_PPV_ARGS(&res));
  HANDLE h = nullptr;
  hr = res->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h);
  printf("CreateSharedHandle %08lx handle %p\n", (unsigned long)hr, h);

  HandleDesc hd{};
  hd.type = 6;  // CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_RESOURCE
  hd.handle.win32.handle = h;
  hd.size = 0;
  CUexternalMemory em = nullptr;
  CUresult r = import(&em, &hd);
  printf("import D3D11_RESOURCE %s\n", nm(r));
  if (r == 0) {
    BufferDesc bd{};
    bd.size = 640ull * 360 * 4;
    CUdeviceptr p = 0;
    printf("map %s\n", nm(map(&p, em, &bd)));
  } else {
    hd.type = 7;  // KMT variant for comparison
    printf("import D3D11_RESOURCE_KMT %s\n", nm(import(&em, &hd)));
    // Some drivers only take the generic opaque path for NT handles, which is what the working
    // Vulkan bridge uses.
    hd.type = 2;  // CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32
    hd.size = 640ull * 360 * 4;
    CUresult r2 = import(&em, &hd);
    printf("import OPAQUE_WIN32(size) %s\n", nm(r2));
    if (r2 == 0) {
      BufferDesc bd{};
      bd.size = 640ull * 360 * 4;
      CUdeviceptr p = 0;
      printf("  map -> %s ptr %llx\n", nm(map(&p, em, &bd)), (unsigned long long)p);
    }
    hd.size = 0;
    printf("import OPAQUE_WIN32(0) %s\n", nm(import(&em, &hd)));
  }
  return 0;
}
