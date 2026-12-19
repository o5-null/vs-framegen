// Process-wide NGX lifetime: see ngx_lease.h for why this is one lease and not a per-session flag.
#include "engines/ngx/ngx_lease.h"

#include "common/fg_types.h"     // Engine
#include "engines/ngx/ngx_session.h"  // ngxLogCallback, kNgxProjectId
#include "common/fg_log.h"

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers_d3d.h>

#include <windows.h>

#include <cstdio>
#include <mutex>
#include <string>

namespace vdlssg {
namespace {

// The project id the pack registers with NGX (the same value ngx_session.cpp passes). Kept here so
// the lease does not depend on ngx_session.cpp's private constant.
constexpr unsigned kNgxProjectId = 102100511;

// NGX wants a plain function pointer. ngxLogCallback takes int for level and source so this file
// need not see the NGX SDK headers, so bridge it to the SDK's enum types here.
void NVSDK_CONV leaseLogCallback(const char* message, NVSDK_NGX_Logging_Level level,
                                 NVSDK_NGX_Feature source) {
  ngxLogCallback(message, int(level), int(source));
}

std::mutex g_lock;
ID3D12Device* g_device = nullptr;  // the device NGX is (or will be) initialised on
bool g_ready = false;              // Init succeeded and Shutdown1 has not run since
int g_refs = 0;
// The named mutex that marks this plugin family as the process's NGX user, so vdlssg and vxessfg
// cannot both claim the core: whichever loads a proxy first fixes the proxy's Engine=, and the
// other's feature requests then fail with an opaque NGX code.
HANDLE g_slot = nullptr;
// Set once an Init failed. NGX refuses to serve again after a failed or cycled init in the same
// process, so a later attempt is refused here instead of hammering the runtime.
std::string g_poison;
// The lease handle is process-wide state, not a per-caller object: one sentinel address that every
// holder gets, so release() cannot free anything. Shared with sr_session.cpp, which hands its own
// sentinel back to release().
char g_token = 0;
void* const g_leaseHandle = &g_token;

std::string describeNgx(const char* stage, NVSDK_NGX_Result r) {
  char buf[256];
  std::snprintf(buf, sizeof(buf), "%s failed (NGX 0x%08x)", stage, static_cast<unsigned>(r));
  return buf;
}

bool claimSlot(fg::Engine engine, std::string& error) {
  if (g_slot) return true;
  const bool wantDlss = engine == fg::Engine::Dlss;
  wchar_t name[64];
  swprintf(name, 64, L"Local\\vs-fg-ngx-%s-%lu", wantDlss ? L"dlss" : L"xess",
           GetCurrentProcessId());
  wchar_t other[64];
  swprintf(other, 64, L"Local\\vs-fg-ngx-%s-%lu", wantDlss ? L"xess" : L"dlss",
           GetCurrentProcessId());
  if (HANDLE taken = OpenMutexW(SYNCHRONIZE, FALSE, other)) {
    CloseHandle(taken);
    error = std::string("another NGX engine plugin (") + (wantDlss ? "vxessfg" : "vdlssg") +
            ") already initialized NGX in this process; NGX loads its core and snippet once per "
            "process, so load only one of vdlssg / vxessfg per script and compare them from "
            "separate runs";
    return false;
  }
  g_slot = CreateMutexW(nullptr, FALSE, name);
  return g_slot != nullptr;
}

void dropSlot() {
  if (g_slot) {
    CloseHandle(g_slot);  // NGX is down again, so another NGX engine plugin may claim the process
    g_slot = nullptr;
  }
}

}  // namespace

void* ngxLeaseAcquire(ID3D12Device* device, const std::wstring& proxyDir, bool log,
                      std::string& error) {
  std::lock_guard<std::mutex> guard(g_lock);
  if (!device) {
    error = "vdlssg: NGX needs a device";
    return nullptr;
  }
  if (g_ready) {
    if (g_device != device) {
      // NGX binds its CUDA kernel chains to one device; a second device in the process made every
      // SR evaluate fail with NvAPI_D3D12_LaunchCuKernelChain status -1.
      error = "vdlssg: NGX is already initialised on another device in this process";
      return nullptr;
    }
    ++g_refs;  // the same device: share the initialised core
    return g_leaseHandle;
  }
  if (!g_poison.empty()) {
    error = g_poison;
    return nullptr;
  }
  if (g_device && g_device != device) {
    // A session published its device before NGX came up (the frame generator does) and this caller
    // made another one: NGX can only live on one of them.
    error = "vdlssg: NGX is bound to another device in this process";
    return nullptr;
  }
  if (!claimSlot(fg::Engine::Dlss, error)) return nullptr;

  // Same search paths the frame generator hands to NGX: the proxy sits in the plugin folder and
  // installs the DLSS runtime under dlssg_sm86\runtime. The SR snippet (nvngx_dlss.dll) is there too.
  const std::wstring runtimeDir = proxyDir + L"\\dlssg_sm86\\runtime";
  const wchar_t* paths[] = {proxyDir.c_str(), runtimeDir.c_str()};
  NVSDK_NGX_FeatureCommonInfo common{};
  common.PathListInfo = {paths, 2};
  common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
  common.LoggingInfo.DisableOtherLoggingSinks = true;
  common.LoggingInfo.LoggingCallback = &leaseLogCallback;

  wchar_t temp[MAX_PATH + 1]{};
  if (!GetTempPathW(MAX_PATH, temp)) {
    error = "GetTempPathW failed";
    dropSlot();
    return nullptr;
  }
  const NVSDK_NGX_Result r =
      NVSDK_NGX_D3D12_Init(kNgxProjectId, temp, device, &common, NVSDK_NGX_Version_API);
  if (NVSDK_NGX_FAILED(r)) {
    error = describeNgx("NVSDK_NGX_D3D12_Init", r);
    // Recorded because nothing in this process can recover from it: every later Init is refused.
    g_poison = error + "; NGX cannot be initialised again in this process, restart the player";
    dropSlot();
    return nullptr;
  }
  g_device = device;
  g_ready = true;
  g_refs = 1;
  if (log) {
    // Which core answered, and so which exports a plain GetProcAddress on nvngx.dll would reach.
    HMODULE nvngx = GetModuleHandleW(L"nvngx.dll");
    HMODULE core = GetModuleHandleW(L"_nvngx.dll");
    wchar_t nvngxPath[MAX_PATH]{}, corePath[MAX_PATH]{};
    if (nvngx) GetModuleFileNameW(nvngx, nvngxPath, MAX_PATH);
    if (core) GetModuleFileNameW(core, corePath, MAX_PATH);
    FGLOG_I("vdlssg", "NGX initialised (nvngx=%ls, core=%ls)",
                 nvngx ? nvngxPath : L"absent", core ? corePath : L"absent");
  }
  return g_leaseHandle;
}

void ngxLeaseRelease(void* lease) {
  if (lease != g_leaseHandle) return;
  std::lock_guard<std::mutex> guard(g_lock);
  if (!g_ready) return;
  if (--g_refs > 0) return;
  // Last reference: bring NGX down. Nothing tears it down speculatively -- a Shutdown1 followed by an
  // Init in the same process is exactly what NGX does not serve (measured 2026-12-09).
  if (g_device) NVSDK_NGX_D3D12_Shutdown1(g_device);
  g_ready = false;
  g_refs = 0;
  dropSlot();
  // The device pointer stays, so a later session still has to match it.
}

void* ngxLeaseHandle() { return g_leaseHandle; }

bool ngxLeaseReady() {
  std::lock_guard<std::mutex> guard(g_lock);
  return g_ready;
}

ID3D12Device* ngxLeaseDevice() {
  std::lock_guard<std::mutex> guard(g_lock);
  return g_device;
}

void ngxLeasePublishDevice(ID3D12Device* device) {
  if (!device) return;
  std::lock_guard<std::mutex> guard(g_lock);
  // A device published while NGX is already up on a different one is not adoptable: NGX's CUDA
  // kernel chains are bound to the device it initialised on. Keep the bound one so the late SR
  // session hears about the mismatch instead of quietly running on a second device.
  if (g_ready && g_device && g_device != device) return;
  g_device = device;
}

ID3D12Device* ngxLeaseSharedDevice() {
  std::lock_guard<std::mutex> guard(g_lock);
  return g_device;
}

// Claiming the slot is what the frame generator does in init(), before it loads the proxy: whichever
// engine comes first fixes the proxy's Engine= for the process, and the other plugin has to hear about
// it. acquire() claims for DLSS itself, so a later SR-only process and a generator cannot fight.
bool ngxLeaseClaimSlot(fg::Engine engine, std::string& error) {
  std::lock_guard<std::mutex> guard(g_lock);
  if (g_slot) return true;  // already ours: a second session of the same engine is fine
  return claimSlot(engine, error);
}

}  // namespace vdlssg
