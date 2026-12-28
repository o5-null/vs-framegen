// lsfg_yuv_convert.h - GPU-side YUV420P8 <-> RGBA8 conversion for the LSFG CPU path.
//
// The LSFG engines read RGBA8 source images and write an RGBA8 output image. The CPU path used to
// convert YUV <-> RGBA8 on the host (common/yuv_matrix.h, common/yuv_pack420.h), which dominated
// the per-frame cost at 1080p/4K. YuvConvert runs the same conversion in two compute shaders
// (shaders/*.comp, embedded SPIR-V in lsfg_yuv_shaders.h) on the same queue: the upload slots hold
// packed 8-bit 4:2:0 YUV planes and are converted into the source image layers at pre-pass time,
// and the generated frame is converted into packed YUV in the readback buffer so the host only
// copies rows. The arithmetic mirrors the CPU AVX2 kernels operation for operation.
#pragma once

#include "engines/lsfg/lsfg_vk.h"

#include <cstdint>
#include <string>

namespace lsfg {

// Parameters of the 8-bit 4:2:0 YUV <-> RGBA8 conversion, filled from fg::yuvQuant /
// fg::yuvCoefficients (common/yuv_matrix.h) by the session.
struct YuvConvertParams {
  float kr = 0.2126f, kg = 0.7152f, kb = 0.0722f;
  float lumaOffset = 16.0f, lumaScale = 1.0f / 219.0f;   // YUV -> RGB (decode)
  float chromaOffset = 128.0f, chromaScale = 1.0f / 224.0f;
  float lumaOutOffset = 16.0f, lumaOutScale = 219.0f;    // RGB -> YUV (encode)
  float chromaOutOffset = 128.0f, chromaOutScale = 224.0f;
  float shiftY = 0.0f;  // chromaLocation top-left (2): 1.0, left (0): 0.0
};

class YuvConvert {
 public:
  // Creates the two compute pipelines and the descriptor sets. uploadBuf and readbackBufs are the
  // CPU-path staging buffers (storage-buffer usage), sourceImage the engine input image (RGBA8,
  // two layers, storage-image usage), outputImage the generated-frame image (RGBA8, storage-image
  // usage). slotCount is the number of readback slots (1 or 2).
  bool init(VkDeviceCtx* ctx, uint32_t width, uint32_t height, int slotCount, VkBuffer uploadBuf,
            VkImage sourceImage, VkImage outputImage, const VkBuffer* readbackBufs,
            std::string& error);
  void shutdown();
  bool valid() const { return inPipe_ != VK_NULL_HANDLE; }

  // Records the YUV -> source layer conversions of a pair: the current frame in upload slot
  // curSlot goes to source layer curLayer; the previous frame in the other upload slot goes to
  // prevLayer only when convertPrev is true (the previous pair's current conversion is still in
  // that layer when the session reused the packed previous frame). The packed YUV slots are first
  // copied by the DMA engine into a device-local staging buffer: shader loads from host-visible
  // memory run at a fraction of PCIe bandwidth (~5 GB/s measured at 4K), the copy does not. Ends
  // with the compute->compute barrier that makes the layers visible to the pre-pass shaders.
  void recordUpload(VkCommandBuffer cmd, int curSlot, uint32_t curLayer, uint32_t prevLayer,
                    const YuvConvertParams& p, bool convertPrev);
  // Records the output image -> packed YUV readback buffer conversion for `slot` (shader into a
  // device-local buffer, then a buffer copy into the host-visible readback buffer).
  void recordReadback(VkCommandBuffer cmd, int slot, const YuvConvertParams& p);

 private:
  // Push constant block shared by both shaders (76 bytes; matches the PC blocks in the .comp files).
  struct Push {
    uint32_t baseOffset, width, height, pad;
    float kr, kg, kb;
    float lumaOffset, lumaScale, chromaOffset, chromaScale;
    float lumaOutOffset, lumaOutScale, chromaOutOffset, chromaOutScale;
    float shiftY;
    float kgInv, cbDenInv, crDenInv;  // correctly rounded reciprocals for the Markstein division
  };
  void push(VkCommandBuffer cmd, uint32_t baseOffset, const YuvConvertParams& p) const;

  VkDeviceCtx* c_ = nullptr;
  uint32_t width_ = 0, height_ = 0;
  VkDeviceSize slotBytes_ = 0;    // stride of one upload slot in the pipeline's upload buffer (w*h*4)
  VkDeviceSize packedBytes_ = 0;  // packed YUV size of one frame (yStride*h + 2*cwStride*ch)
  VkBuffer uploadBuf_ = VK_NULL_HANDLE;  // host-visible packed YUV slots (owned by the pipeline)
  // Device-local copy of the packed upload slots: the input shader reads this instead of the
  // host-visible buffer (see recordUpload).
  VkBuffer uploadDevBuf_ = VK_NULL_HANDLE;
  VkDeviceMemory uploadDevMem_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
  VkPipelineLayout pipeLayout_ = VK_NULL_HANDLE;
  VkPipeline inPipe_ = VK_NULL_HANDLE;
  VkPipeline outPipe_ = VK_NULL_HANDLE;
  VkShaderModule inMod_ = VK_NULL_HANDLE;
  VkShaderModule outMod_ = VK_NULL_HANDLE;
  VkDescriptorPool pool_ = VK_NULL_HANDLE;
  VkDescriptorSet inSets_[2] = {};   // indexed by source layer
  VkDescriptorSet outSets_[2] = {};  // indexed by readback slot
  VkImageView sourceViews_[2] = {};  // per-layer 2D views of sourceImage
  VkImageView outputView_ = VK_NULL_HANDLE;
  // Device-local staging buffers the readback shader writes to. Shader stores to the host-visible
  // readback buffers are extremely slow over PCIe (measured ~15 ms per 1080p frame), so the shader
  // writes here and a vkCmdCopyBuffer (DMA) moves the result into the host mapping.
  VkBuffer yuvBufs_[2] = {};
  VkDeviceMemory yuvMems_[2] = {};
  VkBuffer readbackBufs_[2] = {};  // host-visible targets of the copy (owned by the pipeline)
};

}  // namespace lsfg
