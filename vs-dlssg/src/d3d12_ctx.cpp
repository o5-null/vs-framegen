#include "d3d12_ctx.h"

#include <d3dcompiler.h>
#include <d3d12sdklayers.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "yuv.h"

namespace vdlssg {
namespace {

constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_R32_FLOAT;
constexpr DXGI_FORMAT kMotionFormat = DXGI_FORMAT_R16G16_FLOAT;

// Debug layer message queue, only set when VDLSSG_DEBUG is on. Drained by drainDebugMessages().
ComPtr<ID3D12InfoQueue> gDebugQueue;
bool gYuvOutReported = false;

// Print and clear whatever the debug layer reported. Validation failures show up here instead of
// silently dropping a dispatch or a copy.
void drainDebugMessages(const char* where) {
  if (!gDebugQueue) return;
  const UINT64 count = gDebugQueue->GetNumStoredMessages();
  for (UINT64 i = 0; i < count && i < 20; ++i) {
    SIZE_T len = 0;
    if (FAILED(gDebugQueue->GetMessage(i, nullptr, &len)) || !len) continue;
    std::vector<char> buf(len);
    auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
    if (FAILED(gDebugQueue->GetMessage(i, msg, &len))) continue;
    std::fprintf(stderr, "[vdlssg] dbg %s: sev=%d id=%d %s\n", where,
                 static_cast<int>(msg->Severity), static_cast<int>(msg->ID),
                 msg->pDescription ? msg->pDescription : "");
  }
  gDebugQueue->ClearStoredMessages();
}

// RGBA16F -> planar 4:2:0, packed into uints. Two luma samples share one uint; one chroma sample
// packs U in the low half and V in the high half. The values are already quantized on the GPU, so
// the CPU only copies rows (and splits U/V), instead of walking 16.6 MB of half floats.
// The arithmetic mirrors YuvRowWriter: full-resolution luma, box-averaged chroma, limited/full
// range offsets from yuvQuant.
const char* kYuv420Shader = R"(
cbuffer Params : register(b0) {
  uint W, H, CW, CH;
  float kr, kg, kb;
  float lumaOff, lumaScale, chromaOff, chromaScale, maxValue;
  uint transfer;
};

Texture2D<float4> Src : register(t0);
RWStructuredBuffer<uint> Dst : register(u0);

// ST 2084 inverse and BT.2100 HLG OETF. The engine interpolates linear light; the compact readback
// has to hand the CPU the source curve again, exactly like kRgbToYuv420Shader does.
float linearToPq(float y) {
  y = saturate(y);
  const float m1 = 2610.0 / 16384.0;
  const float m2 = 2523.0 / 4096.0 * 128.0;
  const float c1 = 3424.0 / 4096.0;
  const float c2 = 2413.0 / 4096.0 * 32.0;
  const float c3 = 2392.0 / 4096.0 * 32.0;
  const float p = pow(y, m1);
  return pow((c1 + c2 * p) / (1.0 + c3 * p), m2);
}

float hlgOetf(float y) {
  y = max(y, 0.0);
  const float a = 0.17883277;
  const float b = 0.28466892;
  const float c = 0.55991073;
  return y <= 1.0 / 12.0 ? sqrt(3.0 * y) : (a * log(12.0 * y - b) + c);
}

float encodeTransfer(float v) {
  if (transfer == 16) return linearToPq(v);
  if (transfer == 18) return hlgOetf(v);
  return v;
}

uint quant(float v) {
  return (uint)(min(max(v, 0.0), maxValue) + 0.5);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  uint cx = id.x;
  uint cy = id.y;
  if (cx >= CW || cy >= CH) return;

  uint x0 = cx * 2;
  uint y0 = cy * 2;
  float sr = 0.0, sg = 0.0, sb = 0.0;
  uint count = 0;

  [unroll] for (uint dy = 0; dy < 2; ++dy) {
    uint y = y0 + dy;
    if (y >= H) break;
    uint lo = 0;
    uint hi = 0;
    [unroll] for (uint dx = 0; dx < 2; ++dx) {
      uint x = x0 + dx;
      if (x >= W) break;
      float4 c = Src.Load(int3(x, y, 0));
      c.r = encodeTransfer(c.r);
      c.g = encodeTransfer(c.g);
      c.b = encodeTransfer(c.b);
      float Y = kr * c.r + kg * c.g + kb * c.b;
      uint qy = quant(lumaOff + Y * lumaScale);
      if (dx == 0) lo = qy; else hi = qy;
      sr += c.r;
      sg += c.g;
      sb += c.b;
      ++count;
    }
    // Host guarantees W is even, so x0/2 is the row's uint index and both samples exist.
    Dst[y * (W / 2) + x0 / 2] = lo | (hi << 16);
  }

  float inv = 1.0 / float(count);
  float R = sr * inv;
  float G = sg * inv;
  float B = sb * inv;
  float Y = kr * R + kg * G + kb * B;
  float cb = (B - Y) / (2.0 * (1.0 - kb));
  float cr = (R - Y) / (2.0 * (1.0 - kr));
  Dst[(W * H / 2) + cy * CW + cx] =
      quant(chromaOff + cb * chromaScale) | (quant(chromaOff + cr * chromaScale) << 16);
}
)";

// 8-bit compact layout: one thread handles a 4x2 luma block (two 2x2 chroma blocks). Four luma
// samples share one uint, and the two chroma pairs share one uint (U0|V0<<8|U1<<16|V1<<24).
// At 1080p that is 3.1 MB instead of 6.2 MB, which is the point of the forced-8-bit switch.
const char* kYuv420Shader8 = R"(
cbuffer Params : register(b0) {
  uint W, H, CW, CH;
  float kr, kg, kb;
  float lumaOff, lumaScale, chromaOff, chromaScale, maxValue;
  uint transfer;
};

Texture2D<float4> Src : register(t0);
RWStructuredBuffer<uint> Dst : register(u0);

float linearToPq(float y) {
  y = saturate(y);
  const float m1 = 2610.0 / 16384.0;
  const float m2 = 2523.0 / 4096.0 * 128.0;
  const float c1 = 3424.0 / 4096.0;
  const float c2 = 2413.0 / 4096.0 * 32.0;
  const float c3 = 2392.0 / 4096.0 * 32.0;
  const float p = pow(y, m1);
  return pow((c1 + c2 * p) / (1.0 + c3 * p), m2);
}

float hlgOetf(float y) {
  y = max(y, 0.0);
  const float a = 0.17883277;
  const float b = 0.28466892;
  const float c = 0.55991073;
  return y <= 1.0 / 12.0 ? sqrt(3.0 * y) : (a * log(12.0 * y - b) + c);
}

float encodeTransfer(float v) {
  if (transfer == 16) return linearToPq(v);
  if (transfer == 18) return hlgOetf(v);
  return v;
}

uint quant(float v) {
  return (uint)(min(max(v, 0.0), maxValue) + 0.5);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  uint bx = id.x;  // 4-pixel block index
  uint cy = id.y;  // chroma row
  if (bx >= W / 4 || cy >= CH) return;

  uint x0 = bx * 4;
  uint y0 = cy * 2;
  uint ypack[2];
  float sr[2] = {0.0, 0.0};
  float sg[2] = {0.0, 0.0};
  float sb[2] = {0.0, 0.0};

  [unroll] for (uint dy = 0; dy < 2; ++dy) {
    uint y = y0 + dy;
    uint packed = 0;
    [unroll] for (uint dx = 0; dx < 4; ++dx) {
      float4 c = Src.Load(int3(x0 + dx, y, 0));
      c.r = encodeTransfer(c.r);
      c.g = encodeTransfer(c.g);
      c.b = encodeTransfer(c.b);
      float Y = kr * c.r + kg * c.g + kb * c.b;
      uint qy = quant(lumaOff + Y * lumaScale);
      packed |= qy << (dx * 8);
      uint bi = dx >> 1;
      sr[bi] += c.r;
      sg[bi] += c.g;
      sb[bi] += c.b;
    }
    ypack[dy] = packed;
  }
  // The host guarantees width % 4 == 0 and even height, so neither row is partial.
  Dst[y0 * (W / 4) + bx] = ypack[0];
  Dst[(y0 + 1) * (W / 4) + bx] = ypack[1];

  uint uv = 0;
  [unroll] for (uint i = 0; i < 2; ++i) {
    float R = sr[i] * 0.25;
    float G = sg[i] * 0.25;
    float B = sb[i] * 0.25;
    float Y = kr * R + kg * G + kb * B;
    float cb = (B - Y) / (2.0 * (1.0 - kb));
    float cr = (R - Y) / (2.0 * (1.0 - kr));
    uv |= quant(chromaOff + cb * chromaScale) << (i * 16);
    uv |= quant(chromaOff + cr * chromaScale) << (i * 16 + 8);
  }
  Dst[(W * H / 4) + cy * (CW / 2) + bx] = uv;
}
)";

// Bilinear resample between two same-format colour textures. It is the fallback bridge when a
// texture must change size and no smarter filter is at hand: preparing the SR input when the
// source is larger than the SR render size, and pushing the engine's frame-sized result into a
// different output size. Sampling is done in texel space with half-texel centring, so an integer
// 2x upscale reproduces a plain box/bilinear interpolation and a 1:1 copy is exact.
const char* kResampleShader = R"(
cbuffer Params : register(b0) {
  uint SW, SH, DW, DH;
};

Texture2D<float4> Src : register(t0);
RWTexture2D<float4> Dst : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= DW || id.y >= DH) return;
  // Destination texel centre in source texel units, then its two neighbours and the weight.
  float2 pos = (float2(id.xy) + 0.5) * float2(SW, SH) / float2(DW, DH) - 0.5;
  // Clamp the fetch positions to the edge: a border texel then simply repeats itself.
  int2 p0 = (int2)floor(pos);
  int2 c0 = clamp(p0, int2(0, 0), int2(SW - 1, SH - 1));
  int2 c1 = clamp(p0 + 1, int2(0, 0), int2(SW - 1, SH - 1));
  float2 f = saturate(pos - floor(pos));
  float4 a = Src.Load(int3(c0, 0));
  float4 b = Src.Load(int3(c1.x, c0.y, 0));
  float4 c = Src.Load(int3(c0.x, c1.y, 0));
  float4 d = Src.Load(int3(c1, 0));
  Dst[id.xy] = lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}
)";

// Shared-texture bridge: NV12/P010 planes -> RGBA16F colour texture. The caller binds plane 0 as
// R8/R16 and plane 1 as R8G8/R16G16 through PlaneSlice, so this shader only sees normalized samples.
const char* kYuvToRgbShader = R"(
cbuffer Params : register(b0) {
  uint W, H, CW, CH;
  float lumaOff, lumaScale, chromaOff, chromaScale;
  float kr, kg, kb, maxValue;
  uint transfer;
};

Texture2D<float> SrcY : register(t0);
Texture2D<float2> SrcUV : register(t1);
RWTexture2D<float4> Dst : register(u0);

// ST 2084. 1.0 is 10000 nits, the same normalization as libplacebo and the VS plugin.
float pqToLinear(float n) {
  n = saturate(n);
  const float m1 = 2610.0 / 16384.0;
  const float m2 = 2523.0 / 4096.0 * 128.0;
  const float c1 = 3424.0 / 4096.0;
  const float c2 = 2413.0 / 4096.0 * 32.0;
  const float c3 = 2392.0 / 4096.0 * 32.0;
  const float p = pow(n, 1.0 / m2);
  return pow(max(p - c1, 0.0) / (c2 - c3 * p), 1.0 / m1);
}

float3 pqToLinear(float3 c) { return float3(pqToLinear(c.r), pqToLinear(c.g), pqToLinear(c.b)); }

// BT.2100 HLG inverse OETF: signal -> scene linear light.
float hlgToLinear(float n) {
  n = saturate(n);
  const float a = 0.17883277;
  const float b = 0.28466892;
  const float c = 0.55991073;
  return n <= 0.5 ? (n * n / 3.0) : ((exp((n - c) / a) + b) / 12.0);
}

float3 hlgToLinear(float3 c) { return float3(hlgToLinear(c.r), hlgToLinear(c.g), hlgToLinear(c.b)); }

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= W || id.y >= H) return;
  // Shared planes are normalized UNORM textures; convert back to code values before applying
  // the limited/full-range offsets, which are expressed in code units.
  float y = (SrcY.Load(int3(id.xy, 0)) * maxValue - lumaOff) / lumaScale;
  float2 uv = (SrcUV.Load(int3(id.x >> 1, id.y >> 1, 0)) * maxValue - chromaOff) / chromaScale;
  float cb = uv.x;
  float cr = uv.y;
  float r = y + 2.0 * (1.0 - kr) * cr;
  float b = y + 2.0 * (1.0 - kb) * cb;
  float g = (y - kr * r - kb * b) / max(kg, 1e-5);
  // Decode PQ/HLG here so the engine blends light, not code values.
  float3 rgb = float3(r, g, b);
  if (transfer == 16) rgb = pqToLinear(rgb);
  else if (transfer == 18) rgb = hlgToLinear(rgb);
  Dst[id.xy] = float4(saturate(rgb), 1.0);
}
)";

// RGBA16F -> RGBA8 for the shared output. D3D11's video processor consumes this and converts to
// NV12/P010 for the VO; keeping the crossing texture RGBA8 avoids FP16 format-support surprises.
const char* kRgbToSharedShader = R"(
Texture2D<float4> Src : register(t0);
RWTexture2D<float4> Dst : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  Dst[id.xy] = float4(saturate(Src.Load(int3(id.xy, 0)).rgb), 1.0);
}
)";

// RGBA16F -> the two planes of an 8- or 10-bit 4:2:0 output. The filter uses this instead of the
// video processor for BT.2020: the GPU here encodes P2020 YCbCr without the studio range and shifts
// neutral chroma, so the engine writes the finished planes and the filter copies them into the
// frame. Two local single-plane textures are written and then copied into plane 0/1, because D3D12
// does not allow a UAV on NV12/P010 resources.
//   b0: geometry, matrix coefficients and the output quantisation (setSharedColor fills them).
//   u0: luma plane in [0,1] UNORM; u1: chroma plane, x = Cb, y = Cr.
// P010 keeps its 10-bit code in the high bits of the 16-bit sample, so a code of 0..1023 must be
// scaled by 64/65535 to land where the video processor expects it. The constant order matches
// ShareParams: the quantisation comes before the matrix coefficients.
const char* kRgbToYuv420Shader = R"(
cbuffer Params : register(b0) {
  uint W, H, CW, CH;
  float lumaOffset, lumaScale, chromaOffset, chromaScale;
  float kr, kg, kb, maxValue;
  uint transfer;
};

Texture2D<float4> Src : register(t0);
RWTexture2D<float> DstY : register(u0);
RWTexture2D<float2> DstUV : register(u1);

// ST 2084 inverse: linear light -> signal.
float linearToPq(float y) {
  y = saturate(y);
  const float m1 = 2610.0 / 16384.0;
  const float m2 = 2523.0 / 4096.0 * 128.0;
  const float c1 = 3424.0 / 4096.0;
  const float c2 = 2413.0 / 4096.0 * 32.0;
  const float c3 = 2392.0 / 4096.0 * 32.0;
  const float p = pow(y, m1);
  return pow((c1 + c2 * p) / (1.0 + c3 * p), m2);
}

float3 linearToPq(float3 c) { return float3(linearToPq(c.r), linearToPq(c.g), linearToPq(c.b)); }

