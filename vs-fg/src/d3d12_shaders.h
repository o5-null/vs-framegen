// The HLSL sources d3d12_ctx.cpp needs. They are data, not logic: the same shader is compiled by
// more than one enable*() call (the shared-texture pass alone builds five pipelines), so they live
// in one place instead of beside whichever function happened to need them first.
#pragma once

namespace vdlssg {
namespace shaders {
extern const char* kYuv420Shader;
extern const char* kYuv420Shader8;
extern const char* kResampleShader;
extern const char* kYuvToRgbShader;
extern const char* kYuvBufferToRgbShader;
extern const char* kRgbToSharedShader;
extern const char* kRgbToYuv420Shader;
extern const char* kLumaShader;
extern const char* kRgbToLumaShader;
extern const char* kCutDiffShader;
}  // namespace shaders
}  // namespace vdlssg
