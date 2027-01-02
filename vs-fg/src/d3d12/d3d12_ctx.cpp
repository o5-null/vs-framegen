#include "d3d12/d3d12_ctx.h"

#include <d3dcompiler.h>
#include <d3d12sdklayers.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "common/yuv.h"
#include "d3d12/d3d12_internal.h"
#include "d3d12/d3d12_shaders.h"
#include "common/fg_log.h"
namespace vdlssg {
namespace {

// Debug layer message queue, only set when VDLSSG_DEBUG is on. Drained by drainDebugMessages().
ComPtr<ID3D12InfoQueue> gDebugQueue;

}  // namespace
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
    FGLOG_I("vdlssg", "dbg %s: sev=%d id=%d %s", where,
                 static_cast<int>(msg->Severity), static_cast<int>(msg->ID),
                 msg->pDescription ? msg->pDescription : "");
  }
  gDebugQueue->ClearStoredMessages();
}

using shaders::kResampleShader;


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
  for (uint32_t i = 0; i < kRingSlots; ++i) {
    if (FAILED(device_->CreateCommandAllocator(listType, IID_PPV_ARGS(&ring_[i].allocator)))) {
      error = "CreateCommandAllocator failed";
      return false;
    }
    if (FAILED(device_->CreateCommandList(0, listType, ring_[i].allocator.Get(), nullptr,
                                          IID_PPV_ARGS(&ring_[i].list)))) {
      error = "CreateCommandList failed";
      return false;
    }
    // Created open by the call above; close it so every frame starts from begin().
    ring_[i].list->Close();
  }
  list_ = ring_[0].list;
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
  for (uint32_t i = 0; i < kRingSlots; ++i) {
    if (FAILED(device_->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &qb,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&ring_[i].queryReadback)))) {
      error = "CreateCommittedResource (query readback) failed";
      return false;
    }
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
      FGLOG_I("vdlssg", "debug layer enabled");
    } else {
      FGLOG_I("vdlssg", "debug layer unavailable 0x%08lx",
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
  for (uint32_t i = 0; i < kRingSlots; ++i) {
    if (!createUpload(tex, colorUpload_[i], colorFootprint_, colorUploadBytes_, "colour", error)) {
      return false;
    }
  }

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
  for (uint32_t i = 0; i < kRingSlots; ++i) {
    if (!createUpload(motionDesc, motionUpload_[i], motionFootprint_, motionUploadBytes_, "motion",
                      error)) {
      return false;
    }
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
  for (uint32_t i = 0; i < kRingSlots; ++i) {
    r = device_->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &rb,
                                         D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                         IID_PPV_ARGS(&readback_[i]));
    if (FAILED(r)) {
      error = hr("CreateCommittedResource (readback)", r);
      return false;
    }
  }
  if (std::getenv("VDLSSG_COLOR_PROBE")) {
    r = device_->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &rb,
                                         D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                         IID_PPV_ARGS(&colorProbe_));
    if (FAILED(r)) {
      error = hr("CreateCommittedResource (color probe)", r);
      return false;
    }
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
  for (uint32_t i = 0; i < kRingSlots; ++i) {
    r = device_->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &b,
                                         D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                         IID_PPV_ARGS(&disableReadback_[i]));
    if (FAILED(r)) {
      error = hr("CreateCommittedResource (disable readback)", r);
      return false;
    }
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


void Gpu::recordDisableReset() {
  transition(disable_.Get(), disableState_, D3D12_RESOURCE_STATE_COPY_DEST);
  list_->CopyBufferRegion(disable_.Get(), 0, disableUpload_.Get(), 0, 4);
  transition(disable_.Get(), disableState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}


void Gpu::recordDisableReadback() {
  transition(disable_.Get(), disableState_, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list_->CopyBufferRegion(disableReadback_[activeSlot_].Get(), 0, disable_.Get(), 0, 4);
  transition(disable_.Get(), disableState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}


bool Gpu::readDisable(std::string& error, int slot) {
  void* p = nullptr;
  D3D12_RANGE read{0, 4};
  ID3D12Resource* rb = disableReadback_[slot >= 0 ? uint32_t(slot) : readbackSlot_].Get();
  if (FAILED(rb->Map(0, &read, &p))) {
    error = "Map disable readback failed";
    return true;
  }
  const bool suppressed = *static_cast<const uint8_t*>(p) != 0;
  D3D12_RANGE none{0, 0};
  rb->Unmap(0, &none);
  return suppressed;
}


uint8_t* Gpu::mapColor(std::string& error) {
  // Fill the next staging stage so the pass already in flight can still be reading the previous one.
  colorStage_ ^= 1;
  mappedColorStage_ = colorStage_;
  void* p = nullptr;
  D3D12_RANGE none{0, 0};
  if (FAILED(colorUpload_[mappedColorStage_]->Map(0, &none, &p))) {
    error = "Map colour upload failed";
    return nullptr;
  }
  return static_cast<uint8_t*>(p);
}


void Gpu::unmapColor() { colorUpload_[mappedColorStage_]->Unmap(0, nullptr); }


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
  motionStage_ ^= 1;
  mappedMotionStage_ = motionStage_;
  void* p = nullptr;
  D3D12_RANGE none{0, 0};
  if (FAILED(motionUpload_[mappedMotionStage_]->Map(0, &none, &p))) {
    error = "Map motion upload failed";
    return nullptr;
  }
  return static_cast<uint8_t*>(p);
}


void Gpu::unmapMotion() { motionUpload_[mappedMotionStage_]->Unmap(0, nullptr); }


bool Gpu::begin(std::string& error) { return beginSlot(0, error); }


bool Gpu::beginSlot(uint32_t slot, std::string& error) {
  if (slot >= kRingSlots) {
    error = "pass ring slot out of range";
    return false;
  }
  if (listOpen_) {
    if (FAILED(list_->Close())) {
      error = "Close (leftover) failed";
      return false;
    }
    listOpen_ = false;
  }
  // A slot may only be recorded again once the GPU finished its previous submission; its allocator
  // cannot be reset while commands recorded against it are still in flight.
  if (ring_[slot].fenceValue != 0) {
    const uint64_t value = ring_[slot].fenceValue;
    if (fence_->GetCompletedValue() < value) {
      if (FAILED(fence_->SetEventOnCompletion(value, fenceEvent_))) {
        error = "SetEventOnCompletion failed";
        return false;
      }
      WaitForSingleObject(fenceEvent_, INFINITE);
    }
  }
  if (FAILED(ring_[slot].allocator->Reset())) {
    error = "CommandAllocator::Reset failed";
    return false;
  }
  if (FAILED(ring_[slot].list->Reset(ring_[slot].allocator.Get(), nullptr))) {
    error = "CommandList::Reset failed";
    return false;
  }
  activeSlot_ = slot;
  list_ = ring_[slot].list;
  listOpen_ = true;
  // Every pass writes its own timestamps; slots this pass skips stay unwritten.
  ring_[slot].marks = 0;
  return true;
}


void Gpu::mark(uint32_t index) {
  if (!profiling_) return;
  ring_[activeSlot_].marks |= 1u << index;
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
    copyUploadToTexture(motionUpload_[mappedMotionStage_].Get(), motionFootprint_, motion_.Get(),
                        motionState_);
    motionCopied_ = true;
  } else if (copyMotion) {
    copyUploadToTexture(motionUpload_[mappedMotionStage_].Get(), motionFootprint_, motion_.Get(),
                        motionState_);
  }
  if (std::getenv("VDLSSG_ANR_MV_DIAG") != nullptr) {
    void* p = nullptr;
    D3D12_RANGE none{0, 0};
    if (SUCCEEDED(motionUpload_[mappedMotionStage_]->Map(0, &none, &p)) && p != nullptr) {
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
      motionUpload_[mappedMotionStage_]->Unmap(0, nullptr);
      FGLOG_I("vdlssg", "diag: single copyMotion=%d mean uv=(%.3f,%.3f) nonzero=%.1f%%",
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


void Gpu::recordXeMfgInputs() {
  transition(depth_.Get(), depthState_, D3D12_RESOURCE_STATE_COPY_DEST);
  transition(motion_.Get(), motionState_, D3D12_RESOURCE_STATE_COPY_DEST);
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
  if (yuvInPending_) {
    // The host left planar YUV in the staging buffer for the GPU to convert; it is already
    // mapped into the colour texture by the time this returns.
    recordGpuYuvUpload(yuvInFormat_);
    return;
  }
  if (!colorUpload_[mappedColorStage_]) return;
  copyUploadToTexture(colorUpload_[mappedColorStage_].Get(), colorFootprint_, color_.Get(),
                      colorState_);
}


bool Gpu::submit(std::string& error) {
  if (!listOpen_) {
    error = "no open command list";
    return false;
  }
  const uint32_t slot = activeSlot_;
  if (profiling_) {
    list_->ResolveQueryData(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 4,
                            ring_[slot].queryReadback.Get(), 0);
  }
  const HRESULT r = list_->Close();
  listOpen_ = false;
  if (FAILED(r)) {
    error = hr("Close", r);
    return false;
  }
  ID3D12CommandList* lists[] = {list_.Get()};
  queue_->ExecuteCommandLists(1, lists);
  // The shared hand-off fence is signalled after the list so any copy-out it recorded is visible
  // before the other API sees the value.
  if (pendingResidentSignal_ != 0) {
    if (residentFence_) queue_->Signal(residentFence_.Get(), pendingResidentSignal_);
    pendingResidentSignal_ = 0;
  }
  const uint64_t value = ++fenceValue_;
  if (FAILED(queue_->Signal(fence_.Get(), value))) {
    error = "Signal failed";
    return false;
  }
  ring_[slot].fenceValue = value;
  return true;
}


bool Gpu::waitSlot(uint32_t slot, std::string& error) {
  if (slot >= kRingSlots) {
    error = "pass ring slot out of range";
    return false;
  }
  const uint64_t value = ring_[slot].fenceValue;
  if (value != 0 && fence_->GetCompletedValue() < value) {
    if (FAILED(fence_->SetEventOnCompletion(value, fenceEvent_))) {
      error = "SetEventOnCompletion failed";
      return false;
    }
    WaitForSingleObject(fenceEvent_, INFINITE);
  }
  readbackSlot_ = slot;
  if (profiling_) resolveSlot(slot);
  return true;
}


void Gpu::resolveSlot(uint32_t slot) {
  if (!profiling_ || slot >= kRingSlots) return;
  resolveTimings(slot);
}


void Gpu::drain() {
  if (!fence_ || !queue_) return;
  for (uint32_t i = 0; i < kRingSlots; ++i) {
    const uint64_t value = ring_[i].fenceValue;
    if (value != 0 && fence_->GetCompletedValue() < value) {
      if (SUCCEEDED(fence_->SetEventOnCompletion(value, fenceEvent_))) {
        WaitForSingleObject(fenceEvent_, INFINITE);
      }
    }
  }
}


bool Gpu::endAndWait(std::string& error) {
  if (!submit(error)) return false;
  return waitSlot(activeSlot_, error);
}


void Gpu::resolveTimings(uint32_t slot) {
  void* p = nullptr;
  D3D12_RANGE read{0, 4 * sizeof(uint64_t)};
  ID3D12Resource* qr = ring_[slot].queryReadback.Get();
  if (FAILED(qr->Map(0, &read, &p))) {
    ring_[slot].timings.valid = false;
    return;
  }
  const auto* t = static_cast<const uint64_t*>(p);
  const double scale = 1000.0 / double(timestampFrequency_);

  // A pass only writes the marks it reaches: the reset pass skips 3 (it reads nothing back).
  // Unwritten slots hold whatever the previous pass left there, so compare the mask first and
  // never subtract across a gap - that would wrap around as unsigned.
  const uint32_t marks = ring_[slot].marks;
  const auto bit = [marks](uint32_t i) { return (marks & (1u << i)) != 0; };
  const auto span = [&](uint32_t from, uint32_t to) -> double {
    if (!bit(from) || !bit(to) || t[to] < t[from]) return 0.0;
    return double(t[to] - t[from]) * scale;
  };

  GpuTimings& tm = ring_[slot].timings;
  tm.uploadMs = span(0, 1);
  tm.evaluateMs = span(1, 2);
  tm.copyMs = span(2, 3);
  tm.totalMs = span(0, 3);
  if (tm.totalMs == 0.0) tm.totalMs = span(0, 2);
  if (tm.totalMs == 0.0) tm.totalMs = tm.uploadMs;
  tm.valid = bit(1) || bit(2);
  timings_ = tm;
  D3D12_RANGE none{0, 0};
  qr->Unmap(0, &none);
}


const uint8_t* Gpu::mapReadback(std::string& error) {
  void* p = nullptr;
  // The read range must cover the whole placed footprint (rows are padded to the copy pitch).
  D3D12_RANGE read{0, size_t(colorUploadBytes_)};
  ID3D12Resource* rb = readback_[readbackSlot_].Get();
  if (FAILED(rb->Map(0, &read, &p))) {
    error = "Map readback failed";
    return nullptr;
  }
  return static_cast<const uint8_t*>(p);
}


void Gpu::unmapReadback() {
  D3D12_RANGE none{0, 0};
  readback_[readbackSlot_]->Unmap(0, &none);
}
}  // namespace vdlssg