// BT.2100 HLG OETF: scene linear light -> signal.
float hlgOetf(float y) {
  y = max(y, 0.0);
  const float a = 0.17883277;
  const float b = 0.28466892;
  const float c = 0.55991073;
  return y <= 1.0 / 12.0 ? sqrt(3.0 * y) : (a * log(12.0 * y - b) + c);
}

float3 hlgOetf(float3 c) { return float3(hlgOetf(c.r), hlgOetf(c.g), hlgOetf(c.b)); }

float3 encodeTransfer(float3 c) {
  if (transfer == 16) return linearToPq(c);
  if (transfer == 18) return hlgOetf(c);
  return c;
}

float encode(float v) {
  const float code = clamp(floor(v + 0.5), 0.0, maxValue);
  // 10-bit formats store the code in the top ten bits of a UNORM16 sample.
  return code * (maxValue > 255.0 ? (64.0 / 65535.0) : (1.0 / 255.0));
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= CW || id.y >= CH) return;
  const int x0 = int(id.x) * 2;
  const int y0 = int(id.y) * 2;
  const int x1 = min(x0 + 1, int(W) - 1);
  const int y1 = min(y0 + 1, int(H) - 1);
  // The engine blended linear light; restore the source curve before quantising to YCbCr.
  const float3 c00 = saturate(encodeTransfer(Src.Load(int3(x0, y0, 0)).rgb));
  const float3 c10 = saturate(encodeTransfer(Src.Load(int3(x1, y0, 0)).rgb));
  const float3 c01 = saturate(encodeTransfer(Src.Load(int3(x0, y1, 0)).rgb));
  const float3 c11 = saturate(encodeTransfer(Src.Load(int3(x1, y1, 0)).rgb));

  const float3 block[4] = {c00, c10, c01, c11};
  const int px[4] = {x0, x1, x0, x1};
  const int py[4] = {y0, y0, y1, y1};
  [unroll] for (int i = 0; i < 4; ++i) {
    const float Y = kr * block[i].r + kg * block[i].g + kb * block[i].b;
    DstY[int2(px[i], py[i])] = encode(lumaOffset + saturate(Y) * lumaScale);
  }

  // Average the block before converting so a flat 2x2 block stays exactly neutral.
  const float3 avg = saturate((c00 + c10 + c01 + c11) * 0.25);
  const float Y = kr * avg.r + kg * avg.g + kb * avg.b;
  const float cb = (avg.b - Y) / (2.0 * (1.0 - kb));
  const float cr = (avg.r - Y) / (2.0 * (1.0 - kr));
  DstUV[id.xy] = float2(encode(chromaOffset + cb * chromaScale),
                        encode(chromaOffset + cr * chromaScale));
}
)";

// Luma plane -> NVOF's GRAYSCALE8 input. The shared P010/NV12 texture is sampled as R16/R8
// UNORM; NVOF wants 0..255 code values, so expand the normalized sample by 255.
const char* kLumaShader = R"(
cbuffer Params : register(b0) {
  uint W, H, CW, CH;
  float4 pad0;
  float4 pad1;
};

Texture2D<float> SrcY : register(t0);
RWTexture2D<float> Dst : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= W || id.y >= H) return;
  Dst[id.xy] = SrcY.Load(int3(id.xy, 0)) * 255.0;
}
)";

// RGB -> 8-bit luma for the optical-flow front end. Unlike kLumaShader above (which copies a YUV luma
// plane the shared bridge already has), this one reads the engine's colour texture directly, so it
// serves sessions whose only input is RGB. NVOF wants an R8_UNORM grayscale plane, which is what the
// UAV write of a [0,1] value stores.
const char* kRgbToLumaShader = R"(
Texture2D<float4> Src : register(t0);
RWTexture2D<float> Dst : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  const float3 rgb = Src.Load(int3(id.xy, 0)).rgb;
  // Rec. 709 weights: the field only needs stable structure, not colorimetric exactness.
  Dst[id.xy] = dot(rgb, float3(0.2126, 0.7152, 0.0722));
}
)";

// Scene-cut probe: average |luma delta| over a 16x16 grid of tiles. Each thread owns one tile and
// walks it with a stride of two, so 640x360 costs a few thousand samples per pair.
const char* kCutDiffShader = R"(
cbuffer Params : register(b0) {
  uint W, H, CW, CH;
  float4 pad0;
  float4 pad1;
};

Texture2D<float> A : register(t0);
Texture2D<float> B : register(t1);
RWTexture2D<float> Out : register(u0);

[numthreads(4, 4, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= 16 || id.y >= 16) return;
  const uint tw = max(1u, (W + 15u) / 16u);
  const uint th = max(1u, (H + 15u) / 16u);
  const uint x0 = id.x * tw;
  const uint y0 = id.y * th;
  float sum = 0.0;
  uint n = 0;
  for (uint y = y0; y < min(y0 + th, H); y += 2) {
    for (uint x = x0; x < min(x0 + tw, W); x += 2) {
      sum += abs(A.Load(int3(x, y, 0)) - B.Load(int3(x, y, 0)));
      ++n;
    }
  }
  Out[id.xy] = n ? sum / float(n) : 0.0;
}
)";

D3D12_HEAP_PROPERTIES heapProps(D3D12_HEAP_TYPE type) {
  D3D12_HEAP_PROPERTIES p{};
  p.Type = type;
  p.CreationNodeMask = 1;
  p.VisibleNodeMask = 1;
  return p;
}

std::string hr(const char* stage, HRESULT r) {
  char buf[256];
  std::snprintf(buf, sizeof(buf), "%s failed (HRESULT 0x%08lx)", stage, static_cast<unsigned long>(r));
  return buf;
}

}  // namespace

bool Gpu::init(IDXGIAdapter1* adapter, uint32_t width, uint32_t height, uint32_t motionWidth,
               uint32_t motionHeight, DXGI_FORMAT colorFormat, std::string& error,
               D3D12_COMMAND_LIST_TYPE listType) {
  width_ = width;
  height_ = height;
  // DLSS-G wants RGBA16F; XeSS-FG accepts only 8-bit or 10-bit UNORM back buffers.
  colorFormat_ = colorFormat;
  // The motion field may be coarser than the image (Encore's estimator emits one vector per 2x2
  // pixels); only its own texture and upload buffer shrink, the colour/depth path is unchanged.
  motionWidth_ = motionWidth;
  motionHeight_ = motionHeight;
  if (!createDevice(adapter, error)) return false;
  return initAfterDevice(listType, error);
}

bool Gpu::initShared(ID3D12Device* device, uint32_t width, uint32_t height, uint32_t motionWidth,
                     uint32_t motionHeight, DXGI_FORMAT colorFormat, std::string& error,
                     D3D12_COMMAND_LIST_TYPE listType) {
  if (!device) {
    error = "shared Gpu needs a device";
    return false;
  }
  width_ = width;
  height_ = height;
  colorFormat_ = colorFormat;
  motionWidth_ = motionWidth;
  motionHeight_ = motionHeight;
  // Only the device is borrowed; the reference keeps it alive for this Gpu's lifetime, so an SR
  // session that outlives (or precedes) the frame generator still owns a device NGX can follow.
  device_ = device;
  return initAfterDevice(listType, error);
}

bool Gpu::initAfterDevice(D3D12_COMMAND_LIST_TYPE listType, std::string& error) {
  D3D12_COMMAND_QUEUE_DESC qd{};
  qd.Type = listType;
  if (FAILED(device_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_)))) {
    error = "CreateCommandQueue failed";
    return false;
  }
  if (FAILED(device_->CreateCommandAllocator(listType, IID_PPV_ARGS(&allocator_)))) {
    error = "CreateCommandAllocator failed";
    return false;
  }
  if (FAILED(device_->CreateCommandList(0, listType, allocator_.Get(), nullptr,
                                        IID_PPV_ARGS(&list_)))) {
    error = "CreateCommandList failed";
    return false;
  }
  // Created open by the call above; close it so every frame starts from begin().
  list_->Close();
  if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) {
    error = "CreateFence failed";
    return false;
  }
  fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!fenceEvent_) {
    error = "CreateEvent failed";
    return false;
  }

  D3D12_QUERY_HEAP_DESC heapDesc{};
  heapDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
  heapDesc.Count = 8;
  if (FAILED(device_->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&queryHeap_)))) {
    error = "CreateQueryHeap failed";
    return false;
  }
  D3D12_RESOURCE_DESC qb{};
  qb.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  qb.Width = 8 * sizeof(uint64_t);
  qb.Height = 1;
  qb.DepthOrArraySize = 1;
  qb.MipLevels = 1;
  qb.SampleDesc.Count = 1;
  qb.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  const auto readbackHeap = heapProps(D3D12_HEAP_TYPE_READBACK);
  if (FAILED(device_->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &qb,
                                              D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&queryReadback_)))) {
    error = "CreateCommittedResource (query readback) failed";
    return false;
  }

  uint64_t freq = 0;
  if (FAILED(queue_->GetTimestampFrequency(&freq)) || freq == 0) {
    error = "GetTimestampFrequency failed";
    return false;
  }
  timestampFrequency_ = freq;

  return createResources(error);
}

bool Gpu::createDevice(IDXGIAdapter1* adapter, std::string& error) {
  // Opt-in validation layer: VDLSSG_DEBUG=1 turns on the D3D12 debug layer so validation errors
  // (invalid subresources, states, descriptor tables) are reported on stderr instead of silently
  // producing an empty frame.
  ComPtr<ID3D12Debug> debug;
  if (std::getenv("VDLSSG_DEBUG")) {
    const HRESULT dhr = D3D12GetDebugInterface(IID_PPV_ARGS(&debug));
    if (SUCCEEDED(dhr)) {
      debug->EnableDebugLayer();
      std::fprintf(stderr, "[vdlssg] debug layer enabled\n");
    } else {
      std::fprintf(stderr, "[vdlssg] debug layer unavailable 0x%08lx\n",
                   static_cast<unsigned long>(dhr));
    }
  }
  const HRESULT r = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device_));
  if (FAILED(r)) {
    error = hr("D3D12CreateDevice", r);
    return false;
  }
  if (debug) {
    device_.As(&gDebugQueue);
    if (gDebugQueue) gDebugQueue->SetMuteDebugOutput(FALSE);
  }
  return true;
}

bool Gpu::createUpload(const D3D12_RESOURCE_DESC& desc, ComPtr<ID3D12Resource>& buffer,
                       D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint, uint64_t& bytes,
                       const char* label, std::string& error) {
  UINT rows = 0;
  UINT64 rowSize = 0;
  device_->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &rowSize, &bytes);
  if (rows != desc.Height) {
    error = std::string("GetCopyableFootprints returned an invalid ") + label + " footprint";
    return false;
  }
  D3D12_RESOURCE_DESC b{};
  b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  b.Width = bytes;
  b.Height = 1;
  b.DepthOrArraySize = 1;
  b.MipLevels = 1;
  b.SampleDesc.Count = 1;
  b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  const auto uploadHeap = heapProps(D3D12_HEAP_TYPE_UPLOAD);
  const HRESULT r = device_->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &b,
                                                     D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                     IID_PPV_ARGS(&buffer));
  if (FAILED(r)) {
    error = hr((std::string("CreateCommittedResource (") + label + " upload)").c_str(), r);
    return false;
  }
  return true;
}

bool Gpu::createResources(std::string& error) {
  D3D12_RESOURCE_DESC tex{};
  tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  tex.Width = width_;
  tex.Height = height_;
  tex.DepthOrArraySize = 1;
  tex.MipLevels = 1;
  tex.Format = colorFormat_;
  tex.SampleDesc.Count = 1;
  tex.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

  const auto dh = heapProps(D3D12_HEAP_TYPE_DEFAULT);
  HRESULT r = device_->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &tex,
                                               D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&color_));
  if (FAILED(r)) {
    error = hr("CreateCommittedResource (colour)", r);
    return false;
  }
  r = device_->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &tex, D3D12_RESOURCE_STATE_COMMON,
                                       nullptr, IID_PPV_ARGS(&output_));
  if (FAILED(r)) {
    error = hr("CreateCommittedResource (output)", r);
    return false;
  }
  r = device_->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &tex, D3D12_RESOURCE_STATE_COMMON,
                                       nullptr, IID_PPV_ARGS(&real_));
  if (FAILED(r)) {
    error = hr("CreateCommittedResource (real)", r);
    return false;
  }
  if (!createUpload(tex, colorUpload_, colorFootprint_, colorUploadBytes_, "colour", error)) return false;

  D3D12_RESOURCE_DESC inputDesc = tex;
  inputDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

  inputDesc.Format = kDepthFormat;
  r = device_->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &inputDesc,
                                       D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&depth_));
  if (FAILED(r)) {
    error = hr("CreateCommittedResource (depth)", r);
    return false;
  }
  if (!createUpload(inputDesc, depthUpload_, depthFootprint_, depthUploadBytes_, "depth", error)) return false;

  // Motion may be coarser than the frame: DLSS-G accepts one vector per 2x2 block (what Encore
  // costs out), and mvecScale keeps its meaning because vectors stay in frame pixels.
  D3D12_RESOURCE_DESC motionDesc = inputDesc;
  motionDesc.Width = motionWidth_;
  motionDesc.Height = motionHeight_;
  motionDesc.Format = kMotionFormat;
  r = device_->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &motionDesc,
                                       D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&motion_));
  if (FAILED(r)) {
    error = hr("CreateCommittedResource (motion)", r);
    return false;
  }
  if (!createUpload(motionDesc, motionUpload_, motionFootprint_, motionUploadBytes_, "motion", error)) {
    return false;
  }

  UINT rows = 0;
  UINT64 rowSize = 0;
  uint64_t bytes = 0;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
  device_->GetCopyableFootprints(&tex, 0, 1, 0, &fp, &rows, &rowSize, &bytes);
  D3D12_RESOURCE_DESC rb{};
  rb.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  rb.Width = bytes;
  rb.Height = 1;
  rb.DepthOrArraySize = 1;
  rb.MipLevels = 1;
  rb.SampleDesc.Count = 1;
  rb.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  const auto rh = heapProps(D3D12_HEAP_TYPE_READBACK);
  r = device_->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &rb, D3D12_RESOURCE_STATE_COPY_DEST,
                                       nullptr, IID_PPV_ARGS(&readback_));
  if (FAILED(r)) {
    error = hr("CreateCommittedResource (readback)", r);
    return false;
  }
  return createDisable(error);
}

bool Gpu::createDisable(std::string& error) {
  D3D12_RESOURCE_DESC b{};
  b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  b.Width = 4;
  b.Height = 1;
  b.DepthOrArraySize = 1;
  b.MipLevels = 1;
  b.SampleDesc.Count = 1;
  b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

  D3D12_RESOURCE_DESC uav = b;
  uav.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  const auto dh = heapProps(D3D12_HEAP_TYPE_DEFAULT);
  HRESULT r = device_->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &uav,
                                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                               IID_PPV_ARGS(&disable_));
  if (FAILED(r)) {
    error = hr("CreateCommittedResource (disable)", r);
    return false;
  }
  const auto uh = heapProps(D3D12_HEAP_TYPE_UPLOAD);
  r = device_->CreateCommittedResource(&uh, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_GENERIC_READ,
                                       nullptr, IID_PPV_ARGS(&disableUpload_));
  if (FAILED(r)) {
    error = hr("CreateCommittedResource (disable upload)", r);
    return false;
  }
  const auto rh = heapProps(D3D12_HEAP_TYPE_READBACK);
  r = device_->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST,
                                       nullptr, IID_PPV_ARGS(&disableReadback_));
  if (FAILED(r)) {
    error = hr("CreateCommittedResource (disable readback)", r);
    return false;
  }
  void* p = nullptr;
  D3D12_RANGE none{0, 0};
  if (FAILED(disableUpload_->Map(0, &none, &p))) {
    error = "Map disable upload failed";
    return false;
  }
  // Fail closed: if the runtime never writes the flag the host keeps the real frame.
  static_cast<uint8_t*>(p)[0] = 1;
  static_cast<uint8_t*>(p)[1] = static_cast<uint8_t>(0);
  disableUpload_->Unmap(0, nullptr);
  return true;
}

