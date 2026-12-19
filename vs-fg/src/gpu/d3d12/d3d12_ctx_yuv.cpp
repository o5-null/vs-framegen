#include "gpu/d3d12/d3d12_ctx.h"

#include <d3dcompiler.h>
#include <d3d12sdklayers.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "common/yuv.h"
#include "gpu/d3d12/d3d12_internal.h"
#include "gpu/d3d12/d3d12_shaders.h"
#include "common/fg_log.h"
// Plane conversion: RGBA16F -> 4:2:0 (8- and 10-bit), and the matching readback mapping.
// Split out of d3d12_ctx.cpp; the Gpu members are declared in d3d12_ctx.h.
namespace vdlssg {

// Set once the "writing 4:2:0 output" notice has been printed.
namespace {
bool gYuvOutReported = false;
}  // namespace
using shaders::kYuv420Shader;
using shaders::kYuv420Shader8;
using shaders::kRgbToYuv420Shader;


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
  const auto rh = heapProps(D3D12_HEAP_TYPE_READBACK);
  HRESULT r = S_OK;
  for (uint32_t i = 0; i < kRingSlots; ++i) {
    r = device_->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &uav,
                                                 D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 IID_PPV_ARGS(&yuv_[i]));
    if (FAILED(r)) {
      error = hr("CreateCommittedResource (yuv)", r);
      return false;
    }
    r = device_->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &b,
                                         D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                         IID_PPV_ARGS(&yuvReadback_[i]));
    if (FAILED(r)) {
      error = hr("CreateCommittedResource (yuv readback)", r);
      return false;
    }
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
  for (uint32_t i = 0; i < kRingSlots; ++i) {
    r = device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&yuvHeap_[i]));
    if (FAILED(r)) {
      error = hr("CreateDescriptorHeap (yuv)", r);
      return false;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE h = yuvHeap_[i]->GetCPUDescriptorHandleForHeapStart();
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
    device_->CreateUnorderedAccessView(yuv_[i].Get(), nullptr, &ud, h);
  }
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
        FGLOG_E("vdlssg", "yuv plane create failed 0x%08lx",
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
      FGLOG_I("vdlssg",
                   "yuv out %ux%u chroma %ux%u tenBit=%d maxValue=%.1f "
                   "luma=(%.1f+%.1f) chroma=(%.1f+%.1f)",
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
      FGLOG_E("vdlssg", "outLocal create failed 0x%08lx",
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
  FGLOG_I("vdlssg", "convertOutput share=%p local=%d",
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
    FGLOG_I("vdlssg",
                 "convOut probe trans=%.2f srv=%.2f uav=%.2f c32=%.2f t0=%.2f "
                 "t1=%.2f dispatch=%.2f barrier=%.2f back=%.2f",
                 ms(t0, t1), ms(t1, t2), ms(t2, t3), ms(t3, c1), ms(c1, c2), ms(c2, c3),
                 ms(c3, t3a2), ms(t3a2, t3b), ms(t3b, t4));
  }
}


void Gpu::recordYuv420Convert() {
  ID3D12Resource* yuvTex = yuv_[activeSlot_].Get();
  transition(output_.Get(), outputState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  transition(yuvTex, yuvState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

  ID3D12DescriptorHeap* heaps[] = {yuvHeap_[activeSlot_].Get()};
  list_->SetDescriptorHeaps(1, heaps);
  list_->SetComputeRootSignature(yuvRoot_.Get());
  list_->SetPipelineState(yuvPso_.Get());
  const UINT inc =
      device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_GPU_DESCRIPTOR_HANDLE g = yuvHeap_[activeSlot_]->GetGPUDescriptorHandleForHeapStart();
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
  barrier.UAV.pResource = yuvTex;
  list_->ResourceBarrier(1, &barrier);
  transition(yuvTex, yuvState_, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list_->CopyBufferRegion(yuvReadback_[activeSlot_].Get(), 0, yuvTex, 0, yuvReadbackBytes_);
}


const uint8_t* Gpu::mapYuvReadback(std::string& error) {
  void* p = nullptr;
  D3D12_RANGE read{0, size_t(yuvReadbackBytes_)};
  ID3D12Resource* rb = yuvReadback_[readbackSlot_].Get();
  if (FAILED(rb->Map(0, &read, &p))) {
    error = "Map YUV readback failed";
    return nullptr;
  }
  return static_cast<const uint8_t*>(p);
}


void Gpu::unmapYuvReadback() {
  D3D12_RANGE none{0, 0};
  yuvReadback_[readbackSlot_]->Unmap(0, &none);
}


// CPU->GPU upload: the caller's Y|U|V samples go into a staging buffer through mapYuvIn, and
// recordUploadColor dispatches kYuvBufferToRgbShader to convert them into the colour texture.
// The conversion is the same arithmetic ynvRowToRgb does on the host, so this path replaces the
// host-side yuvRowToRgb + packRgba4 pair with a memcpy and one fullscreen compute dispatch.
bool Gpu::enableGpuYuvUpload(const fg::ColorFormat& format, std::string& error) {
  if (yuvInPso_) return true;
  // Only the RGBA16F colour texture: the compact RGB10 format has its own packRgb10 rounding
  // path, and the shared/SR bridges fill the colour texture themselves.
  if (colorFormat_ != DXGI_FORMAT_R16G16B16A16_FLOAT) {
    error = "GPU YUV upload needs an RGBA16F colour texture";
    return false;
  }
  if (!format.isYuv() || format.subW != 2 || format.subH != 2) {
    error = "GPU YUV upload needs 4:2:0 input";
    return false;
  }
  const uint64_t bytes = uint64_t(format.bytesPerSample());
  yuvInBytes_ = (uint64_t(width_) * height_ + 2 * uint64_t(width_ / 2) * (height_ / 2)) * bytes;
  for (uint32_t i = 0; i < kRingSlots; ++i) {
    D3D12_RESOURCE_DESC b{};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    b.Width = yuvInBytes_;
    b.Height = 1;
    b.DepthOrArraySize = 1;
    b.MipLevels = 1;
    b.SampleDesc.Count = 1;
    b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const auto heap = heapProps(D3D12_HEAP_TYPE_UPLOAD);
    const HRESULT r = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b,
                                                       D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                       IID_PPV_ARGS(&yuvIn_[i]));
    if (FAILED(r)) {
      error = hr("CreateCommittedResource (YUV upload)", r);
      return false;
    }
  }

  // Root signature: t0 (raw YUV buffer SRV), u0 (colour texture UAV), b0 (16 constants).
  D3D12_DESCRIPTOR_RANGE ranges[2]{};
  ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  ranges[0].NumDescriptors = 1;
  ranges[0].BaseShaderRegister = 0;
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
  rp[2].Constants.Num32BitValues = 16;
  rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

  D3D12_ROOT_SIGNATURE_DESC rd{};
  rd.NumParameters = 3;
  rd.pParameters = rp;
  ComPtr<ID3DBlob> sig, sigError;
  HRESULT r = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &sigError);
  if (FAILED(r)) {
    error = sigError ? std::string(static_cast<const char*>(sigError->GetBufferPointer()))
                     : hr("SerializeRootSignature (YUV upload)", r);
    return false;
  }
  r = device_->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                   IID_PPV_ARGS(&yuvInRoot_));
  if (FAILED(r)) {
    error = hr("CreateRootSignature (YUV upload)", r);
    return false;
  }

  ComPtr<ID3DBlob> cs, csError;
  r = D3DCompile(shaders::kYuvBufferToRgbShader, std::strlen(shaders::kYuvBufferToRgbShader),
                 "yuv_buffer.hlsl", nullptr, nullptr, "main", "cs_5_0",
                 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &csError);
  if (FAILED(r)) {
    error = csError ? std::string(static_cast<const char*>(csError->GetBufferPointer()))
                    : hr("D3DCompile (YUV upload)", r);
    return false;
  }
  D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
  pd.pRootSignature = yuvInRoot_.Get();
  pd.CS.pShaderBytecode = cs->GetBufferPointer();
  pd.CS.BytecodeLength = cs->GetBufferSize();
  r = device_->CreateComputePipelineState(&pd, IID_PPV_ARGS(&yuvInPso_));
  if (FAILED(r)) {
    error = hr("CreateComputePipelineState (YUV upload)", r);
    return false;
  }

  D3D12_DESCRIPTOR_HEAP_DESC hd{};
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  hd.NumDescriptors = 2;
  hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  r = device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&yuvInHeap_));
  if (FAILED(r)) {
    error = hr("CreateDescriptorHeap (YUV upload)", r);
    return false;
  }
  // One heap is enough: the SRV points at the staging buffer slot that is being read (rebound to
  // the stage the caller mapped), and the UAV always points at the colour texture.
  D3D12_CPU_DESCRIPTOR_HANDLE h = yuvInHeap_->GetCPUDescriptorHandleForHeapStart();
  D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
  ud.Format = DXGI_FORMAT_UNKNOWN;
  ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  // The SRV is slot 0, re-created for the stage each upload; the UAV is slot 1 and constant.
  const UINT inc = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  h.ptr += inc;
  ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  ud.Texture2D.MipSlice = 0;
  device_->CreateUnorderedAccessView(color_.Get(), nullptr, &ud, h);
  return true;
}


