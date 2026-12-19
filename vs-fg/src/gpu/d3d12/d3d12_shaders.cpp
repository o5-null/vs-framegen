// HLSL sources for d3d12_ctx.cpp: see d3d12_shaders.h.
#include "gpu/d3d12/d3d12_shaders.h"

namespace vdlssg {
namespace shaders {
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

// CPU->GPU upload: the caller's planar YUV is memcpy'd into one buffer as raw samples
// [Y | U | V], each plane tightly packed at `bytes` per sample, and this shader does the work
// yuvRowToRgb would have done on the host (bilinear chroma, left/center siting from the shift
// constants, matrix, limited/full range, PQ/HLG decode). One thread per luma pixel.
const char* kYuvBufferToRgbShader = R"(
cbuffer Params : register(b0) {
  uint W, H, CW, CH;
  uint bytes, transfer;
  float lumaOff, lumaScale, chromaOff, chromaScale;
  float kr, kg, kb, shiftX, shiftY;
  uint pad;
};

ByteAddressBuffer Src : register(t0);
RWTexture2D<float4> Dst : register(u0);

// Round a float to the nearest half-precision value (ties to even) and return it as float.
// R16G16B16A16_FLOAT UAV stores truncate (and f32tof16 does too here), while the CPU pack uses
// _MM_FROUND_TO_NEAREST_INT; pre-rounding in the shader makes the stored value match the CPU one.
float toHalfRne(float x) {
  uint u = asuint(x);
  uint sign = u & 0x80000000u;
  uint mag = u & 0x7FFFFFFFu;
  if (mag < 0x38800000u)  // |x| < 2^-14: the half subnormal grid has a 2^-24 step
    return round(x * 16777216.0) / 16777216.0;
  mag += 0x0FFFu + ((mag >> 13) & 1u);
  mag &= ~0x1FFFu;
  return asfloat(sign | mag);
}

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

float hlgToLinear(float n) {
  n = saturate(n);
  const float a = 0.17883277;
  const float b = 0.28466892;
  const float c = 0.55991073;
  return n <= 0.5 ? (n * n / 3.0) : ((exp((n - c) / a) + b) / 12.0);
}

// One raw code value from the tightly packed plane buffer. Addresses are byte offsets into the
// 8- or 16-bit samples; a 16-bit read never straddles a 32-bit word for even sample addresses.
float readCode(uint addr) {
  uint word = Src.Load(addr & ~3u);
  if (bytes == 2u)
    return float((addr & 2u) ? (word >> 16) : (word & 0xFFFFu));
  return float((word >> ((addr & 3u) * 8u)) & 0xFFu);
}

// Bilinear chroma at the luma pixel, matching yuvRowToRgb's clamp-to-edge weights.
float bilinear(uint base, uint pitch, int x0, int x1, int y0, int y1, float fx, float fy) {
  float top = readCode(base + uint(y0) * pitch + uint(x0) * bytes) * (1.0 - fx) +
              readCode(base + uint(y0) * pitch + uint(x1) * bytes) * fx;
  float bot = readCode(base + uint(y1) * pitch + uint(x0) * bytes) * (1.0 - fx) +
              readCode(base + uint(y1) * pitch + uint(x1) * bytes) * fx;
  return top * (1.0 - fy) + bot * fy;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= W || id.y >= H) return;
  const uint cw = CW, ch = CH;
  const uint yOff = 0u;
  const uint uOff = W * H * bytes;
  const uint vOff = uOff + cw * ch * bytes;
  float y = (readCode(yOff + (id.y * W + id.x) * bytes) - lumaOff) * lumaScale;
  float cx = (float(id.x) - shiftX) * 0.5;
  float cy = (float(id.y) - shiftY) * 0.5;
  int cx0 = int(floor(cx));
  int cy0 = int(floor(cy));
  float fx = cx - float(cx0);
  float fy = cy - float(cy0);
  int x0 = clamp(cx0, 0, int(cw) - 1);
  int x1 = clamp(cx0 + 1, 0, int(cw) - 1);
  int y0 = clamp(cy0, 0, int(ch) - 1);
  int y1 = clamp(cy0 + 1, 0, int(ch) - 1);
  const uint cwBytes = cw * bytes;
  float u = (bilinear(uOff, cwBytes, x0, x1, y0, y1, fx, fy) - chromaOff) * chromaScale;
  float v = (bilinear(vOff, cwBytes, x0, x1, y0, y1, fx, fy) - chromaOff) * chromaScale;
  float bv = y + 2.0 * (1.0 - kb) * u;
  float rv = y + 2.0 * (1.0 - kr) * v;
  float gv = (y - kr * rv - kb * bv) / kg;
  float3 rgb = float3(rv, gv, bv);
  if (transfer == 16u) rgb = float3(pqToLinear(rgb.r), pqToLinear(rgb.g), pqToLinear(rgb.b));
  else if (transfer == 18u) rgb = float3(hlgToLinear(rgb.r), hlgToLinear(rgb.g), hlgToLinear(rgb.b));
  // R16G16B16A16_FLOAT UAV stores round toward zero and the CPU pack uses round-to-nearest-even,
  // so round through toHalfRne here to reproduce the CPU's half values.
  Dst[id.xy] = float4(toHalfRne(rgb.r), toHalfRne(rgb.g), toHalfRne(rgb.b), 1.0);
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

}  // namespace shaders
}  // namespace vdlssg