bool Gpu::enableYuv420(const fg::ColorFormat& format, std::string& error) {
  if (yuvPso_) return true;
  if (!format.isYuv() || format.subW != 2 || format.subH != 2 ||
      (format.bits != 8 && format.bits != 10)) {
    error = "GPU YUV readback needs planar 4:2:0 packed at 8 or 10 bits";
    return false;
  }
  // RGB10 is the official DLSS-G HDR format. Its buffer holds PQ/HLG code, not linear light; the
  // compact shader is told transfer=2 so it only matrixes and quantises the code values. Keep this
  // tied to the RGB10 experiment so the validated RGBA16F default and XeSS are untouched.
  const bool rgb10Code = colorFormat_ == DXGI_FORMAT_R10G10B10A2_UNORM &&
                         std::getenv("VDLSSG_HDR_RGB10") != nullptr;
  if (colorFormat_ != DXGI_FORMAT_R16G16B16A16_FLOAT && !rgb10Code) {
    error = "GPU YUV readback needs an RGBA16F colour texture (DLSS-G) or RGB10 HDR";
    return false;
  }
  if ((height_ & 1u) || (format.bits == 10 && (width_ & 1u)) ||
      (format.bits == 8 && (width_ & 3u))) {
    error = format.bits == 8
                ? "8-bit compact YUV readback needs width divisible by 4 and even height"
                : "10-bit YUV readback needs even width and height";
    return false;
  }

  yuvBits_ = format.bits;
  const fg::YuvQuant q = fg::yuvQuant(yuvBits_, format.fullRange);
  const fg::YuvCoefficients c = fg::yuvCoefficients(format.matrix);
  yuvChromaWidth_ = width_ / 2;
  yuvChromaHeight_ = height_ / 2;
  yuvParams_ = {width_, height_, yuvChromaWidth_, yuvChromaHeight_, c.kr, c.kg, c.kb,
                q.lumaOutOffset, q.lumaOutScale, q.chromaOutOffset, q.chromaOutScale,
                float(q.maxValue), uint32_t(format.transfer)};
  if (yuvBits_ == 8) {
    // Four luma samples and two chroma samples per uint: 3.1 MB at 1080p.
    yuvReadbackBytes_ = uint64_t(width_) * height_ +
                        uint64_t(yuvChromaWidth_) * yuvChromaHeight_ * 2;
  } else {
    // One uint per two luma samples, one uint per chroma sample (U and V packed together).
    yuvReadbackBytes_ =
        (uint64_t(width_) * height_ / 2 + uint64_t(yuvChromaWidth_) * yuvChromaHeight_) * 4;
  }

  D3D12_RESOURCE_DESC b{};
  b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  b.Width = yuvReadbackBytes_;
  b.Height = 1;
  b.DepthOrArraySize = 1;
  b.MipLevels = 1;
  b.SampleDesc.Count = 1;
  b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

  D3D12_RESOURCE_DESC uav = b;
  uav.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  const auto dh = heapProps(D3D12_HEAP_TYPE_DEFAULT);
  HRESULT r = device_->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &uav,
                                               D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&yuv_));
  if (FAILED(r)) {
    error = hr("CreateCommittedResource (yuv)", r);
    return false;
  }
  const auto rh = heapProps(D3D12_HEAP_TYPE_READBACK);
  r = device_->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &b,
                                       D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                       IID_PPV_ARGS(&yuvReadback_));
  if (FAILED(r)) {
    error = hr("CreateCommittedResource (yuv readback)", r);
    return false;
  }
  yuvState_ = D3D12_RESOURCE_STATE_COMMON;

  // Root signature: t0 (colour SRV), u0 (packed output UAV), b0 (12 constants).
  D3D12_DESCRIPTOR_RANGE ranges[2]{};
  ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  ranges[0].NumDescriptors = 1;
  ranges[0].BaseShaderRegister = 0;
  ranges[0].OffsetInDescriptorsFromTableStart = 0;
  ranges[1] = ranges[0];
  ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;

  D3D12_ROOT_PARAMETER rp[3]{};
  rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  rp[0].DescriptorTable.NumDescriptorRanges = 1;
  rp[0].DescriptorTable.pDescriptorRanges = &ranges[0];
  rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  rp[1].DescriptorTable.NumDescriptorRanges = 1;
  rp[1].DescriptorTable.pDescriptorRanges = &ranges[1];
  rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp[2].Constants.ShaderRegister = 0;
  rp[2].Constants.Num32BitValues = 13;
  rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

  D3D12_ROOT_SIGNATURE_DESC rd{};
  rd.NumParameters = 3;
  rd.pParameters = rp;
  ComPtr<ID3DBlob> sig;
  ComPtr<ID3DBlob> sigError;
  r = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &sigError);
  if (FAILED(r)) {
    error = sigError ? std::string(static_cast<const char*>(sigError->GetBufferPointer()))
                     : hr("SerializeRootSignature", r);
    return false;
  }
  r = device_->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                   IID_PPV_ARGS(&yuvRoot_));
  if (FAILED(r)) {
    error = hr("CreateRootSignature (yuv)", r);
    return false;
  }

  const char* shader = yuvBits_ == 8 ? kYuv420Shader8 : kYuv420Shader;
  ComPtr<ID3DBlob> cs;
  ComPtr<ID3DBlob> csError;
  r = D3DCompile(shader, std::strlen(shader), "yuv420.hlsl", nullptr, nullptr, "main", "cs_5_0",
                 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &csError);
  if (FAILED(r)) {
    error = csError ? std::string(static_cast<const char*>(csError->GetBufferPointer()))
                    : hr("D3DCompile", r);
    return false;
  }
  D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
  pd.pRootSignature = yuvRoot_.Get();
  pd.CS.pShaderBytecode = cs->GetBufferPointer();
  pd.CS.BytecodeLength = cs->GetBufferSize();
  r = device_->CreateComputePipelineState(&pd, IID_PPV_ARGS(&yuvPso_));
  if (FAILED(r)) {
    error = hr("CreateComputePipelineState", r);
    return false;
  }

  D3D12_DESCRIPTOR_HEAP_DESC hd{};
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  hd.NumDescriptors = 2;
  hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  r = device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&yuvHeap_));
  if (FAILED(r)) {
    error = hr("CreateDescriptorHeap (yuv)", r);
    return false;
  }
  D3D12_CPU_DESCRIPTOR_HANDLE h = yuvHeap_->GetCPUDescriptorHandleForHeapStart();
  D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
  sd.Format = colorFormat_;
  sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  sd.Texture2D.MipLevels = 1;
  device_->CreateShaderResourceView(output_.Get(), &sd, h);
  const UINT inc =
      device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  h.ptr += inc;
  D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
  ud.Format = DXGI_FORMAT_UNKNOWN;
  ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  ud.Buffer.NumElements = UINT(yuvReadbackBytes_ / 4);
  ud.Buffer.StructureByteStride = 4;
  device_->CreateUnorderedAccessView(yuv_.Get(), nullptr, &ud, h);
  return true;
}

void Gpu::setYuvColor(const fg::ColorFormat& format) {
  if (yuvBits_ == 0) return;
  const fg::YuvQuant q = fg::yuvQuant(yuvBits_, format.fullRange);
  const fg::YuvCoefficients c = fg::yuvCoefficients(format.matrix);
  yuvParams_.kr = c.kr;
  yuvParams_.kg = c.kg;
  yuvParams_.kb = c.kb;
  yuvParams_.lumaOffset = q.lumaOutOffset;
  yuvParams_.lumaScale = q.lumaOutScale;
  yuvParams_.chromaOffset = q.chromaOutOffset;
  yuvParams_.chromaScale = q.chromaOutScale;
  yuvParams_.maxValue = float(q.maxValue);
  const bool rgb10Code = colorFormat_ == DXGI_FORMAT_R10G10B10A2_UNORM &&
                         std::getenv("VDLSSG_HDR_RGB10") != nullptr;
  const uint32_t transfer = rgb10Code ? 2u : uint32_t(format.transfer);
  yuvParams_.transfer = transfer;
  // The GPU YUV path (DLSS-G) reads back through kRgbToYuv420Shader, which uses shareParams_, not
  // yuvParams_. Refresh the transfer there too: it arrives with the frame, not with the device.
  shareParams_.transfer = transfer;
}

bool Gpu::createResample(std::string& error) {
  if (resamplePso_) return true;

  D3D12_DESCRIPTOR_RANGE ranges[2]{};
  ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  ranges[0].NumDescriptors = 1;
  ranges[0].BaseShaderRegister = 0;
  ranges[0].OffsetInDescriptorsFromTableStart = 0;
  ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
  ranges[1].NumDescriptors = 1;
  ranges[1].BaseShaderRegister = 0;
  ranges[1].OffsetInDescriptorsFromTableStart = 0;

  D3D12_ROOT_PARAMETER rp[3]{};
  rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  rp[0].DescriptorTable.NumDescriptorRanges = 1;
  rp[0].DescriptorTable.pDescriptorRanges = &ranges[0];
  rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  rp[1].DescriptorTable.NumDescriptorRanges = 1;
  rp[1].DescriptorTable.pDescriptorRanges = &ranges[1];
  rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp[2].Constants.ShaderRegister = 0;
  rp[2].Constants.Num32BitValues = 4;

  D3D12_ROOT_SIGNATURE_DESC rd{};
  rd.NumParameters = 3;
  rd.pParameters = rp;
  ComPtr<ID3DBlob> sig;
  ComPtr<ID3DBlob> sigError;
  HRESULT r = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &sigError);
  if (FAILED(r)) {
    error = sigError ? std::string(static_cast<const char*>(sigError->GetBufferPointer()))
                     : hr("SerializeRootSignature (resample)", r);
    return false;
  }
  r = device_->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                   IID_PPV_ARGS(&resampleRoot_));
  if (FAILED(r)) {
    error = hr("CreateRootSignature (resample)", r);
    return false;
  }

  ComPtr<ID3DBlob> cs;
  ComPtr<ID3DBlob> csError;
  r = D3DCompile(kResampleShader, std::strlen(kResampleShader), "resample.hlsl", nullptr, nullptr,
                 "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &csError);
  if (FAILED(r)) {
    error = csError ? std::string(static_cast<const char*>(csError->GetBufferPointer()))
                    : hr("D3DCompile (resample)", r);
    return false;
  }
  D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
  pd.pRootSignature = resampleRoot_.Get();
  pd.CS.pShaderBytecode = cs->GetBufferPointer();
  pd.CS.BytecodeLength = cs->GetBufferSize();
  r = device_->CreateComputePipelineState(&pd, IID_PPV_ARGS(&resamplePso_));
  if (FAILED(r)) {
    error = hr("CreateComputePipelineState (resample)", r);
    return false;
  }

  D3D12_DESCRIPTOR_HEAP_DESC hd{};
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  hd.NumDescriptors = 2;
  hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  r = device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&resampleHeap_));
  if (FAILED(r)) {
    error = hr("CreateDescriptorHeap (resample)", r);
    return false;
  }
  return true;
}

bool Gpu::enableResample(std::string& error) { return createResample(error); }

