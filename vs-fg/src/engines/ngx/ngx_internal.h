// What ngx_session.cpp shares with the translation units split off it: the proxy/adapter setup, the
// eval-option builder, the affine fit, and the colour-transfer implementation that the
// ngx_session.h wrappers call.
#pragma once

#include <Windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <string>

#include <nvsdk_ngx_helpers_dlssg.h>

#include "engines/ngx/ngx_session.h"

namespace vdlssg {

// Trace switch shared by every ngx translation unit (VDLSSG_LOG-style opt-in).
extern std::atomic<bool> g_logEnabled;

// Process-wide flag: the mfg provider's Vulkan channel owns the NGX runtime. The D3D12-only SR
// session checks it before creating its feature (sr_order=1/DLAA lazy creation).
bool mfgVulkanChannelActive();
void setMfgVulkanChannelActive(bool active);

bool loadProxy(const std::wstring& proxyDir, HMODULE& module, std::string& error);
int applyPreset(const std::wstring& proxyDir, int requested, std::string& error);
bool proxyInstallLuid(const std::wstring& proxyDir, LUID& luid, bool* ownRecord);
const char* presetName(int preset);

// Holding this across the INI patch and the proxy's install keeps two processes from reading each
// other's value: the preset is per process, the INI is per pack.
struct PresetLock {
  HANDLE handle = nullptr;
  ~PresetLock() {
    if (!handle) return;
    ReleaseMutex(handle);
    CloseHandle(handle);
  }
  bool acquire(std::string& error) {
    handle = CreateMutexW(nullptr, FALSE, L"Local\\vs-fg-preset-ini");
    if (!handle) {
      error = "CreateMutexW failed while pinning the DLSS-G preset";
      return false;
    }
    const DWORD wait = WaitForSingleObject(handle, 120000);
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
      CloseHandle(handle);
      handle = nullptr;
      error = "timed out waiting for another process to pin its DLSS-G preset";
      return false;
    }
    return true;
  }
};
bool pickAdapterMatching(Microsoft::WRL::ComPtr<IDXGIAdapter1>& adapter, bool matchLowLuid, unsigned long lowLuid,
                         UINT* indexOut, std::string& error);
bool resolveAdapterLocal(const Config& config, Microsoft::WRL::ComPtr<IDXGIAdapter1>& adapter, std::string& error);
bool resolveAdapter(const Config& config, IUnknown** adapterOut, std::string& error);

void buildEvalOptions(NVSDK_NGX_DLSSG_Opt_Eval_Params& o, uint32_t width, uint32_t height,
                      bool reset, int camera, const float affine[6]);
bool fitGlobalAffineLocal(const PlaneView& mv, uint32_t width, uint32_t height, float out[6]);

// Zero the motion input when the caller supplies none. The default lives here so the definition in
// ngx_color_io.cpp can leave it off.
bool fillConstantInputs(Gpu& gpu, uint32_t width, uint32_t height, std::string& error,
                        bool motion = true);

// Colour transfer implementations, shared with the wrappers in ngx_session.h.
bool UploadColorImpl(Gpu& gpu, const PlaneView& frame, uint32_t srcWidth, uint32_t srcHeight,
                     uint32_t width, uint32_t height, const ColorFormat& format,
                     std::string& error, const SrTarget* sr);
bool ReadbackColorImpl(Gpu& gpu, const PlaneSink& out, uint32_t width, uint32_t height,
                       const ColorFormat& format, std::string& error, const SrTarget* sr);
bool UploadMotionImpl(Gpu& gpu, const PlaneView& mv, std::string& error, const SrTarget* sr,
                      uint32_t srcWidth, uint32_t srcHeight, bool always);

}  // namespace vdlssg
