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
// The super-resolution pass: feature setup, its input/output recording, and the luma work it needs
// (luma-from-color, the cut detector). Split out of d3d12_ctx.cpp.
namespace vdlssg {
using shaders::kRgbToLumaShader;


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

  // A view already at the target (a 1080p clip upscaled to 1080p -- DLAA, or a target the source
  // already meets) goes in 1:1. The resample below reads as many source rows/columns as the output
  // has pixels, which would walk past the picture at an equal size.
  if (width_ == srOutWidth_ && height_ == srOutHeight_) return;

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
}  // namespace vdlssg