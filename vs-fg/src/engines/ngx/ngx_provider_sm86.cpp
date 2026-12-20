// The Sm86 provider: the historical dlssg_for_sm86 path behind the NgxProvider interface.
//
// Behaviour is intentionally identical to the pre-provider ngx_session.cpp:
//   - activate(): loadProxy() already happened in the session (preset + version.dll load), so this
//     only takes the process-wide NGX lease on the device and reads the capability parameters.
//   - createFeature(): AllocateParameters + NGX_D3D12_CREATE_DLSSG, with the command list
//     submit/wait driven by the session (the provider only records and returns the NGX result).
//   - evaluate()/releaseFeature(): direct NGX calls, exactly as before.
//
// The session owns the Gpu (command list submit/wait) and the proxy preload/preset because those
// depend on session state (rgb10, adapter selection, VDLSSG_NO_PROXY). Keeping them there means the
// default path does not change a single call or ordering.

#include "engines/ngx/ngx_provider.h"
#include "engines/ngx/ngx_internal.h"
#include "engines/ngx/ngx_lease.h"

#include <cstdio>

namespace vdlssg {
namespace {

std::string describeNgx(const char* stage, NVSDK_NGX_Result result) {
  char buf[256];
  std::snprintf(buf, sizeof(buf), "%s failed (NGX 0x%08x)", stage, static_cast<unsigned>(result));
  return buf;
}

class Sm86Provider final : public NgxProvider {
 public:
  NgxProviderKind kind() const override { return NgxProviderKind::Sm86; }

  bool activate(const NgxProviderConfig& config, std::string& error) override {
    if (!config.device) {
      error = "vdlssg: NGX needs a device";
      return false;
    }
    if (!ngxLease) {
      ngxLease = ngxLeaseAcquire(config.device, config.proxyDir, config.log, error);
      if (!ngxLease) return false;
    }
    if (!capabilities_) {
      const NVSDK_NGX_Result r = NVSDK_NGX_D3D12_GetCapabilityParameters(&capabilities_);
      if (NVSDK_NGX_FAILED(r)) {
        error = describeNgx("GetCapabilityParameters", r);
        return false;
      }
      int maxInterp = 1;
      if (!NVSDK_NGX_FAILED(capabilities_->Get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax,
                                              &maxInterp)) &&
          maxInterp > 0) {
        multiFrameCountMax_ = uint32_t(maxInterp);
      } else {
        // The parameter is optional; without it only the plain 2x midpoint is safe to ask for.
        multiFrameCountMax_ = 1;
      }
    }
    return true;
  }

  void deactivate() override {
    if (capabilities_) {
      NVSDK_NGX_D3D12_DestroyParameters(capabilities_);
      capabilities_ = nullptr;
    }
    if (ngxLease) {
      ngxLeaseRelease(ngxLease);
      ngxLease = nullptr;
    }
  }

  uint32_t multiFrameCountMax() override { return multiFrameCountMax_; }
  NVSDK_NGX_Parameter* capabilities() override { return capabilities_; }

  bool createFeature(ID3D12GraphicsCommandList* list, uint32_t width, uint32_t height,
                      DXGI_FORMAT backbufferFormat, NgxDlssgFeature& out,
                      std::string& error) override {
    out = NgxDlssgFeature{};
    NVSDK_NGX_Parameter* params = nullptr;
    NVSDK_NGX_Result r = NVSDK_NGX_D3D12_AllocateParameters(&params);
    if (NVSDK_NGX_FAILED(r) || !params) {
      error = describeNgx("AllocateParameters", r);
      return false;
    }
    NVSDK_NGX_DLSSG_Create_Params create{};
    create.Width = create.RenderWidth = width;
    create.Height = create.RenderHeight = height;
    create.NativeBackbufferFormat = backbufferFormat;
    create.DynamicResolutionScaling = 0;
    params->Set(NVSDK_NGX_DLSSG_Parameter_Width, width);
    params->Set(NVSDK_NGX_DLSSG_Parameter_Height, height);

    NVSDK_NGX_Handle* feature = nullptr;
    r = NGX_D3D12_CREATE_DLSSG(list, 1, 1, &feature, params, &create);
    if (NVSDK_NGX_FAILED(r) || !feature) {
      error = describeNgx("CreateDlssgFeature", r);
      NVSDK_NGX_D3D12_DestroyParameters(params);
      return false;
    }
    out.handle = feature;
    out.params = params;
    return true;
  }

  void releaseFeature(NgxDlssgFeature& feature) override {
    if (feature.handle) {
      NVSDK_NGX_D3D12_ReleaseFeature(feature.handle);
      feature.handle = nullptr;
    }
    if (feature.params) {
      NVSDK_NGX_D3D12_DestroyParameters(feature.params);
      feature.params = nullptr;
    }
  }

  NVSDK_NGX_Result evaluate(ID3D12GraphicsCommandList* list, NgxDlssgFeature& feature,
                            NVSDK_NGX_D3D12_DLSSG_Eval_Params& eval,
                            NVSDK_NGX_DLSSG_Opt_Eval_Params& opt) override {
    return NGX_D3D12_EVALUATE_DLSSG(list, feature.handle, feature.params, &eval, &opt);
  }

 private:
  void* ngxLease = nullptr;
  NVSDK_NGX_Parameter* capabilities_ = nullptr;
  uint32_t multiFrameCountMax_ = 1;
};

}  // namespace

std::unique_ptr<NgxProvider> createSm86Provider() {
  return std::unique_ptr<NgxProvider>(new Sm86Provider());
}

}  // namespace vdlssg