void Gpu::recordResample(ID3D12Resource* src, D3D12_RESOURCE_STATES& srcState, uint32_t srcWidth,
                         uint32_t srcHeight, ID3D12Resource* dst,
                         D3D12_RESOURCE_STATES& dstState, uint32_t dstWidth, uint32_t dstHeight) {
  if (!resamplePso_ || !src || !dst) return;
  transition(src, srcState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  transition(dst, dstState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

  const UINT stride = device_->GetDescriptorHandleIncrementSize(
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_CPU_DESCRIPTOR_HANDLE cpu = resampleHeap_->GetCPUDescriptorHandleForHeapStart();
  D3D12_GPU_DESCRIPTOR_HANDLE gpu = resampleHeap_->GetGPUDescriptorHandleForHeapStart();

  D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
  sd.Format = colorFormat_;
  sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  sd.Texture2D.MipLevels = 1;
  device_->CreateShaderResourceView(src, &sd, cpu);

  D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
  ud.Format = colorFormat_;
  ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  device_->CreateUnorderedAccessView(dst, nullptr, &ud, {cpu.ptr + stride});

  const ResampleParams p{srcWidth, srcHeight, dstWidth, dstHeight};
  resampleParams_ = p;

  list_->SetPipelineState(resamplePso_.Get());
  list_->SetComputeRootSignature(resampleRoot_.Get());
  ID3D12DescriptorHeap* heaps[] = {resampleHeap_.Get()};
  list_->SetDescriptorHeaps(1, heaps);
  list_->SetComputeRootDescriptorTable(0, gpu);
  list_->SetComputeRootDescriptorTable(1, {gpu.ptr + stride});
  list_->SetComputeRoot32BitConstants(2, 4, &resampleParams_, 0);
  // One thread per destination texel, in 8x8 tiles.
  list_->Dispatch((dstWidth + 7) / 8, (dstHeight + 7) / 8, 1);

  // The shader read the source and wrote the destination: both are now in the states above, and the
  // callers decide what to do next. A UAV barrier keeps the write visible to whatever follows.
  D3D12_RESOURCE_BARRIER ub{};
  ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  ub.UAV.pResource = dst;
  list_->ResourceBarrier(1, &ub);

  // Leave the destination readable rather than writable: every consumer reads it, and the frame
  // generator's evaluate copies from it (or an engine pass samples it).
  transition(dst, dstState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

bool Gpu::enableSuperResolution(uint32_t inWidth, uint32_t inHeight, uint32_t outWidth,
                                uint32_t outHeight, std::string& error) {
  if (srIn_) {
    if (inWidth == srInWidth_ && inHeight == srInHeight_ && outWidth == srOutWidth_ &&
        outHeight == srOutHeight_) {
      return true;
    }
    error = "super resolution targets are fixed for the GPU session lifetime";
    return false;
  }
  srInWidth_ = inWidth;
  srInHeight_ = inHeight;
  srOutWidth_ = outWidth;
  srOutHeight_ = outHeight;

  const auto dh = heapProps(D3D12_HEAP_TYPE_DEFAULT);

  // The planes are created in the state DLSS samples them in, so the session never has to move
  // them: an upload leaves the copy destination state behind, and a later transition out of it is
  // what the runtime rejects.
  D3D12_RESOURCE_DESC tex{};
  tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  tex.Width = inWidth;
  tex.Height = inHeight;
  tex.DepthOrArraySize = 1;
  tex.MipLevels = 1;
  tex.Format = colorFormat_;
  tex.SampleDesc.Count = 1;
  tex.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  tex.Flags = D3D12_RESOURCE_FLAG_NONE;
  HRESULT r;
  if (!srCreateTexture(tex, "sr colour input", srIn_, error)) return false;
  if (!createUpload(tex, srInUpload_, srInFootprint_, srInUploadBytes_, "sr input", error)) {
    return false;
  }

  // Depth and motion stay at the render size: DLSS SR expects them next to the colour input, not
  // at the size it upscales to. Motion vectors are in render pixels, which MVScale reports.
  D3D12_RESOURCE_DESC inDesc = tex;
  inDesc.Format = kDepthFormat;
  if (!srCreateTexture(inDesc, "sr depth", srDepth_, error)) return false;
  if (!createUpload(inDesc, srDepthUpload_, srDepthFootprint_, srDepthUploadBytes_, "sr depth",
                    error)) {
    return false;
  }
  inDesc.Format = kMotionFormat;
  if (!srCreateTexture(inDesc, "sr motion", srMotion_, error)) return false;
  if (!createUpload(inDesc, srMotionUpload_, srMotionFootprint_, srMotionUploadBytes_, "sr motion",
                    error)) {
    return false;
  }

  // The upscaled frame: RGBA16F with a UAV so the runtime writes it, and a readback buffer sized
  // for its own copyable footprint (the frame-sized one does not fit an arbitrary output size).
  D3D12_RESOURCE_DESC outDesc = tex;
  outDesc.Width = outWidth;
  outDesc.Height = outHeight;
  outDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  if (!srCreateTexture(outDesc, "sr output", srOut_, error)) return false;
  UINT rows = 0;
  UINT64 rowSize = 0;
  device_->GetCopyableFootprints(&outDesc, 0, 1, 0, &srOutFootprint_, &rows, &rowSize,
                                 &srReadbackBytes_);
  if (rows != outDesc.Height) {
    error = "GetCopyableFootprints returned an invalid sr output footprint";
    return false;
  }
  D3D12_RESOURCE_DESC rb{};
  rb.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  rb.Width = srReadbackBytes_;
  rb.Height = 1;
  rb.DepthOrArraySize = 1;
  rb.MipLevels = 1;
  rb.SampleDesc.Count = 1;
  rb.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  const auto rh = heapProps(D3D12_HEAP_TYPE_READBACK);
  r = device_->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &rb,
                                       D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                       IID_PPV_ARGS(&srReadback_));
  if (FAILED(r)) {
    error = hr("CreateCommittedResource (sr readback)", r);
    return false;
  }
  return createResample(error);
}

bool Gpu::srCreateTexture(const D3D12_RESOURCE_DESC& desc, const char* label,
                          ComPtr<ID3D12Resource>& out, std::string& error) {
  // Measured on this machine: an SR plane allocated from a plain (unshared) heap makes every
  // evaluate fail with NvAPI_D3D12_LaunchCuKernelChain status -1, while the same picture, sizes and
  // passes succeed when the planes sit in SHARED heaps -- which is what the standalone probe
  // (test/probe/srprobe.cpp, test/probe/t5.cpp) always used. NGX opens its inputs to register them
  // with the CUDA interop path, and a committed resource that was never shared cannot be opened.
  const auto dh = heapProps(D3D12_HEAP_TYPE_DEFAULT);
  HRESULT r = device_->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_SHARED, &desc,
                                               D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&out));
  if (FAILED(r)) {
    error = hr((std::string("CreateCommittedResource (") + label + ", shared)").c_str(), r);
    return false;
  }
  return true;
}

void Gpu::recordSrConstantInputs() {
  if (!srIn_) return;
  // Depth 0.5 everywhere (a plane at the middle of the frustum) and zero motion: the same neutral
  // field fillConstantInputs writes for the frame-sized pair, only once because nothing overwrites
  // these textures.
  {
    const uint32_t pitch = srDepthFootprint_.Footprint.RowPitch;
    void* mapped = nullptr;
    if (FAILED(srDepthUpload_->Map(0, nullptr, &mapped))) return;
    auto* row = reinterpret_cast<float*>(mapped);
    for (uint32_t x = 0; x < srInWidth_; ++x) row[x] = 0.5f;
    for (uint32_t y = 1; y < srInHeight_; ++y) {
      std::memcpy(reinterpret_cast<uint8_t*>(mapped) + size_t(y) * pitch, row,
                  size_t(srInWidth_) * sizeof(float));
    }
    srDepthUpload_->Unmap(0, nullptr);
  }
  {
    void* mapped = nullptr;
    if (FAILED(srMotionUpload_->Map(0, nullptr, &mapped))) return;
    std::memset(mapped, 0, size_t(srMotionFootprint_.Footprint.RowPitch) * srInHeight_);
    srMotionUpload_->Unmap(0, nullptr);
  }
  copyUploadToTexture(srDepthUpload_.Get(), srDepthFootprint_, srDepth_.Get(), srDepthState_);
  copyUploadToTexture(srMotionUpload_.Get(), srMotionFootprint_, srMotion_.Get(), srMotionState_);
  srConstantInputsCopied_ = true;
}

uint8_t* Gpu::mapSrDepth(std::string& error) {
  void* mapped = nullptr;
  const HRESULT r = srDepthUpload_->Map(0, nullptr, &mapped);
  if (FAILED(r)) {
    error = hr("sr depth Map", r);
    return nullptr;
  }
  return static_cast<uint8_t*>(mapped);
}

void Gpu::unmapSrDepth() { srDepthUpload_->Unmap(0, nullptr); }

uint8_t* Gpu::mapSrMotion(std::string& error) {
  void* mapped = nullptr;
  const HRESULT r = srMotionUpload_->Map(0, nullptr, &mapped);
  if (FAILED(r)) {
    error = hr("sr motion Map", r);
    return nullptr;
  }
  return static_cast<uint8_t*>(mapped);
}

void Gpu::unmapSrMotion() { srMotionUpload_->Unmap(0, nullptr); }

void Gpu::recordSrInputsFromUploads() {
  if (!srIn_) return;
  // The view path (upscale-only and sr_order 1 generated frames) uploads colour into srInUpload_ on
  // the CPU. Unlike the shared-device path it has no compute pass that writes srIn_ directly, so the
  // upload has to be copied onto the texture before the runtime samples it. Depth and motion ride
  // along: depth still holds its constant 0.5 from init, motion holds this frame's field when given.
  copyUploadToTexture(srInUpload_.Get(), srInFootprint_, srIn_.Get(), srInState_);
  copyUploadToTexture(srDepthUpload_.Get(), srDepthFootprint_, srDepth_.Get(), srDepthState_);
  copyUploadToTexture(srMotionUpload_.Get(), srMotionFootprint_, srMotion_.Get(), srMotionState_);
  srConstantInputsCopied_ = true;
}

void Gpu::recordSrInputFromColor() {
  if (!srIn_) return;
  const uint32_t w = srInWidth_ < width_ ? srInWidth_ : width_;
  const uint32_t h = srInHeight_ < height_ ? srInHeight_ : height_;
  D3D12_TEXTURE_COPY_LOCATION dst{};
  dst.pResource = srIn_.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  dst.SubresourceIndex = 0;
  D3D12_TEXTURE_COPY_LOCATION src{};
  src.pResource = color_.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.SubresourceIndex = 0;
  D3D12_BOX box{};
  box.left = 0;
  box.top = 0;
  box.front = 0;
  box.right = w;
  box.bottom = h;
  box.back = 1;

  transition(color_.Get(), colorState_, D3D12_RESOURCE_STATE_COPY_SOURCE);
  recordedSrWrite_ = D3D12_RESOURCE_STATE_COPY_DEST;
  list_->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
}

void Gpu::recordSrOutputToColor() {
  if (!srOut_) return;
  const uint32_t w = srOutWidth_ < width_ ? srOutWidth_ : width_;
  const uint32_t h = srOutHeight_ < height_ ? srOutHeight_ : height_;
  D3D12_TEXTURE_COPY_LOCATION dst{};
  dst.pResource = color_.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  dst.SubresourceIndex = 0;
  D3D12_TEXTURE_COPY_LOCATION src{};
  src.pResource = srOut_.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.SubresourceIndex = 0;
  D3D12_BOX box{};
  box.left = 0;
  box.top = 0;
  box.front = 0;
  box.right = w;
  box.bottom = h;
  box.back = 1;

  transition(srOut_.Get(), srOutState_, D3D12_RESOURCE_STATE_COPY_SOURCE);
  transition(color_.Get(), colorState_, D3D12_RESOURCE_STATE_COPY_DEST);
  list_->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
}

uint8_t* Gpu::mapSrIn(std::string& error) {
  void* mapped = nullptr;
  const HRESULT r = srInUpload_->Map(0, nullptr, &mapped);
  if (FAILED(r)) {
    error = hr("sr input Map", r);
    return nullptr;
  }
  return static_cast<uint8_t*>(mapped);
}

void Gpu::unmapSrIn() { srInUpload_->Unmap(0, nullptr); }

const uint8_t* Gpu::mapSrReadback(std::string& error) {
  void* mapped = nullptr;
  const HRESULT r = srReadback_->Map(0, nullptr, &mapped);
  if (FAILED(r)) {
    error = hr("sr readback Map", r);
    return nullptr;
  }
  return static_cast<const uint8_t*>(mapped);
}

void Gpu::unmapSrReadback() { srReadback_->Unmap(0, nullptr); }

const uint8_t* Gpu::mapOutputReadback(std::string& error) {
  return srOut_ ? mapSrReadback(error) : mapReadback(error);
}

void Gpu::unmapOutputReadback() {
  if (srOut_) {
    unmapSrReadback();
  } else {
    unmapReadback();
  }
}

void Gpu::recordColorToPassColor() {
  if (!srOut_) {
    // Without super resolution the engine's colour texture already is the pass colour.
    return;
  }
  D3D12_TEXTURE_COPY_LOCATION dst{};
  dst.pResource = srIn_.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  dst.SubresourceIndex = 0;
  D3D12_TEXTURE_COPY_LOCATION src{};
  src.pResource = color_.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.SubresourceIndex = 0;
  D3D12_BOX box{};
  box.left = 0;
  box.top = 0;
  box.front = 0;
  box.right = width_;
  box.bottom = height_;
  box.back = 1;

  transition(color_.Get(), colorState_, D3D12_RESOURCE_STATE_COPY_SOURCE);
  recordedSrWrite_ = D3D12_RESOURCE_STATE_COPY_DEST;
  list_->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);

  // The engine's output is at the source size, so stretch it to the SR target instead of leaving
  // the corners of the target untouched.
  recordResample(srIn_.Get(), srInState_, width_, height_, srOut_.Get(), srOutState_, srOutWidth_,
                 srOutHeight_);
}

void Gpu::recordSrInputToColor() {
  if (!srOut_) return;
  D3D12_TEXTURE_COPY_LOCATION dst{};
  dst.pResource = srIn_.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  dst.SubresourceIndex = 0;
  D3D12_TEXTURE_COPY_LOCATION src{};
  src.pResource = color_.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.SubresourceIndex = 0;
  D3D12_BOX box{};
  box.left = 0;
  box.top = 0;
  box.front = 0;
  box.right = width_;
  box.bottom = height_;
  box.back = 1;
  transition(color_.Get(), colorState_, D3D12_RESOURCE_STATE_COPY_SOURCE);
  recordedSrWrite_ = D3D12_RESOURCE_STATE_COPY_DEST;
  list_->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
}

// Same-device hand-off: the frame generator's device is the SR session's, so its colour texture is
// the SR output resource itself. No copy is involved and a stale/duplicated `srOut_` cannot be
// involved either: the caller drives the SR session's textures directly.
void Gpu::borrowSrOutput(ID3D12Resource* texture) {
  color_ = texture;
  colorState_ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
}

void Gpu::recordSrResultToColor() {
  if (!srOut_) return;
  D3D12_TEXTURE_COPY_LOCATION dst{};
  dst.pResource = color_.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  dst.SubresourceIndex = 0;
  D3D12_TEXTURE_COPY_LOCATION src{};
  src.pResource = srOut_.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.SubresourceIndex = 0;
  // The SR target is what the following pass works at, so the whole output texture comes back.
  D3D12_BOX box{};
  box.left = 0;
  box.top = 0;
  box.front = 0;
  box.right = srOutWidth_;
  box.bottom = srOutHeight_;
  box.back = 1;
  transition(srOut_.Get(), srOutState_, D3D12_RESOURCE_STATE_COPY_SOURCE);
  transition(color_.Get(), colorState_, D3D12_RESOURCE_STATE_COPY_DEST);
  list_->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
  transition(color_.Get(), colorState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

void Gpu::recordSrOutputProbe() {
  if (!srOut_) return;
  transition(srOut_.Get(), srOutState_, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION dst{};
  dst.pResource = srReadback_.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint = srOutFootprint_;
  D3D12_TEXTURE_COPY_LOCATION src{};
  src.pResource = srOut_.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.SubresourceIndex = 0;
  list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  // Return the output to a sampled state, as borrowSrOutput() leaves it on the zero-copy path, so the
  // next evaluate() sees the same starting state on both paths.
  transition(srOut_.Get(), srOutState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

bool Gpu::enableSharedTextures(const fg::ColorFormat& format, std::string& error) {
  if (shareInPso_) {
    setSharedColor(format);
    return true;
  }
  if (format.bits != 8 && format.bits != 10) {
    error = "shared bridge requires 8- or 10-bit 4:2:0 input";
    return false;
  }
  if (format.subW != 2 || format.subH != 2) {
    error = "shared bridge requires 4:2:0 input";
    return false;
  }
  shareBits_ = format.bits;
  setSharedColor(format);

  D3D12_DESCRIPTOR_RANGE ranges[2]{};
  ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  ranges[0].NumDescriptors = 2;
  ranges[0].BaseShaderRegister = 0;
  ranges[0].OffsetInDescriptorsFromTableStart = 0;
  ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
  ranges[1].NumDescriptors = 1;
  ranges[1].BaseShaderRegister = 0;
  ranges[1].OffsetInDescriptorsFromTableStart = 0;

  D3D12_ROOT_PARAMETER params[3]{};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[0].DescriptorTable.NumDescriptorRanges = 1;
  params[0].DescriptorTable.pDescriptorRanges = &ranges[0];
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[1].DescriptorTable.NumDescriptorRanges = 1;
  params[1].DescriptorTable.pDescriptorRanges = &ranges[1];
  params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[2].Constants.ShaderRegister = 0;
  params[2].Constants.Num32BitValues = 12;

  D3D12_ROOT_SIGNATURE_DESC rd{};
  rd.NumParameters = 3;
  rd.pParameters = params;
  rd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
  ComPtr<ID3DBlob> sig, err;
  HRESULT r = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
  if (FAILED(r)) {
    error = hr("D3D12SerializeRootSignature (shared)", r);
    return false;
  }
  r = device_->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                   IID_PPV_ARGS(&shareRoot_));
  if (FAILED(r)) {
    error = hr("CreateRootSignature (shared)", r);
    return false;
  }

  // YCbCr out: one SRV (the RGBA16F frame) and two UAVs (the luma and chroma planes), then the
  // same twelve constants the RGB path uses.
  D3D12_DESCRIPTOR_RANGE yuvRanges[2]{};
  yuvRanges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  yuvRanges[0].NumDescriptors = 1;
  yuvRanges[0].BaseShaderRegister = 0;
  yuvRanges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
  yuvRanges[1].NumDescriptors = 2;
  yuvRanges[1].BaseShaderRegister = 0;

  D3D12_ROOT_PARAMETER yuvParams[3]{};
  yuvParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  yuvParams[0].DescriptorTable.NumDescriptorRanges = 1;
  yuvParams[0].DescriptorTable.pDescriptorRanges = &yuvRanges[0];
  yuvParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  yuvParams[1].DescriptorTable.NumDescriptorRanges = 1;
  yuvParams[1].DescriptorTable.pDescriptorRanges = &yuvRanges[1];
  yuvParams[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  yuvParams[2].Constants.ShaderRegister = 0;
  yuvParams[2].Constants.Num32BitValues = 13;

  D3D12_ROOT_SIGNATURE_DESC yuvRd{};
  yuvRd.NumParameters = 3;
  yuvRd.pParameters = yuvParams;
  yuvRd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
  {
    ComPtr<ID3DBlob> yuvSig, yuvErr;
    const HRESULT yr = D3D12SerializeRootSignature(&yuvRd, D3D_ROOT_SIGNATURE_VERSION_1, &yuvSig,
                                                   &yuvErr);
    if (FAILED(yr)) {
      error = hr("D3D12SerializeRootSignature (shared yuv)", yr);
      return false;
    }
    const HRESULT cr = device_->CreateRootSignature(0, yuvSig->GetBufferPointer(),
                                                    yuvSig->GetBufferSize(),
                                                    IID_PPV_ARGS(&shareYuvRoot_));
    if (FAILED(cr)) {
      error = hr("CreateRootSignature (shared yuv)", cr);
      return false;
    }
  }

  auto makePso = [&](const char* source, const char* label, ComPtr<ID3D12PipelineState>& pso,
                     ID3D12RootSignature* root) {
    ComPtr<ID3DBlob> code, compileErr;
    HRESULT cr = D3DCompile(source, strlen(source), label, nullptr, nullptr, "main", "cs_5_0",
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &compileErr);
    if (FAILED(cr)) {
      error = std::string(label) + ": " +
              (compileErr ? static_cast<const char*>(compileErr->GetBufferPointer()) : "compile failed");
      return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root;
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    HRESULT pr = device_->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso));
    if (FAILED(pr)) {
      error = hr(label, pr);
      return false;
    }
    return true;
  };
  if (!makePso(kYuvToRgbShader, "kYuvToRgbShader", shareInPso_, shareRoot_.Get())) return false;
  if (!makePso(kRgbToSharedShader, "kRgbToSharedShader", shareOutPso_, shareRoot_.Get())) return false;
  if (!makePso(kLumaShader, "kLumaShader", shareLumaPso_, shareRoot_.Get())) return false;
  if (!makePso(kCutDiffShader, "kCutDiffShader", shareCutPso_, shareRoot_.Get())) return false;
  if (!makePso(kRgbToYuv420Shader, "kRgbToYuv420Shader", shareOutYuvPso_, shareYuvRoot_.Get()))
    return false;

  D3D12_DESCRIPTOR_HEAP_DESC hd{};
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  hd.NumDescriptors = 3;
  hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  r = device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&shareHeap_));
  if (FAILED(r)) {
    error = hr("CreateDescriptorHeap (shared)", r);
    return false;
  }

  // 16x16 tile grid for the scene-cut probe; 256 floats is a single mapped read per pair.
  D3D12_RESOURCE_DESC dd{};
  dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  dd.Width = 16;
  dd.Height = 16;
  dd.DepthOrArraySize = 1;
  dd.MipLevels = 1;
  dd.Format = DXGI_FORMAT_R32_FLOAT;
  dd.SampleDesc.Count = 1;
  dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  D3D12_HEAP_PROPERTIES dp = heapProps(D3D12_HEAP_TYPE_DEFAULT);
  r = device_->CreateCommittedResource(&dp, D3D12_HEAP_FLAG_NONE, &dd,
                                       D3D12_RESOURCE_STATE_COMMON, nullptr,
                                       IID_PPV_ARGS(&diffTex_));
  if (FAILED(r)) {
    error = hr("CreateCommittedResource (diff texture)", r);
    return false;
  }
  D3D12_RESOURCE_DESC rb{};
  rb.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  rb.Width = 16 * 256;
  rb.Height = 1;
  rb.DepthOrArraySize = 1;
  rb.MipLevels = 1;
  rb.Format = DXGI_FORMAT_UNKNOWN;
  rb.SampleDesc.Count = 1;
  rb.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  D3D12_HEAP_PROPERTIES rp = heapProps(D3D12_HEAP_TYPE_READBACK);
  r = device_->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &rb,
                                       D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                       IID_PPV_ARGS(&diffReadback_));
  if (FAILED(r)) {
    error = hr("CreateCommittedResource (diff readback)", r);
    return false;
  }
  return true;
}

void Gpu::setSharedColor(const fg::ColorFormat& format) {
  if (shareBits_ == 0) return;
  const fg::YuvQuant q = fg::yuvQuant(shareBits_, format.fullRange);
  const fg::YuvCoefficients c = fg::yuvCoefficients(format.matrix);
  shareParams_.width = width_;
  shareParams_.height = height_;
  shareParams_.chromaWidth = width_ / 2;
  shareParams_.chromaHeight = height_ / 2;
  // The shader divides by an output scale: (sample - offset) / scale maps back to [0,1] / [-0.5,0.5].
  shareParams_.lumaOffset = q.lumaOutOffset;
  shareParams_.lumaScale = q.lumaOutScale;
  shareParams_.chromaOffset = q.chromaOutOffset;
  shareParams_.chromaScale = q.chromaOutScale;
  shareParams_.kr = c.kr;
  shareParams_.kg = c.kg;
  shareParams_.kb = c.kb;
  shareParams_.maxValue = float((1u << shareBits_) - 1);
  shareParams_.transfer = uint32_t(format.transfer);
}

bool Gpu::openSharedInput(void* handle, int slot, std::string& error) {
  if (!device_ || !handle || slot < 0 || slot > 1) {
    error = "invalid shared input handle";
    return false;
  }
  auto cached = shareInputCache_.find(handle);
  if (cached != shareInputCache_.end()) {
    shareIn_[slot] = cached->second;
    shareInState_[slot] = D3D12_RESOURCE_STATE_COMMON;
    return true;
  }
  ComPtr<ID3D12Resource> res;
  const HRESULT r = device_->OpenSharedHandle(static_cast<HANDLE>(handle), IID_PPV_ARGS(&res));
  if (FAILED(r)) {
    error = hr("OpenSharedHandle (input)", r);
    return false;
  }
  shareInputCache_.emplace(handle, res);
  shareIn_[slot] = res;
  shareInState_[slot] = D3D12_RESOURCE_STATE_COMMON;
  return true;
}

bool Gpu::openSharedOutput(void* handle, std::string& error) {
  if (!device_ || !handle) {
    error = "invalid shared output handle";
    return false;
  }
  auto cached = shareOutputCache_.find(handle);
  if (cached != shareOutputCache_.end()) {
    shareOut_ = cached->second;
    shareOutState_ = D3D12_RESOURCE_STATE_COMMON;
    return true;
  }
  ComPtr<ID3D12Resource> res;
  const HRESULT r = device_->OpenSharedHandle(static_cast<HANDLE>(handle), IID_PPV_ARGS(&res));
  if (FAILED(r)) {
    error = hr("OpenSharedHandle (output)", r);
    return false;
  }
  shareOutputCache_.emplace(handle, res);
  shareOut_ = res;
  shareOutState_ = D3D12_RESOURCE_STATE_COMMON;
  const D3D12_RESOURCE_DESC desc = res->GetDesc();
  shareOutIsYuv_ =
      desc.Format == DXGI_FORMAT_NV12 || desc.Format == DXGI_FORMAT_P010 ||
      desc.Format == DXGI_FORMAT_NV11;
  if (!quiet)
    std::fprintf(stderr, "[vdlssg] openSharedOutput handle=%p res=%p flags=0x%x format=%u\n",
                 handle, static_cast<void*>(res.Get()), static_cast<unsigned>(desc.Flags),
                 static_cast<unsigned>(desc.Format));
  return true;
}

bool Gpu::copySharedInputToOutputs(void* in, const std::vector<void*>& outs,
                                   std::string& error) {
  if (!list_ || outs.empty()) {
    error = "duplicate copy needs a recording list and at least one output";
    return false;
  }
  if (!openSharedInput(in, 0, error)) return false;
  transition(shareIn_[0].Get(), shareInState_[0], D3D12_RESOURCE_STATE_COPY_SOURCE);
  for (void* handle : outs) {
    if (!openSharedOutput(handle, error)) return false;
    transition(shareOut_.Get(), shareOutState_, D3D12_RESOURCE_STATE_COPY_DEST);
    list_->CopyResource(shareOut_.Get(), shareIn_[0].Get());
    transition(shareOut_.Get(), shareOutState_, D3D12_RESOURCE_STATE_COMMON);
  }
  transition(shareIn_[0].Get(), shareInState_[0], D3D12_RESOURCE_STATE_COMMON);
  return true;
}

void Gpu::recordConvertInput(int slot) {
  if (!shareInPso_ || slot < 0 || slot > 1 || !shareIn_[slot]) return;
  // SR mode: the shared frame is converted into this pass's super resolution input, so for an SR
  // session the frame family around it is never involved.
  ID3D12Resource* colorTex = srIn_ ? srIn_.Get() : color_.Get();
  D3D12_RESOURCE_STATES& colorTracked = srIn_ ? srInState_ : colorState_;
  const uint32_t dstWidth = srIn_ ? srInWidth_ : width_;
  const uint32_t dstHeight = srIn_ ? srInHeight_ : height_;
  transition(shareIn_[slot].Get(), shareInState_[slot],
             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  transition(colorTex, colorTracked, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

  ID3D12DescriptorHeap* heaps[] = {shareHeap_.Get()};
  list_->SetDescriptorHeaps(1, heaps);
  list_->SetComputeRootSignature(shareRoot_.Get());
  list_->SetPipelineState(shareInPso_.Get());

  const bool eight = shareBits_ == 8;
  const UINT inc =
      device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_CPU_DESCRIPTOR_HANDLE h = shareHeap_->GetCPUDescriptorHandleForHeapStart();
  D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
  sd.Format = eight ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R16_UNORM;
  sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  sd.Texture2D.MipLevels = 1;
  sd.Texture2D.PlaneSlice = 0;
  device_->CreateShaderResourceView(shareIn_[slot].Get(), &sd, h);
  h.ptr += inc;
  sd.Format = eight ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R16G16_UNORM;
  sd.Texture2D.PlaneSlice = 1;
  device_->CreateShaderResourceView(shareIn_[slot].Get(), &sd, h);
  h.ptr += inc;
  D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
  ud.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  ud.Texture2D.MipSlice = 0;
  device_->CreateUnorderedAccessView(colorTex, nullptr, &ud, h);

  ShareParams params = shareParams_;
  params.width = dstWidth;
  params.height = dstHeight;
  params.chromaWidth = dstWidth / 2;
  params.chromaHeight = dstHeight / 2;

  D3D12_GPU_DESCRIPTOR_HANDLE g = shareHeap_->GetGPUDescriptorHandleForHeapStart();
  list_->SetComputeRootDescriptorTable(0, g);
  g.ptr += 2 * inc;
  list_->SetComputeRootDescriptorTable(1, g);
  list_->SetComputeRoot32BitConstants(2, 13, &params, 0);
  list_->Dispatch((dstWidth + 7) / 8, (dstHeight + 7) / 8, 1);

  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  barrier.UAV.pResource = colorTex;
  list_->ResourceBarrier(1, &barrier);
  transition(colorTex, colorTracked, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  transition(shareIn_[slot].Get(), shareInState_[slot], D3D12_RESOURCE_STATE_COMMON);
}

void Gpu::recordConvertOutput() {
  if (!shareOutPso_ || !shareOut_) return;
  // SR session: the upscaled frame is converted, and the shared frame holds the SR output size.
  ID3D12Resource* srcTex = srOut_ ? srOut_.Get() : output_.Get();
  D3D12_RESOURCE_STATES& srcState = srOut_ ? srOutState_ : outputState_;
  const uint32_t frameWidth = srOut_ ? srOutWidth_ : width_;
  const uint32_t frameHeight = srOut_ ? srOutHeight_ : height_;
  // YCbCr out: write the finished planes ourselves and copy them into the shared frame. The video
  // processor is not used at all here, so the filter's copy of the frame is all that is left.
  if (shareOutIsYuv_) {
    const bool tenBit = shareBits_ == 10;
    const uint32_t cw = (frameWidth + 1) / 2;
    const uint32_t ch = (frameHeight + 1) / 2;
    bool stale = !yuvOutY_ || !yuvOutUV_;
    if (!stale) {
      const D3D12_RESOURCE_DESC d = yuvOutY_->GetDesc();
      stale = d.Width != frameWidth || d.Height != frameHeight;
    }
    if (stale) {
      yuvOutY_.Reset();
      yuvOutUV_.Reset();
      yuvOutYState_ = D3D12_RESOURCE_STATE_COMMON;
      yuvOutUVState_ = D3D12_RESOURCE_STATE_COMMON;
      const auto make = [&](uint32_t w, uint32_t h, DXGI_FORMAT fmt,
                            ComPtr<ID3D12Resource>& out) {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = fmt;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const auto hp = heapProps(D3D12_HEAP_TYPE_DEFAULT);
        return device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                                D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                IID_PPV_ARGS(&out));
      };
      HRESULT yr = make(frameWidth, frameHeight,
                        tenBit ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM, yuvOutY_);
      HRESULT ur = yr;
      if (SUCCEEDED(yr)) {
        ur = make(cw, ch, tenBit ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM,
                  yuvOutUV_);
      }
      if (FAILED(yr) || FAILED(ur)) {
        std::fprintf(stderr, "[vdlssg] yuv plane create failed 0x%08lx\n",
                     static_cast<unsigned long>(FAILED(yr) ? yr : ur));
        return;
      }
    }

    transition(srcTex, srcState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(yuvOutY_.Get(), yuvOutYState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(yuvOutUV_.Get(), yuvOutUVState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    ID3D12DescriptorHeap* heaps[] = {shareHeap_.Get()};
    list_->SetDescriptorHeaps(1, heaps);
    list_->SetComputeRootSignature(shareYuvRoot_.Get());
    list_->SetPipelineState(shareOutYuvPso_.Get());

    const UINT inc =
        device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE h = shareHeap_->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    device_->CreateShaderResourceView(srcTex, &sd, h);
    h.ptr += inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = tenBit ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    ud.Texture2D.MipSlice = 0;
    device_->CreateUnorderedAccessView(yuvOutY_.Get(), nullptr, &ud, h);
    h.ptr += inc;
    ud.Format = tenBit ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    device_->CreateUnorderedAccessView(yuvOutUV_.Get(), nullptr, &ud, h);

    D3D12_GPU_DESCRIPTOR_HANDLE g = shareHeap_->GetGPUDescriptorHandleForHeapStart();
    list_->SetComputeRootDescriptorTable(0, g);
    g.ptr += inc;
    list_->SetComputeRootDescriptorTable(1, g);
    list_->SetComputeRoot32BitConstants(2, 13, &shareParams_, 0);
    list_->Dispatch((cw + 7) / 8, (ch + 7) / 8, 1);

    D3D12_RESOURCE_BARRIER uav[2]{};
    uav[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uav[0].UAV.pResource = yuvOutY_.Get();
    uav[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uav[1].UAV.pResource = yuvOutUV_.Get();
    list_->ResourceBarrier(2, uav);

    if (std::getenv("VDLSSG_YUV_CLEAR")) {
      // Probe: fill both planes with a constant instead of the shader result, to tell a broken
      // compute pass apart from a broken copy into the shared frame.
      D3D12_CPU_DESCRIPTOR_HANDLE cy = shareHeap_->GetCPUDescriptorHandleForHeapStart();
      cy.ptr += inc;
      D3D12_CPU_DESCRIPTOR_HANDLE cuv = cy;
      cuv.ptr += inc;
      D3D12_GPU_DESCRIPTOR_HANDLE gy = shareHeap_->GetGPUDescriptorHandleForHeapStart();
      gy.ptr += inc;
      D3D12_GPU_DESCRIPTOR_HANDLE guv = gy;
      guv.ptr += inc;
      const float fill[4] = {0.5f, 0.5f, 0.5f, 0.5f};
      list_->ClearUnorderedAccessViewFloat(gy, cy, yuvOutY_.Get(), fill, 0, nullptr);
      list_->ClearUnorderedAccessViewFloat(guv, cuv, yuvOutUV_.Get(), fill, 0, nullptr);
    }

    transition(yuvOutY_.Get(), yuvOutYState_, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(yuvOutUV_.Get(), yuvOutUVState_, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(shareOut_.Get(), shareOutState_, D3D12_RESOURCE_STATE_COPY_DEST);

    // Subresource index 1 is plane 1: the luma and chroma planes of NV12/P010 are separate
    // subresources, so each copy targets its own index.
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = shareOut_.Get();
    src.pResource = yuvOutY_.Get();
    src.SubresourceIndex = 0;
    dst.SubresourceIndex = 0;
    list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    src.pResource = yuvOutUV_.Get();
    dst.SubresourceIndex = 1;
    list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

    transition(shareOut_.Get(), shareOutState_, D3D12_RESOURCE_STATE_COMMON);
    transition(yuvOutY_.Get(), yuvOutYState_, D3D12_RESOURCE_STATE_COMMON);
    transition(yuvOutUV_.Get(), yuvOutUVState_, D3D12_RESOURCE_STATE_COMMON);
    if (!gYuvOutReported && !quiet) {
      gYuvOutReported = true;
      std::fprintf(stderr,
                   "[vdlssg] yuv out %ux%u chroma %ux%u tenBit=%d maxValue=%.1f "
                   "luma=(%.1f+%.1f) chroma=(%.1f+%.1f)\n",
                   width_, height_, cw, ch, tenBit ? 1 : 0, shareParams_.maxValue,
                   shareParams_.lumaOffset, shareParams_.lumaScale,
                   shareParams_.chromaOffset, shareParams_.chromaScale);
    }
    drainDebugMessages("convertOutput");
    mark(3);
    return;
  }
  // 实验：把转换结果先写进本地纹理，再整体 CopyResource 到共享纹理，
  // 用来验证"共享纹理上直接开 UAV 做 dispatch"是否是那 5ms 的根因。
  const bool useLocal = std::getenv("VDLSSG_CONV_LOCAL") != nullptr;
  // Re-create the local texture when the output size changes (resolution switch mid-session).
  bool localStale = !outLocal_;
  if (useLocal && !localStale) {
    const D3D12_RESOURCE_DESC o = output_->GetDesc();
    const D3D12_RESOURCE_DESC l = outLocal_->GetDesc();
    localStale = l.Width != o.Width || l.Height != o.Height;
  }
  if (useLocal && localStale) {
    outLocal_.Reset();
    outLocalState_ = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_DESC ld = output_->GetDesc();
    ld.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    ld.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const auto lh = heapProps(D3D12_HEAP_TYPE_DEFAULT);
    const HRESULT lr = device_->CreateCommittedResource(
        &lh, D3D12_HEAP_FLAG_NONE, &ld, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(&outLocal_));
    if (FAILED(lr)) {
      std::fprintf(stderr, "[vdlssg] outLocal create failed 0x%08lx\n",
                   static_cast<unsigned long>(lr));
      return;
    }
  }
  ID3D12Resource* dst = useLocal ? outLocal_.Get() : shareOut_.Get();
  D3D12_RESOURCE_STATES& dstState = useLocal ? outLocalState_ : shareOutState_;
  const bool probe = std::getenv("VDLSSG_CONVPROBE") != nullptr;
  const auto t0 = std::chrono::steady_clock::now();
  transition(srcTex, srcState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  transition(dst, dstState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  const auto t1 = std::chrono::steady_clock::now();

  ID3D12DescriptorHeap* heaps[] = {shareHeap_.Get()};
  list_->SetDescriptorHeaps(1, heaps);
  list_->SetComputeRootSignature(shareRoot_.Get());
  list_->SetPipelineState(shareOutPso_.Get());

  const UINT inc =
      device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_CPU_DESCRIPTOR_HANDLE h = shareHeap_->GetCPUDescriptorHandleForHeapStart();
  D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
  sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  sd.Texture2D.MipLevels = 1;
  device_->CreateShaderResourceView(srcTex, &sd, h);
  const auto t2 = std::chrono::steady_clock::now();
  h.ptr += 2 * inc;
  D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
  ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  ud.Texture2D.MipSlice = 0;
  device_->CreateUnorderedAccessView(dst, nullptr, &ud, h);
  const auto t3 = std::chrono::steady_clock::now();
  std::fprintf(stderr, "[vdlssg] convertOutput share=%p local=%d\n",
               static_cast<void*>(shareOut_.Get()), (int)useLocal);

  D3D12_GPU_DESCRIPTOR_HANDLE g = shareHeap_->GetGPUDescriptorHandleForHeapStart();
  list_->SetComputeRootDescriptorTable(0, g);
  const auto c2 = std::chrono::steady_clock::now();
  g.ptr += 2 * inc;
  list_->SetComputeRootDescriptorTable(1, g);
  const auto c3 = std::chrono::steady_clock::now();
  ShareParams outParams = shareParams_;
  outParams.width = frameWidth;
  outParams.height = frameHeight;
  outParams.chromaWidth = frameWidth / 2;
  outParams.chromaHeight = frameHeight / 2;
  list_->SetComputeRoot32BitConstants(2, 12, &outParams, 0);
  const auto c1 = std::chrono::steady_clock::now();
  const auto t3a = c3;
  list_->Dispatch((frameWidth + 7) / 8, (frameHeight + 7) / 8, 1);
  const auto t3a2 = std::chrono::steady_clock::now();

  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  barrier.UAV.pResource = dst;
  list_->ResourceBarrier(1, &barrier);
  const auto t3b = std::chrono::steady_clock::now();
  if (useLocal) {
    // 本地纹理写完后整体拷到共享纹理：共享侧只剩 COPY_DEST → COMMON。
    transition(dst, dstState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (!std::getenv("VDLSSG_CONV_NOWRITE")) {
      transition(shareOut_.Get(), shareOutState_, D3D12_RESOURCE_STATE_COPY_DEST);
      list_->CopyResource(shareOut_.Get(), dst);
      transition(shareOut_.Get(), shareOutState_, D3D12_RESOURCE_STATE_COMMON);
    }
    transition(dst, dstState, D3D12_RESOURCE_STATE_COMMON);
  } else {
    transition(dst, dstState, D3D12_RESOURCE_STATE_COMMON);
  }
  mark(3); // capture path: gpu copyMs/totalMs then include the convert
  if (probe) {
    const auto t4 = std::chrono::steady_clock::now();
    const auto ms = [](std::chrono::steady_clock::time_point a,
                       std::chrono::steady_clock::time_point b) {
      return std::chrono::duration<double, std::milli>(b - a).count();
    };
    std::fprintf(stderr,
                 "[vdlssg] convOut probe trans=%.2f srv=%.2f uav=%.2f c32=%.2f t0=%.2f "
                 "t1=%.2f dispatch=%.2f barrier=%.2f back=%.2f\n",
                 ms(t0, t1), ms(t1, t2), ms(t2, t3), ms(t3, c1), ms(c1, c2), ms(c2, c3),
                 ms(c3, t3a2), ms(t3a2, t3b), ms(t3b, t4));
  }
}

void Gpu::recordLuma(int slot, ID3D12Resource* dst) {
  if (!shareLumaPso_ || slot < 0 || slot > 1 || !shareIn_[slot] || !dst) return;
  transition(shareIn_[slot].Get(), shareInState_[slot],
             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  // NVOF registers its input in COMMON and leaves it there; every call starts and ends COMMON.
  D3D12_RESOURCE_STATES dstState = D3D12_RESOURCE_STATE_COMMON;
  transition(dst, dstState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

  ID3D12DescriptorHeap* heaps[] = {shareHeap_.Get()};
  list_->SetDescriptorHeaps(1, heaps);
  list_->SetComputeRootSignature(shareRoot_.Get());
  list_->SetPipelineState(shareLumaPso_.Get());

  const UINT inc =
      device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_CPU_DESCRIPTOR_HANDLE h = shareHeap_->GetCPUDescriptorHandleForHeapStart();
  D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
  sd.Format = shareBits_ == 8 ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R16_UNORM;
  sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  sd.Texture2D.MipLevels = 1;
  sd.Texture2D.PlaneSlice = 0;
  device_->CreateShaderResourceView(shareIn_[slot].Get(), &sd, h);
  h.ptr += 2 * inc;
  D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
  ud.Format = DXGI_FORMAT_R8_UNORM;
  ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  ud.Texture2D.MipSlice = 0;
  device_->CreateUnorderedAccessView(dst, nullptr, &ud, h);

  D3D12_GPU_DESCRIPTOR_HANDLE g = shareHeap_->GetGPUDescriptorHandleForHeapStart();
  list_->SetComputeRootDescriptorTable(0, g);
  g.ptr += 2 * inc;
  list_->SetComputeRootDescriptorTable(1, g);
  list_->SetComputeRoot32BitConstants(2, 12, &shareParams_, 0);
  list_->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);

  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  barrier.UAV.pResource = dst;
  list_->ResourceBarrier(1, &barrier);
  transition(dst, dstState, D3D12_RESOURCE_STATE_COMMON);
  transition(shareIn_[slot].Get(), shareInState_[slot], D3D12_RESOURCE_STATE_COMMON);
}

bool Gpu::enableLumaFromColor(std::string& error) {
  if (lumaFromColorPso_) return true;
  // Two descriptor tables: one SRV (the colour texture) and one UAV (NVOF's grayscale input).
  D3D12_DESCRIPTOR_RANGE srv{};
  srv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  srv.NumDescriptors = 1;
  srv.BaseShaderRegister = 0;
  D3D12_DESCRIPTOR_RANGE uav{};
  uav.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
  uav.NumDescriptors = 1;
  uav.BaseShaderRegister = 0;

  D3D12_ROOT_PARAMETER params[2]{};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[0].DescriptorTable.NumDescriptorRanges = 1;
  params[0].DescriptorTable.pDescriptorRanges = &srv;
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[1].DescriptorTable.NumDescriptorRanges = 1;
  params[1].DescriptorTable.pDescriptorRanges = &uav;

  D3D12_ROOT_SIGNATURE_DESC rd{};
  rd.NumParameters = 2;
  rd.pParameters = params;
  ComPtr<ID3DBlob> sig, sigError;
  HRESULT r = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &sigError);
  if (FAILED(r)) {
    error = hr("D3D12SerializeRootSignature (luma)", r);
    return false;
  }
  r = device_->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                   IID_PPV_ARGS(&lumaFromColorRoot_));
  if (FAILED(r)) {
    error = hr("CreateRootSignature (luma)", r);
    return false;
  }

  ComPtr<ID3DBlob> code, compileError;
  const HRESULT cr = D3DCompile(kRgbToLumaShader, strlen(kRgbToLumaShader), "kRgbToLumaShader",
                                nullptr, nullptr, "main", "cs_5_0",
                                D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &compileError);
  if (FAILED(cr)) {
    error = std::string("kRgbToLumaShader: ") +
            (compileError ? static_cast<const char*>(compileError->GetBufferPointer())
                          : "compile failed");
    return false;
  }
  D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
  pd.pRootSignature = lumaFromColorRoot_.Get();
  pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
  if (FAILED(device_->CreateComputePipelineState(&pd, IID_PPV_ARGS(&lumaFromColorPso_)))) {
    error = "CreateComputePipelineState (luma) failed";
    return false;
  }

  D3D12_DESCRIPTOR_HEAP_DESC hd{};
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  hd.NumDescriptors = 2;
  hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  if (FAILED(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&lumaFromColorHeap_)))) {
    error = "CreateDescriptorHeap (luma) failed";
    return false;
  }
  return true;
}

void Gpu::recordLumaFromColor(ID3D12Resource* dst) {
  if (!lumaFromColorPso_ || !dst) return;
  // NVOF owns its input texture and expects it in COMMON before and after the dispatch.
  D3D12_RESOURCE_STATES dstState = D3D12_RESOURCE_STATE_COMMON;
  transition(color_.Get(), colorState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  transition(dst, dstState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

  ID3D12DescriptorHeap* heaps[] = {lumaFromColorHeap_.Get()};
  list_->SetDescriptorHeaps(1, heaps);
  list_->SetComputeRootSignature(lumaFromColorRoot_.Get());
  list_->SetPipelineState(lumaFromColorPso_.Get());

  const UINT inc =
      device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_CPU_DESCRIPTOR_HANDLE h = lumaFromColorHeap_->GetCPUDescriptorHandleForHeapStart();
  D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
  sd.Format = colorFormat_;
  sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  sd.Texture2D.MipLevels = 1;
  device_->CreateShaderResourceView(color_.Get(), &sd, h);
  h.ptr += inc;
  D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
  ud.Format = DXGI_FORMAT_R8_UNORM;
  ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  device_->CreateUnorderedAccessView(dst, nullptr, &ud, h);

  D3D12_GPU_DESCRIPTOR_HANDLE g = lumaFromColorHeap_->GetGPUDescriptorHandleForHeapStart();
  list_->SetComputeRootDescriptorTable(0, g);
  g.ptr += inc;
  list_->SetComputeRootDescriptorTable(1, g);
  list_->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);

  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  barrier.UAV.pResource = dst;
  list_->ResourceBarrier(1, &barrier);
  transition(dst, dstState, D3D12_RESOURCE_STATE_COMMON);
  transition(color_.Get(), colorState_, D3D12_RESOURCE_STATE_COMMON);
}

void Gpu::recordCopyCommon(ID3D12Resource* dst, ID3D12Resource* src) {
  if (!dst || !src) return;
  // Both handles belong to the caller (NVOF's luma slots), which keep them in COMMON.
  D3D12_RESOURCE_STATES dstState = D3D12_RESOURCE_STATE_COMMON;
  D3D12_RESOURCE_STATES srcState = D3D12_RESOURCE_STATE_COMMON;
  transition(src, srcState, D3D12_RESOURCE_STATE_COPY_SOURCE);
  transition(dst, dstState, D3D12_RESOURCE_STATE_COPY_DEST);
  list_->CopyResource(dst, src);
  transition(src, srcState, D3D12_RESOURCE_STATE_COMMON);
  transition(dst, dstState, D3D12_RESOURCE_STATE_COMMON);
}

void Gpu::recordLumaDiff() {
  if (!shareCutPso_ || !shareIn_[0] || !shareIn_[1] || !diffTex_ || !diffReadback_) return;
  transition(shareIn_[0].Get(), shareInState_[0],
             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  transition(shareIn_[1].Get(), shareInState_[1],
             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  transition(diffTex_.Get(), diffState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

  ID3D12DescriptorHeap* heaps[] = {shareHeap_.Get()};
  list_->SetDescriptorHeaps(1, heaps);
  list_->SetComputeRootSignature(shareRoot_.Get());
  list_->SetPipelineState(shareCutPso_.Get());

  const UINT inc =
      device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_CPU_DESCRIPTOR_HANDLE h = shareHeap_->GetCPUDescriptorHandleForHeapStart();
  D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
  sd.Format = shareBits_ == 8 ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R16_UNORM;
  sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  sd.Texture2D.MipLevels = 1;
  sd.Texture2D.PlaneSlice = 0;
  device_->CreateShaderResourceView(shareIn_[0].Get(), &sd, h);
  h.ptr += inc;
  device_->CreateShaderResourceView(shareIn_[1].Get(), &sd, h);
  h.ptr += inc;
  D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
  ud.Format = DXGI_FORMAT_R32_FLOAT;
  ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  device_->CreateUnorderedAccessView(diffTex_.Get(), nullptr, &ud, h);

  D3D12_GPU_DESCRIPTOR_HANDLE g = shareHeap_->GetGPUDescriptorHandleForHeapStart();
  list_->SetComputeRootDescriptorTable(0, g);
  g.ptr += 2 * inc;
  list_->SetComputeRootDescriptorTable(1, g);
  list_->SetComputeRoot32BitConstants(2, 12, &shareParams_, 0);
  list_->Dispatch(4, 4, 1);

  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  barrier.UAV.pResource = diffTex_.Get();
  list_->ResourceBarrier(1, &barrier);
  transition(diffTex_.Get(), diffState_, D3D12_RESOURCE_STATE_COPY_SOURCE);

  D3D12_TEXTURE_COPY_LOCATION dst{};
  dst.pResource = diffReadback_.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32_FLOAT;
  dst.PlacedFootprint.Footprint.Width = 16;
  dst.PlacedFootprint.Footprint.Height = 16;
  dst.PlacedFootprint.Footprint.Depth = 1;
  dst.PlacedFootprint.Footprint.RowPitch = 256;
  D3D12_TEXTURE_COPY_LOCATION src{};
  src.pResource = diffTex_.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.SubresourceIndex = 0;
  list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

  transition(shareIn_[0].Get(), shareInState_[0], D3D12_RESOURCE_STATE_COMMON);
  transition(shareIn_[1].Get(), shareInState_[1], D3D12_RESOURCE_STATE_COMMON);
}

bool Gpu::readCut(double& mean, std::string& error, double* maxTile) {
  mean = 0.0;
  if (maxTile) *maxTile = 0.0;
  if (!diffReadback_) return false;
  const D3D12_RANGE range{0, 16 * 256};
  void* p = nullptr;
  const HRESULT r = diffReadback_->Map(0, &range, &p);
  if (FAILED(r)) {
    error = hr("Map (diff readback)", r);
    return false;
  }
  const float* row = static_cast<const float*>(p);
  double sum = 0.0;
  double maxv = 0.0;
  for (int y = 0; y < 16; ++y) {
    for (int x = 0; x < 16; ++x) {
      const double v = row[size_t(y) * 64 + size_t(x)];
      sum += v;
      if (v > maxv) maxv = v;
    }
  }
  diffReadback_->Unmap(0, nullptr);
  mean = sum / 256.0;
  if (maxTile) *maxTile = maxv;
  return true;
}

void Gpu::dropSharedResources() {
  // 先等在飞 pass 落地，避免在命令列表仍引用这些资源时释放它们。
  if (fence_ && queue_) {
    const uint64_t value = ++fenceValue_;
    if (SUCCEEDED(queue_->Signal(fence_.Get(), value)) && fenceEvent_) {
      WaitForSingleObject(fenceEvent_, 5000);
    }
  }
  shareInputCache_.clear();
  shareOutputCache_.clear();
  shareIn_[0].Reset();
  shareIn_[1].Reset();
  shareOut_.Reset();
  outLocal_.Reset();
  yuvOutY_.Reset();
  yuvOutUV_.Reset();
  diffTex_.Reset();
  diffReadback_.Reset();
  shareInState_[0] = D3D12_RESOURCE_STATE_COMMON;
  shareInState_[1] = D3D12_RESOURCE_STATE_COMMON;
  shareOutState_ = D3D12_RESOURCE_STATE_COMMON;
}

void Gpu::recordYuv420Convert() {
  transition(output_.Get(), outputState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  transition(yuv_.Get(), yuvState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

  ID3D12DescriptorHeap* heaps[] = {yuvHeap_.Get()};
  list_->SetDescriptorHeaps(1, heaps);
  list_->SetComputeRootSignature(yuvRoot_.Get());
  list_->SetPipelineState(yuvPso_.Get());
  const UINT inc =
      device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_GPU_DESCRIPTOR_HANDLE g = yuvHeap_->GetGPUDescriptorHandleForHeapStart();
  list_->SetComputeRootDescriptorTable(0, g);
  g.ptr += inc;
  list_->SetComputeRootDescriptorTable(1, g);
  list_->SetComputeRoot32BitConstants(2, 13, &yuvParams_, 0);
  if (yuvBits_ == 8) {
    // Each thread covers a 4x2 luma block, i.e. one uint of luma per row.
    list_->Dispatch((width_ / 4 + 7) / 8, (yuvChromaHeight_ + 7) / 8, 1);
  } else {
    list_->Dispatch((yuvChromaWidth_ + 7) / 8, (yuvChromaHeight_ + 7) / 8, 1);
  }

  // The copy below must see every UAV write; a buffer barrier is the cheapest way to say so.
  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  barrier.UAV.pResource = yuv_.Get();
  list_->ResourceBarrier(1, &barrier);
  transition(yuv_.Get(), yuvState_, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list_->CopyBufferRegion(yuvReadback_.Get(), 0, yuv_.Get(), 0, yuvReadbackBytes_);
}

const uint8_t* Gpu::mapYuvReadback(std::string& error) {
  void* p = nullptr;
  D3D12_RANGE read{0, size_t(yuvReadbackBytes_)};
  if (FAILED(yuvReadback_->Map(0, &read, &p))) {
    error = "Map YUV readback failed";
    return nullptr;
  }
  return static_cast<const uint8_t*>(p);
}

void Gpu::unmapYuvReadback() {
  D3D12_RANGE none{0, 0};
  yuvReadback_->Unmap(0, &none);
}

void Gpu::recordDisableReset() {
  transition(disable_.Get(), disableState_, D3D12_RESOURCE_STATE_COPY_DEST);
  list_->CopyBufferRegion(disable_.Get(), 0, disableUpload_.Get(), 0, 4);
  transition(disable_.Get(), disableState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}

void Gpu::recordDisableReadback() {
  transition(disable_.Get(), disableState_, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list_->CopyBufferRegion(disableReadback_.Get(), 0, disable_.Get(), 0, 4);
  transition(disable_.Get(), disableState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}

bool Gpu::readDisable(std::string& error) {
  void* p = nullptr;
  D3D12_RANGE read{0, 4};
  if (FAILED(disableReadback_->Map(0, &read, &p))) {
    error = "Map disable readback failed";
    return true;
  }
  const bool suppressed = *static_cast<const uint8_t*>(p) != 0;
  D3D12_RANGE none{0, 0};
  disableReadback_->Unmap(0, &none);
  return suppressed;
}

uint8_t* Gpu::mapColor(std::string& error) {
  void* p = nullptr;
  D3D12_RANGE none{0, 0};
  if (FAILED(colorUpload_->Map(0, &none, &p))) {
    error = "Map colour upload failed";
    return nullptr;
  }
  return static_cast<uint8_t*>(p);
}

void Gpu::unmapColor() { colorUpload_->Unmap(0, nullptr); }

uint8_t* Gpu::mapDepth(std::string& error) {
  void* p = nullptr;
  D3D12_RANGE none{0, 0};
  if (FAILED(depthUpload_->Map(0, &none, &p))) {
    error = "Map depth upload failed";
    return nullptr;
  }
  return static_cast<uint8_t*>(p);
}

void Gpu::unmapDepth() { depthUpload_->Unmap(0, nullptr); }

uint8_t* Gpu::mapMotion(std::string& error) {
  void* p = nullptr;
  D3D12_RANGE none{0, 0};
  if (FAILED(motionUpload_->Map(0, &none, &p))) {
    error = "Map motion upload failed";
    return nullptr;
  }
  return static_cast<uint8_t*>(p);
}

void Gpu::unmapMotion() { motionUpload_->Unmap(0, nullptr); }

bool Gpu::begin(std::string& error) {
  if (listOpen_) {
    if (FAILED(list_->Close())) {
      error = "Close (leftover) failed";
      return false;
    }
  }
  if (FAILED(allocator_->Reset())) {
    error = "CommandAllocator::Reset failed";
    return false;
  }
  if (FAILED(list_->Reset(allocator_.Get(), nullptr))) {
    error = "CommandList::Reset failed";
    return false;
  }
  listOpen_ = true;
  // Every pass writes its own timestamps; slots this pass skips stay unwritten.
  marks_ = 0;
  return true;
}

void Gpu::mark(uint32_t index) {
  if (!profiling_) return;
  marks_ |= 1u << index;
  list_->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index);
}

void Gpu::transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES& tracked,
                     D3D12_RESOURCE_STATES after) {
  if (tracked == after) return;
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, tracked, after};
  list_->ResourceBarrier(1, &b);
  tracked = after;
}

void Gpu::copyUploadToTexture(ID3D12Resource* upload,
                              const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp,
                              ID3D12Resource* texture, D3D12_RESOURCE_STATES& tracked) {
  transition(texture, tracked, D3D12_RESOURCE_STATE_COPY_DEST);
  D3D12_TEXTURE_COPY_LOCATION dst{};
  dst.pResource = texture;
  dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  dst.SubresourceIndex = 0;
  D3D12_TEXTURE_COPY_LOCATION src{};
  src.pResource = upload;
  src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  src.PlacedFootprint = fp;
  list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  // When the texture is already in UNORDERED_ACCESS (a resampled field), `transition` records
  // nothing at all -- no barrier of any kind -- and the runtime's next kernel launch then reads a
  // write that is not retired. Every direction out of UAV has to be fenced explicitly.
  if (tracked == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) recordUavBarrier(texture);
  transition(texture, tracked, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

void Gpu::recordPreEvaluate(bool copyColor, bool copyMotion) {
  mark(0);
  // The super resolution session evaluates on its own device: it samples the planes uploaded into
  // srIn_/srDepth_/srMotion_ and writes srOut_, so none of the frame-sized leftovers below apply
  // (an output transition into UNORDERED_ACCESS, or a global barrier after it, makes the runtime's
  // kernel launch fail on the next evaluation).
  if (superResolution()) {
    mark(1);
    return;
  }
  // NGX keeps temporal history in resources this code never names; a global UAV barrier makes
  // the previous evaluation's writes visible to this one.
  D3D12_RESOURCE_BARRIER flush{};
  flush.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  flush.UAV.pResource = nullptr;
  list_->ResourceBarrier(1, &flush);

  // The colour texture is not re-uploaded here: every caller that wants it refreshed does that
  // itself (recordUploadColor, or the super resolution pass that writes it), which keeps the
  // upload inside the caller's own timing bracket.
  (void)copyColor;

  // Depth is a constant 0.5 plane and motion defaults to all zero, both uploaded once at init: the
  // contents never change, and re-copying them cost 66 MB of traffic per generated 2160p frame.
  // A caller-supplied motion field does change every pass, and only then is copyMotion set.
  if (!depthCopied_) {
    copyUploadToTexture(depthUpload_.Get(), depthFootprint_, depth_.Get(), depthState_);
    depthCopied_ = true;
  }
  if (!motionCopied_) {
    copyUploadToTexture(motionUpload_.Get(), motionFootprint_, motion_.Get(), motionState_);
    motionCopied_ = true;
  } else if (copyMotion) {
    copyUploadToTexture(motionUpload_.Get(), motionFootprint_, motion_.Get(), motionState_);
  }
  if (std::getenv("VDLSSG_ANR_MV_DIAG") != nullptr) {
    void* p = nullptr;
    D3D12_RANGE none{0, 0};
    if (SUCCEEDED(motionUpload_->Map(0, &none, &p)) && p != nullptr) {
      const uint16_t* h = static_cast<const uint16_t*>(p);
      const size_t rowU16 = motionFootprint_.Footprint.RowPitch / 2;
      double su = 0.0, sv = 0.0;
      uint32_t n = 0, nz = 0;
      for (uint32_t y = 0; y < motionHeight_; y += 16) {
        for (uint32_t x = 0; x < motionWidth_; x += 16) {
          const uint16_t* q = h + size_t(y) * rowU16 + size_t(x) * 2;
          su += vdlssg::halfToFloat(q[0]);
          sv += vdlssg::halfToFloat(q[1]);
          if (q[0] || q[1]) ++nz;
          ++n;
        }
      }
      motionUpload_->Unmap(0, nullptr);
      std::fprintf(stderr, "[diag] single copyMotion=%d mean uv=(%.3f,%.3f) nonzero=%.1f%%\n",
                   (int)copyMotion, n ? su / n : 0.0, n ? sv / n : 0.0,
                   n ? 100.0 * nz / n : 0.0);
    }
  }
  // Every evaluation wants both targets in UNORDERED_ACCESS; the tracked state makes this the first
  // one a no-op, so the depth/motion planes above only land before the first evaluate of the pass.
  transition(output_.Get(), outputState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  // The real-frame target is written by the same evaluate, so it needs the same UAV state.
  transition(real_.Get(), realState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  mark(1);
}

void Gpu::recordEvaluated() { mark(2); }

void Gpu::recordUavBarrier(ID3D12Resource* texture) {
  if (!texture) return;
  D3D12_RESOURCE_BARRIER ub{};
  ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  ub.UAV.pResource = texture;
  list_->ResourceBarrier(1, &ub);
}

void Gpu::recordUploadColor() {
  if (!colorUpload_) return;
  copyUploadToTexture(colorUpload_.Get(), colorFootprint_, color_.Get(), colorState_);
}

void Gpu::recordOutputProbe() {
  if (!readback_ || !output_) return;
  transition(output_.Get(), outputState_, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION dst{};
  dst.pResource = readback_.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint = colorFootprint_;
  D3D12_TEXTURE_COPY_LOCATION src{};
  src.pResource = output_.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.SubresourceIndex = 0;
  list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  transition(output_.Get(), outputState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

// ---- GPU-resident hand-off --------------------------------------------------------------------

namespace {
// Placed footprints need a 256-byte row pitch; the buffer is exactly that big so both APIs can walk
// it with the same stride.
uint32_t residentPitch(uint32_t width, uint32_t bytesPerPixel) {
  const uint64_t exact = uint64_t(width) * bytesPerPixel;
  const uint64_t aligned = (exact + 255u) & ~uint64_t(255u);
  return uint32_t(aligned);
}
}  // namespace

bool Gpu::enableResident(std::string& error) {
  if (residentReady_) return true;
  if (!device_) {
    error = "no D3D12 device for the resident buffers";
    return false;
  }
  if (!color_ || !motion_ || !output_) {
    error = "the engine textures were not created";
    return false;
  }
  // 失败回滚：半建成的槽位既不 export 也不 Reset 的话，下一次 enableResident 会在已占用的
  // 句柄值上再 CreateSharedHandle（覆盖 NT 句柄 → 泄漏），资源也一直占着显存。
  struct Rollback {
    Gpu* gpu;
    ~Rollback() {
      if (!gpu->residentReady_) gpu->releaseResident(true);
    }
  } rollback{this};
  // Colour and output share the back-buffer format; the motion field is the runtime's R16G16_FLOAT.
  const DXGI_FORMAT colorFmt = colorFormat_;
  const struct {
    DXGI_FORMAT format;
    uint32_t width, height;
  } spec[5] = {{colorFmt, width_, height_},      {colorFmt, width_, height_},
               {kMotionFormat, motionWidth_, motionHeight_},
               {kMotionFormat, motionWidth_, motionHeight_},
               {colorFmt, width_, height_}};

  for (int i = 0; i < 5; ++i) {
    ResidentBuffer& b = resident_[i];
    b.format = spec[i].format;
    b.width = spec[i].width;
    b.height = spec[i].height;
    b.pitch = residentPitch(spec[i].width, 4);  // every slot is 4 bytes per pixel
    b.bytes = uint64_t(b.pitch) * spec[i].height;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    // SHARED is what lets this allocation be handed to another API at all; the NT handle below is
    // the only reference CUDA gets.
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Alignment = 0;
    desc.Width = b.bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc = {1, 0};
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    const HRESULT r = device_->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(&b.resource));
    if (FAILED(r)) {
      error = std::string("CreateCommittedResource(resident ") + std::to_string(i) + ") " + hr("", r);
      return false;
    }
    if (FAILED(device_->CreateSharedHandle(b.resource.Get(), nullptr, GENERIC_ALL, nullptr,
                                           &b.handle))) {
      error = std::string("CreateSharedHandle(resident ") + std::to_string(i) + ") failed";
      return false;
    }
  }

  // The fence the kernels signal and this queue waits on. Exported once; the plugin imports it as
  // a CUDA_D3D12_FENCE semaphore.
  if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&residentFence_)))) {
    error = "CreateFence(resident) failed";
    return false;
  }
  if (SUCCEEDED(device_->CreateSharedHandle(residentFence_.Get(), nullptr, GENERIC_ALL, nullptr,
                                            &residentFenceHandle_))) {
    residentFenceExported_ = true;
  }
  residentReady_ = true;
  return true;
}

void Gpu::recordResidentWait(uint64_t cudaValue) {
  if (!residentFence_ || cudaValue == 0) return;
  // The queue side of the hand-off: the kernels that wrote the shared buffers finished on the CUDA
  // stream, and they signalled this value there.
  queue_->Wait(residentFence_.Get(), cudaValue);
}

void Gpu::recordResidentColorCopyIn(int slot) {
  const ResidentBuffer& b = resident_[slot == 1 ? 1 : 0];
  if (!b.resource || !color_) return;
  D3D12_TEXTURE_COPY_LOCATION src{};
  src.pResource = b.resource.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  src.PlacedFootprint.Offset = 0;
  src.PlacedFootprint.Footprint.Format = b.format;
  src.PlacedFootprint.Footprint.Width = b.width;
  src.PlacedFootprint.Footprint.Height = b.height;
  src.PlacedFootprint.Footprint.Depth = 1;
  src.PlacedFootprint.Footprint.RowPitch = b.pitch;
  transition(color_.Get(), colorState_, D3D12_RESOURCE_STATE_COPY_DEST);
  D3D12_TEXTURE_COPY_LOCATION dst{};
  dst.pResource = color_.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  dst.SubresourceIndex = 0;
  list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  // The runtime binds the colour texture as the back buffer right after; leaving it in COPY_DEST
  // would make the next transition invalid.
  transition(color_.Get(), colorState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

void Gpu::recordResidentMotionCopyIn(int slot) {
  const ResidentBuffer& b = resident_[slot == 3 ? 3 : 2];
  if (!b.resource || !motion_) return;
  D3D12_TEXTURE_COPY_LOCATION src{};
  src.pResource = b.resource.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  src.PlacedFootprint.Offset = 0;
  src.PlacedFootprint.Footprint.Format = b.format;
  src.PlacedFootprint.Footprint.Width = b.width;
  src.PlacedFootprint.Footprint.Height = b.height;
  src.PlacedFootprint.Footprint.Depth = 1;
  src.PlacedFootprint.Footprint.RowPitch = b.pitch;
  transition(motion_.Get(), motionState_, D3D12_RESOURCE_STATE_COPY_DEST);
  D3D12_TEXTURE_COPY_LOCATION dst{};
  dst.pResource = motion_.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  dst.SubresourceIndex = 0;
  list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  transition(motion_.Get(), motionState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  // The constant zero field was never copied into motion_; the copy above is the whole content, so
  // later passes must not think it still holds it.
  motionCopied_ = true;
}

void Gpu::recordResidentCopyOut(uint64_t cudaValue) {
  ResidentBuffer& b = resident_[4];
  if (b.resource && output_) {
    transition(output_.Get(), outputState_, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = b.resource.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = 0;
    dst.PlacedFootprint.Footprint.Format = b.format;
    dst.PlacedFootprint.Footprint.Width = b.width;
    dst.PlacedFootprint.Footprint.Height = b.height;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = b.pitch;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = output_.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  }
  if (residentFence_ && cudaValue) queue_->Signal(residentFence_.Get(), cudaValue);
}

Gpu::~Gpu() { releaseResident(false); }

/* 释放常驻槽位的 NT 句柄与资源。/cudaImports==true 时槽位可能已被 CUDA 通过 importExternalMemory
 * 持有，拆句柄前先排空本队列并等 GPU 空闲，避免在飞拷贝读已拆映射。 */
void Gpu::releaseResident(bool cudaImports) {
  if (cudaImports && queue_ && residentFence_) {
    // Signal + SetEventOnCompletion 走 fence，不依赖队列接口版本（ID3D12CommandQueue 没有 SetEvent）。
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (done) {
      if (SUCCEEDED(queue_->Signal(residentFence_.Get(), ++residentFenceValue_)) &&
          SUCCEEDED(residentFence_->SetEventOnCompletion(residentFenceValue_, done)))
        WaitForSingleObject(done, 2000);
      CloseHandle(done);
    }
  }
  // The NT handles are plain kernel objects; the resources release their share entries themselves.
  for (ResidentBuffer& b : resident_) {
    if (b.handle) CloseHandle(b.handle);
    b.handle = nullptr;
    b.resource.Reset();
  }
  if (residentFenceHandle_) CloseHandle(residentFenceHandle_);
  residentFenceHandle_ = nullptr;
  residentFenceExported_ = false;
  residentReady_ = false;
}

void Gpu::recordPostEvaluate() {
  if (yuvPso_) {
    recordYuv420Convert();
    mark(3);
    return;
  }
  transition(output_.Get(), outputState_, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION dst{};
  dst.pResource = readback_.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint = colorFootprint_;
  D3D12_TEXTURE_COPY_LOCATION src{};
  src.pResource = output_.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.SubresourceIndex = 0;
  list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  mark(3);
}

bool Gpu::endAndWait(std::string& error) {
  if (!listOpen_) {
    error = "no open command list";
    return false;
  }
  if (profiling_) {
    list_->ResolveQueryData(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 4, queryReadback_.Get(), 0);
  }
  const HRESULT r = list_->Close();
  listOpen_ = false;
  if (FAILED(r)) {
    error = hr("Close", r);
    return false;
  }
  ID3D12CommandList* lists[] = {list_.Get()};
  queue_->ExecuteCommandLists(1, lists);
  const uint64_t value = ++fenceValue_;
  if (FAILED(queue_->Signal(fence_.Get(), value))) {
    error = "Signal failed";
    return false;
  }
  if (fence_->GetCompletedValue() < value) {
    if (FAILED(fence_->SetEventOnCompletion(value, fenceEvent_))) {
      error = "SetEventOnCompletion failed";
      return false;
    }
    WaitForSingleObject(fenceEvent_, INFINITE);
  }
  if (profiling_) resolveTimings();
  return true;
}

void Gpu::resolveTimings() {
  void* p = nullptr;
  D3D12_RANGE read{0, 4 * sizeof(uint64_t)};
  if (FAILED(queryReadback_->Map(0, &read, &p))) {
    timings_.valid = false;
    return;
  }
  const auto* t = static_cast<const uint64_t*>(p);
  const double scale = 1000.0 / double(timestampFrequency_);

  // A pass only writes the marks it reaches: the reset pass skips 3 (it reads nothing back).
  // Unwritten slots hold whatever the previous pass left there, so compare the mask first and
  // never subtract across a gap - that would wrap around as unsigned.
  const auto bit = [this](uint32_t i) { return (marks_ & (1u << i)) != 0; };
  const auto span = [&](uint32_t from, uint32_t to) -> double {
    if (!bit(from) || !bit(to) || t[to] < t[from]) return 0.0;
    return double(t[to] - t[from]) * scale;
  };

  timings_.uploadMs = span(0, 1);
  timings_.evaluateMs = span(1, 2);
  timings_.copyMs = span(2, 3);
  timings_.totalMs = span(0, 3);
  if (timings_.totalMs == 0.0) timings_.totalMs = span(0, 2);
  if (timings_.totalMs == 0.0) timings_.totalMs = timings_.uploadMs;
  timings_.valid = bit(1) || bit(2);
  D3D12_RANGE none{0, 0};
  queryReadback_->Unmap(0, &none);
}

const uint8_t* Gpu::mapReadback(std::string& error) {
  void* p = nullptr;
  // The read range must cover the whole placed footprint (rows are padded to the copy pitch).
  D3D12_RANGE read{0, size_t(colorUploadBytes_)};
  if (FAILED(readback_->Map(0, &read, &p))) {
    error = "Map readback failed";
    return nullptr;
  }
  return static_cast<const uint8_t*>(p);
}

void Gpu::unmapReadback() {
  D3D12_RANGE none{0, 0};
  readback_->Unmap(0, &none);
}

// ---- Official multi-frame host shape ---------------------------------------------------------
// ANR's own replay host (record/replay/ngx_generator.cpp) drives one EvaluateFeature per generated
// frame, back-to-back in a single command list, each writing a DIFFERENT output UAV, then copies
// every UAV into one segmented readback and submits once. The legacy path evaluates once per slot
// in its own submit+wait, which breaks the pack's state machine for count>1.
uint32_t Gpu::ensureMultiOutput(uint32_t count, std::string& error) {
  if (count == 0) {
    error = "ensureMultiOutput: count must be positive";
    return 0;
  }
  // One footprint-sized, 512-aligned segment per generated frame. colorUploadBytes_ already covers
  // the full placed footprint (rows padded to the copy pitch); align the segment to the D3D12
  // texture-placement requirement so each CopyTextureRegion starts on a legal boundary.
  const uint64_t stride = (colorUploadBytes_ + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) &
                          ~(uint64_t(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) - 1);

  // Grow the output UAV array only; never shrink, so a smaller multiplier reuses the allocation.
  if (count > multiOutputs_.size()) {
    D3D12_RESOURCE_DESC tex{};
    tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex.Width = width_;
    tex.Height = height_;
    tex.DepthOrArraySize = 1;
    tex.MipLevels = 1;
    tex.Format = colorFormat_;
    tex.SampleDesc.Count = 1;
    tex.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const auto dh = heapProps(D3D12_HEAP_TYPE_DEFAULT);
    for (uint32_t i = uint32_t(multiOutputs_.size()); i < count; ++i) {
      ComPtr<ID3D12Resource> texRes;
      HRESULT r = device_->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &tex,
                                                   D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   IID_PPV_ARGS(&texRes));
      if (FAILED(r)) {
        error = hr("CreateCommittedResource (multi output)", r);
        return 0;
      }
      multiOutputs_.push_back(texRes);
      multiOutputStates_.push_back(D3D12_RESOURCE_STATE_COMMON);
    }
  }

  // The segmented readback buffer must cover `count` segments. Recreate it whenever the current
  // buffer is too small (which happens when the UAV array grew, or the footprint changed).
  const uint64_t needed = stride * count;
  D3D12_RESOURCE_DESC rb{};
  rb.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  rb.Width = needed;
  rb.Height = 1;
  rb.DepthOrArraySize = 1;
  rb.MipLevels = 1;
  rb.SampleDesc.Count = 1;
  rb.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  const auto rh = heapProps(D3D12_HEAP_TYPE_READBACK);
  if (!multiReadback_ || multiReadbackStride_ != stride ||
      multiReadback_->GetDesc().Width < needed) {
    HRESULT r = device_->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &rb,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(&multiReadback_));
    if (FAILED(r)) {
      error = hr("CreateCommittedResource (multi readback)", r);
      return 0;
    }
  }
  multiReadbackStride_ = uint32_t(stride);
  return multiReadbackStride_;
}

void Gpu::recordMultiPreEvaluate(uint32_t count, bool copyMotion) {
  mark(0);
  // Mirror recordPreEvaluate: global UAV barrier (so the previous batch's writes are visible),
  // one-time constant depth/motion upload, then transition every batch output plus the real-frame
  // target into UNORDERED_ACCESS before the first EvaluateFeature.
  D3D12_RESOURCE_BARRIER flush{};
  flush.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  flush.UAV.pResource = nullptr;
  list_->ResourceBarrier(1, &flush);

  if (!depthCopied_) {
    copyUploadToTexture(depthUpload_.Get(), depthFootprint_, depth_.Get(), depthState_);
    depthCopied_ = true;
  }
  if (!motionCopied_) {
    copyUploadToTexture(motionUpload_.Get(), motionFootprint_, motion_.Get(), motionState_);
    motionCopied_ = true;
  } else if (copyMotion) {
    copyUploadToTexture(motionUpload_.Get(), motionFootprint_, motion_.Get(), motionState_);
  }
  for (uint32_t i = 0; i < count && i < multiOutputStates_.size(); ++i) {
    transition(multiOutputs_[i].Get(), multiOutputStates_[i],
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  }
  transition(real_.Get(), realState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  mark(1);
}

void Gpu::recordMultiPostEvaluate(uint32_t count) {
  // Copy each generated frame's UAV into its own segment of the shared readback buffer, then put
  // the texture back into NON_PIXEL_SHADER_RESOURCE like the single-slot path does.
  for (uint32_t i = 0; i < count && i < multiOutputs_.size(); ++i) {
    transition(multiOutputs_[i].Get(), multiOutputStates_[i],
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = multiReadback_.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = colorFootprint_;
    dst.PlacedFootprint.Offset = uint64_t(multiReadbackStride_) * i;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = multiOutputs_[i].Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    transition(multiOutputs_[i].Get(), multiOutputStates_[i],
               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  }
  mark(3);
}

const uint8_t* Gpu::mapMultiReadback(std::string& error) {
  if (!multiReadback_) {
    error = "multi readback buffer not allocated";
    return nullptr;
  }
  void* p = nullptr;
  D3D12_RANGE read{0, size_t(multiReadback_->GetDesc().Width)};
  if (FAILED(multiReadback_->Map(0, &read, &p))) {
    error = "Map multi readback failed";
    return nullptr;
  }
  return static_cast<const uint8_t*>(p);
}

void Gpu::unmapMultiReadback() {
  D3D12_RANGE none{0, 0};
  multiReadback_->Unmap(0, &none);
}

}  // namespace vdlssg
