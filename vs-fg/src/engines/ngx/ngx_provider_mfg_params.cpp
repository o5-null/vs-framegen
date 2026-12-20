// DLSS-G evaluation parameter marshalling for the MFG-Unlocker style NGX provider.
#include "engines/ngx/ngx_provider_mfg_internal.h"

namespace vdlssg {
namespace {
// Sets the same parameter keys NGX_D3D12_EVALUATE_DLSSG fills in before calling the runtime. The
// shim's inline helper would call NVSDK_NGX_D3D12_EvaluateFeature_C, which on this build lands in
// nvsdk_ngx_d.lib and hence the stock NGX core; the provider's own EvaluateFeature reads these
// keys back out of the host-owned parameter object, so the keys (nvsdk_ngx_defs_dlssg.h) are what
// matters, not which helper wrote them.
void setResource(NVSDK_NGX_Parameter* p, const char* key, ID3D12Resource* value) {
  NVSDK_NGX_Parameter_SetD3d12Resource(p, key, value);
}
void setUI(NVSDK_NGX_Parameter* p, const char* key, unsigned int value) {
  NVSDK_NGX_Parameter_SetUI(p, key, value);
}
void setF(NVSDK_NGX_Parameter* p, const char* key, float value) {
  NVSDK_NGX_Parameter_SetF(p, key, value);
}
void setMatrix(NVSDK_NGX_Parameter* p, const char* key, float (&m)[4][4]) {
  NVSDK_NGX_Parameter_SetVoidPointer(p, key, m);
}
void setSubrect(NVSDK_NGX_Parameter* p, const char* baseX, const char* baseY, const char* width,
                const char* height, int bx, int by, unsigned int w, unsigned int h) {
  setUI(p, baseX, unsigned(bx));
  setUI(p, baseY, unsigned(by));
  setUI(p, width, w);
  setUI(p, height, h);
}
}  // namespace

// One NVSDK_NGX_DLSSG_Opt_Eval_Params -> NVSDK_NGX_Parameter, key for key, following the order
// and conversions of NGX_D3D12_EVALUATE_DLSSG (nvsdk_ngx_helpers_dlssg_d3d.h).
void fillEvalOptions(NVSDK_NGX_Parameter* p, const NVSDK_NGX_DLSSG_Opt_Eval_Params& o) {
  setUI(p, NVSDK_NGX_DLSSG_Parameter_MultiFrameCount, o.multiFrameCount);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_MultiFrameIndex, o.multiFrameIndex);
  setMatrix(p, NVSDK_NGX_DLSSG_Parameter_CameraViewToClip, const_cast<float(&)[4][4]>(o.cameraViewToClip));
  setMatrix(p, NVSDK_NGX_DLSSG_Parameter_ClipToCameraView, const_cast<float(&)[4][4]>(o.clipToCameraView));
  setMatrix(p, NVSDK_NGX_DLSSG_Parameter_ClipToLensClip, const_cast<float(&)[4][4]>(o.clipToLensClip));
  setMatrix(p, NVSDK_NGX_DLSSG_Parameter_ClipToPrevClip, const_cast<float(&)[4][4]>(o.clipToPrevClip));
  setMatrix(p, NVSDK_NGX_DLSSG_Parameter_PrevClipToClip, const_cast<float(&)[4][4]>(o.prevClipToClip));
  setF(p, NVSDK_NGX_DLSSG_Parameter_JitterOffsetX, o.jitterOffset[0]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_JitterOffsetY, o.jitterOffset[1]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_MvecScaleX, o.mvecScale[0]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_MvecScaleY, o.mvecScale[1]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraPinholeOffsetX, o.cameraPinholeOffset[0]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraPinholeOffsetY, o.cameraPinholeOffset[1]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraPosX, o.cameraPos[0]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraPosY, o.cameraPos[1]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraPosZ, o.cameraPos[2]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraUpX, o.cameraUp[0]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraUpY, o.cameraUp[1]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraUpZ, o.cameraUp[2]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraRightX, o.cameraRight[0]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraRightY, o.cameraRight[1]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraRightZ, o.cameraRight[2]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraFwdX, o.cameraFwd[0]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraFwdY, o.cameraFwd[1]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraFwdZ, o.cameraFwd[2]);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraNear, o.cameraNear);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraFar, o.cameraFar);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraFOV, o.cameraFOV);
  setF(p, NVSDK_NGX_DLSSG_Parameter_CameraAspectRatio, o.cameraAspectRatio);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_ColorBuffersHDR, o.colorBuffersHDR);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_DepthInverted, o.depthInverted);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_CameraMotionIncluded, o.cameraMotionIncluded);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_Reset, o.reset);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_AutomodeOverrideReset, o.automodeOverrideReset);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_NotRenderingGameFrames, o.notRenderingGameFrames);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_OrthoProjection, o.orthoProjection);
  setF(p, NVSDK_NGX_DLSSG_Parameter_MvecInvalidValue, o.motionVectorsInvalidValue);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_MvecDilated, o.motionVectorsDilated);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_MenuDetectionEnabled, o.menuDetectionEnabled);
  setSubrect(p, NVSDK_NGX_DLSSG_Parameter_MVecsSubrectBaseX, NVSDK_NGX_DLSSG_Parameter_MVecsSubrectBaseY,
             NVSDK_NGX_DLSSG_Parameter_MVecsSubrectWidth, NVSDK_NGX_DLSSG_Parameter_MVecsSubrectHeight,
             o.mvecsSubrectBase.X, o.mvecsSubrectBase.Y, o.mvecsSubrectSize.Width, o.mvecsSubrectSize.Height);
  setSubrect(p, NVSDK_NGX_DLSSG_Parameter_DepthSubrectBaseX, NVSDK_NGX_DLSSG_Parameter_DepthSubrectBaseY,
             NVSDK_NGX_DLSSG_Parameter_DepthSubrectWidth, NVSDK_NGX_DLSSG_Parameter_DepthSubrectHeight,
             o.depthSubrectBase.X, o.depthSubrectBase.Y, o.depthSubrectSize.Width, o.depthSubrectSize.Height);
  setSubrect(p, NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectBaseX, NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectBaseY,
             NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectWidth, NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectHeight,
             o.hudLessSubrectBase.X, o.hudLessSubrectBase.Y, o.hudLessSubrectSize.Width, o.hudLessSubrectSize.Height);
  setSubrect(p, NVSDK_NGX_DLSSG_Parameter_UISubrectBaseX, NVSDK_NGX_DLSSG_Parameter_UISubrectBaseY,
             NVSDK_NGX_DLSSG_Parameter_UISubrectWidth, NVSDK_NGX_DLSSG_Parameter_UISubrectHeight,
             o.uiSubrectBase.X, o.uiSubrectBase.Y, o.uiSubrectSize.Width, o.uiSubrectSize.Height);
  setSubrect(p, NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectBaseX, NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectBaseY,
             NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectWidth, NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectHeight,
             o.uiAlphaSubrectBase.X, o.uiAlphaSubrectBase.Y, o.uiAlphaSubrectSize.Width, o.uiAlphaSubrectSize.Height);
  setSubrect(p, NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectBaseX,
             NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectBaseY,
             NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectWidth,
             NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectHeight,
             o.bidirectionalDistFieldSubrectBase.X, o.bidirectionalDistFieldSubrectBase.Y,
             o.bidirectionalDistFieldSubrectSize.Width, o.bidirectionalDistFieldSubrectSize.Height);
  setUI(p, NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField_LowPrecision_IsLowPrecision,
        o.bidirectionalDistFieldPrecisionInfo.IsLowPrecision);
  setF(p, NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField_LowPrecision_Bias,
       o.bidirectionalDistFieldPrecisionInfo.Bias);
  setF(p, NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField_LowPrecision_Scale,
       o.bidirectionalDistFieldPrecisionInfo.Scale);
  setF(p, NVSDK_NGX_DLSSG_Parameter_MinRelativeLinearDepthObjectSeparation,
       o.minRelativeLinearDepthObjectSeparation);
  setSubrect(p, NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectBaseX,
             NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectBaseY,
             NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectWidth,
             NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectHeight,
             o.backbufferSubrectBase.X, o.backbufferSubrectBase.Y, o.backbufferSubrectSize.Width,
             o.backbufferSubrectSize.Height);
  setSubrect(p, NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectBaseX,
             NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectBaseY,
             NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectWidth,
             NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectHeight,
             o.outputInterpSubrectBase.X, o.outputInterpSubrectBase.Y, o.outputInterpSubrectSize.Width,
             o.outputInterpSubrectSize.Height);
  setSubrect(p, NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectBaseX,
             NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectBaseY,
             NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectWidth,
             NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectHeight,
             o.outputRealSubrectBase.X, o.outputRealSubrectBase.Y, o.outputRealSubrectSize.Width,
             o.outputRealSubrectSize.Height);
}

void fillEvalResources(NVSDK_NGX_Parameter* p, const NVSDK_NGX_D3D12_DLSSG_Eval_Params& e) {
  setResource(p, NVSDK_NGX_DLSSG_Parameter_Backbuffer, e.pBackbuffer);
  setResource(p, NVSDK_NGX_DLSSG_Parameter_MVecs, e.pMVecs);
  setResource(p, NVSDK_NGX_DLSSG_Parameter_Depth, e.pDepth);
  setResource(p, NVSDK_NGX_DLSSG_Parameter_HUDLess, e.pHudless);
  setResource(p, NVSDK_NGX_DLSSG_Parameter_UI, e.pUI);
  setResource(p, NVSDK_NGX_DLSSG_Parameter_UIAlpha, e.pUIAlpha);
  setResource(p, NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField, e.pBidirectionalDistortionField);
  setResource(p, NVSDK_NGX_DLSSG_Parameter_OutputInterpolated, e.pOutputInterpFrame);
  setResource(p, NVSDK_NGX_DLSSG_Parameter_OutputReal, e.pOutputRealFrame);
  setResource(p, NVSDK_NGX_DLSSG_Parameter_OutputDisableInterpolation, e.pOutputDisableInterpolation);
}

}  // namespace vdlssg