uint8_t* Gpu::mapYuvIn(std::string& error) {
  // Two staging stages, exactly like mapColor: the pass in flight still reads the other one.
  yuvInStage_ ^= 1;
  mappedYuvInStage_ = yuvInStage_;
  void* p = nullptr;
  D3D12_RANGE none{0, 0};
  if (FAILED(yuvIn_[mappedYuvInStage_]->Map(0, &none, &p))) {
    error = "Map YUV upload failed";
    return nullptr;
  }
  return static_cast<uint8_t*>(p);
}


void Gpu::unmapYuvIn() { yuvIn_[mappedYuvInStage_]->Unmap(0, nullptr); }


void Gpu::recordGpuYuvUpload(const fg::ColorFormat& format) {
  if (!yuvInPso_ || !yuvInPending_) return;
  yuvInPending_ = false;
  const uint32_t bits = uint32_t(format.bits);
  const uint32_t bytes = uint32_t(format.bytesPerSample());
  const uint32_t cw = width_ / 2, ch = height_ / 2;
  const fg::YuvQuant q = fg::yuvQuant(format.bits, format.fullRange);
  const fg::YuvCoefficients c = fg::yuvCoefficients(format.matrix);
  const bool sitedX = format.chromaLocation == 1 || format.chromaLocation == 3;
  const bool sitedY = format.chromaLocation == 2 || format.chromaLocation == 3;
  struct YuvInParams {
    uint32_t W, H, CW, CH;
    uint32_t bytes, transfer;
    float lumaOff, lumaScale, chromaOff, chromaScale;
    float kr, kg, kb, shiftX, shiftY;
    uint32_t pad;
  } params{};
  params.W = width_;
  params.H = height_;
  params.CW = cw;
  params.CH = ch;
  params.bytes = bytes;
  params.transfer = uint32_t(format.transfer);
  // These are the decode-direction scale/offset of yuvQuant (sample -> [0,1] / [-0.5,0.5]).
  params.lumaOff = q.lumaOffset;
  params.lumaScale = q.lumaScale;
  params.chromaOff = q.chromaOffset;
  params.chromaScale = q.chromaScale;
  params.kr = c.kr;
  params.kg = c.kg;
  params.kb = c.kb;
  params.shiftX = sitedX ? 1.0f : 0.0f;
  params.shiftY = sitedY ? 1.0f : 0.0f;
  params.pad = bits;

  transition(color_.Get(), colorState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

  // Slot 0: structured SRV for the staging stage we just filled; slot 1: the fixed UAV.
  D3D12_CPU_DESCRIPTOR_HANDLE h = yuvInHeap_->GetCPUDescriptorHandleForHeapStart();
  D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
  sd.Format = DXGI_FORMAT_R32_TYPELESS;
  sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  sd.Buffer.NumElements = UINT(yuvInBytes_ / 4);
  sd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
  device_->CreateShaderResourceView(yuvIn_[mappedYuvInStage_].Get(), &sd, h);

  ID3D12DescriptorHeap* heaps[] = {yuvInHeap_.Get()};
  list_->SetDescriptorHeaps(1, heaps);
  list_->SetComputeRootSignature(yuvInRoot_.Get());
  list_->SetPipelineState(yuvInPso_.Get());
  const UINT inc = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_GPU_DESCRIPTOR_HANDLE g = yuvInHeap_->GetGPUDescriptorHandleForHeapStart();
  list_->SetComputeRootDescriptorTable(0, g);
  g.ptr += inc;
  list_->SetComputeRootDescriptorTable(1, g);
  list_->SetComputeRoot32BitConstants(2, 16, &params, 0);
  list_->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);

  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  barrier.UAV.pResource = color_.Get();
  list_->ResourceBarrier(1, &barrier);
  transition(color_.Get(), colorState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}
}  // namespace vdlssg
