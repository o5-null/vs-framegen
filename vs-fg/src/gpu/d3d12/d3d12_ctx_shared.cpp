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
// The shared-texture hand-off: the D3D12 textures this DLL opens for the producer/consumer on the
// other side of the GPU, and the pipelines that convert into and out of them.
// Split out of d3d12_ctx.cpp.
namespace vdlssg {
using shaders::kYuvToRgbShader;
using shaders::kRgbToSharedShader;
using shaders::kRgbToYuv420Shader;
using shaders::kLumaShader;
using shaders::kCutDiffShader;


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
    FGLOG_I("vdlssg", "openSharedOutput handle=%p res=%p flags=0x%x format=%u",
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


void Gpu::dropSharedResources() {
  // 先等在飞 pass 落地，避免在命令列表仍引用这些资源时释放它们。
  drain();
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


void Gpu::recordOutputProbe() {
  if (!readback_[activeSlot_] || !output_) return;
  transition(output_.Get(), outputState_, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION dst{};
  dst.pResource = readback_[activeSlot_].Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint = colorFootprint_;
  D3D12_TEXTURE_COPY_LOCATION src{};
  src.pResource = output_.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.SubresourceIndex = 0;
  list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  transition(output_.Get(), outputState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}


void Gpu::recordColorProbe() {
  if (!colorProbe_ || !color_) return;
  transition(color_.Get(), colorState_, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION dst{};
  dst.pResource = colorProbe_.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint = colorFootprint_;
  D3D12_TEXTURE_COPY_LOCATION src{};
  src.pResource = color_.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.SubresourceIndex = 0;
  list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  transition(color_.Get(), colorState_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}


void Gpu::readColorProbe() {
  const char* dir = std::getenv("VDLSSG_COLOR_PROBE");
  if (!colorProbe_ || !dir) return;
  const uint32_t pitch = colorFootprint_.Footprint.RowPitch;
  const UINT64 bytes = UINT64(pitch) * height_;
  void* p = nullptr;
  D3D12_RANGE read{0, size_t(bytes)};
  if (FAILED(colorProbe_->Map(0, &read, &p))) return;
  char path[512];
  std::snprintf(path, sizeof(path), "%s/color_%03u.raw", dir, colorProbeCount_++);
  if (FILE* f = std::fopen(path, "wb")) {
    std::fwrite(p, 1, size_t(bytes), f);
    std::fclose(f);
  }
  D3D12_RANGE none{0, 0};
  colorProbe_->Unmap(0, &none);
}

}  // namespace vdlssg
