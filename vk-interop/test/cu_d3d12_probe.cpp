// Standalone probe: can this machine import a D3D12 resource into CUDA, and with which handle
// flavour? Tries a shared buffer, the same buffer with ALLOW_SIMULTANEOUS_ACCESS, a shared 2D
// texture, and a shared heap, each with the import flags/sizes the driver documents.
#include <windows.h>
#include <d3d12.h>
#include <cstdio>
#include <cstring>

typedef void* CUdeviceptr;
typedef int CUdevice;
typedef int CUresult;
typedef struct CUexternalMemory_st* CUexternalMemory;

struct HandleDesc {
  int type;
  union {
    struct { void* handle; const void* name; } win32;
  } handle;
  unsigned long long size;
  unsigned flags;
  unsigned reserved[16];
};
struct BufferDesc {
  unsigned long long offset;
  unsigned long long size;
  unsigned flags;
  unsigned reserved[4];
};

static HMODULE g_cu;
static CUresult (*p_import)(CUexternalMemory*, const HandleDesc*);
static CUresult (*p_map)(CUdeviceptr*, CUexternalMemory, const BufferDesc*);
static const char* (*p_name)(CUresult, const char**);
static CUresult (*p_setcur)(void*) = nullptr;
static void* g_ctx = nullptr;

static const char* nm(CUresult r) {
  const char* s = "?";
  if (p_name) p_name(r, &s);
  return s ? s : "?";
}

static void tryImport(int type, HANDLE h, unsigned long long bytes) {
  if (p_setcur) p_setcur(g_ctx);
  HandleDesc hd{};
  hd.type = type;
  hd.handle.win32.handle = h;
  const unsigned long long sizes[3] = {0, bytes, (bytes + 65535) & ~65535ull};
  const unsigned flags[2] = {0, 1};
  for (int fi = 0; fi < 2; ++fi) {
    for (int si = 0; si < 3; ++si) {
      hd.size = sizes[si];
      hd.flags = flags[fi];
      CUexternalMemory em = nullptr;
      const CUresult r = p_import(&em, &hd);
      printf("  type %d flags %u size %llu -> %s\n", type, hd.flags, hd.size, nm(r));
      if (r == 0) {
        const unsigned long long ms[4] = {bytes, 0, (bytes + 65535) & ~65535ull, 65536};
        for (int mi = 0; mi < 4; ++mi) {
          BufferDesc bd{};
          bd.offset = 0;
          bd.size = ms[mi];
          CUdeviceptr p = 0;
          printf("    map size %llu -> %s\n", bd.size, nm(p_map(&p, em, &bd)));
          if (p) break;
        }
        return;
      }
    }
  }
}

int main() {
  g_cu = LoadLibraryW(L"nvcuda.dll");
  p_import = (CUresult(*)(CUexternalMemory*, const HandleDesc*))GetProcAddress(g_cu, "cuImportExternalMemory");
  p_map = (CUresult(*)(CUdeviceptr*, CUexternalMemory, const BufferDesc*))GetProcAddress(g_cu, "cuExternalMemoryGetMappedBuffer");
  p_name = (const char*(*)(CUresult, const char**))GetProcAddress(g_cu, "cuGetErrorName");
  auto init = (CUresult(*)(unsigned))GetProcAddress(g_cu, "cuInit");
  auto get = (CUresult(*)(CUdevice*, int))GetProcAddress(g_cu, "cuDeviceGet");
  auto retain = (CUresult(*)(void**, CUdevice))GetProcAddress(g_cu, "cuDevicePrimaryCtxRetain");
  auto setcur = (CUresult(*)(void*))GetProcAddress(g_cu, "cuCtxSetCurrent");
  p_setcur = setcur;
  printf("init %s\n", nm(init(0)));
  CUdevice d = 0;
  get(&d, 0);
  void* ctx = nullptr;
  CUresult rr = retain(&ctx, d);
  g_ctx = ctx;
  printf("retain %s setcur %s\n", nm(rr), nm(setcur(ctx)));

  ID3D12Device* dev = nullptr;
  if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
    printf("no d3d12 device\n");
    return 1;
  }

  const unsigned pitch = 2560, height = 360;
  const UINT64 bytes = UINT64(pitch) * height;
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  heap.CreationNodeMask = 1;
  heap.VisibleNodeMask = 1;

  auto makeBuffer = [&](D3D12_RESOURCE_FLAGS flags, ID3D12Resource** out) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc = {1, 0};
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    return dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc,
                                       D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(out));
  };

  printf("A) buffer, RESOURCE_FLAG_NONE\n");
  ID3D12Resource* rb = nullptr;
  if (SUCCEEDED(makeBuffer(D3D12_RESOURCE_FLAG_NONE, &rb))) {
    HANDLE h = nullptr;
    if (SUCCEEDED(dev->CreateSharedHandle(rb, nullptr, GENERIC_ALL, nullptr, &h))) {
      tryImport(5, h, bytes);
      // The opaque NT path is the one the working Vulkan bridge uses; the D3D-specific handle
      // types are what fails above if it fails.
      printf("  opaque nt:\n");
      tryImport(2, h, bytes);
    } else printf("  CreateSharedHandle failed\n");
  } else printf("  create failed\n");

  printf("B) buffer, ALLOW_SIMULTANEOUS_ACCESS\n");
  ID3D12Resource* rb2 = nullptr;
  if (SUCCEEDED(makeBuffer(D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS, &rb2))) {
    HANDLE h = nullptr;
    if (SUCCEEDED(dev->CreateSharedHandle(rb2, nullptr, GENERIC_ALL, nullptr, &h)))
      tryImport(5, h, bytes);
    else printf("  CreateSharedHandle failed\n");
  } else printf("  create failed\n");

  printf("C) texture2d R10G10B10A2 640x360\n");
  D3D12_RESOURCE_DESC td{};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = 640;
  td.Height = 360;
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
  td.SampleDesc = {1, 0};
  td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  ID3D12Resource* rt = nullptr;
  if (SUCCEEDED(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &td,
                                             D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&rt)))) {
    HANDLE h = nullptr;
    if (SUCCEEDED(dev->CreateSharedHandle(rt, nullptr, GENERIC_ALL, nullptr, &h)))
      tryImport(5, h, 640ull * 360 * 4);
    else printf("  CreateSharedHandle failed\n");
  } else printf("  create failed\n");

  printf("D) heap + placed buffer\n");
  D3D12_HEAP_DESC hd{};
  hd.SizeInBytes = (bytes + 65535) & ~65535ull;
  hd.Properties = heap;
  hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  hd.Flags = D3D12_HEAP_FLAG_SHARED;
  ID3D12Heap* hp = nullptr;
  if (SUCCEEDED(dev->CreateHeap(&hd, IID_PPV_ARGS(&hp)))) {
    HANDLE h = nullptr;
    if (SUCCEEDED(dev->CreateSharedHandle(hp, nullptr, GENERIC_ALL, nullptr, &h)))
      tryImport(4, h, hd.SizeInBytes);
    else printf("  CreateSharedHandle failed\n");
  } else printf("  create failed\n");
  return 0;
}
