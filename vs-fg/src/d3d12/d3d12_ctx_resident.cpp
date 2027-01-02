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
// The GPU-resident path: the render thread submits, this side only records waits and copies, and
// the multi-frame host shape that feeds it. Split out of d3d12_ctx.cpp.
namespace vdlssg {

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
  // a CUDA_D3D12_FENCE semaphore. A D3D12 fence can only be shared (CreateSharedHandle) when it
  // was created with D3D12_FENCE_FLAG_SHARED; without the flag the export fails and the whole
  // hand-off silently falls back to host synchronisation.
  if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&residentFence_)))) {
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
  // The copy is only recorded here; the signal is emitted by submit() right after the list is
  // executed, otherwise it would be queued ahead of the copy-out itself.
  if (residentFence_ && cudaValue) pendingResidentSignal_ = cudaValue;
}

Gpu::~Gpu() {
  // A prefetched pass may still be in flight when the filter goes away; wait it out before the
  // ring's resources are released.
  drain();
  releaseResident(false);
}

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
  dst.pResource = readback_[activeSlot_].Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint = colorFootprint_;
  D3D12_TEXTURE_COPY_LOCATION src{};
  src.pResource = output_.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.SubresourceIndex = 0;
  list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  mark(3);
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
    copyUploadToTexture(motionUpload_[mappedMotionStage_].Get(), motionFootprint_, motion_.Get(),
                        motionState_);
    motionCopied_ = true;
  } else if (copyMotion) {
    copyUploadToTexture(motionUpload_[mappedMotionStage_].Get(), motionFootprint_, motion_.Get(),
                        motionState_);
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
