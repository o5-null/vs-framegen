#pragma once
// Internal contract between the vvfg ABI 4 export layer (vfg_bridge.cpp) and the D3D11/CUDA stage
// (vfg_bridge_gpu.cpp). The ABI layer owns tickets, error text and session lifetime; this part owns
// the bridge's own D3D11 device, its video processor and the CUDA texture registrations.
//
// The data path stays on the GPU:
//   mpv shared NV12/P010 --VP--> bridge-owned R10G10B10A2 (registered) --cuMemcpy2D--> lane source
//   lane outputs --cuMemcpy2D--> bridge-owned R10G10B10A2 (registered) --VP--> mpv shared NV12/P010
// Shared D3D11 textures cannot be registered with CUDA (CUDA_ERROR_INVALID_HANDLE, see
// test/probe/vfgintexop.cpp), which is why the bridge owns the RGB textures in the middle.

#include "common/pk_abi.h"

#include "common/dispatch.h"

#include <string>

namespace vfg {
class VfgSession;
}

namespace vfgb {

struct Gpu;

// Creates the D3D11 device on the adapter desc names (LUID, else adapter_index) and the video processor.
// adapter_index receives the DXGI index, so the session creates its CUDA context on the same device.
Gpu* create(const vdlssg_bridge_desc* desc, const vdlssg_bridge_format& in,
            const vdlssg_bridge_format& out, int& adapter_index, std::string& error);

// ABI 5 desc settings; 0 disables the corresponding check. Env vars may still override later.
void settings(Gpu* gpu, float cut, float duplicate);

/* desc.flags 的 QUIET：attach 时把每对调试行强制关掉。 */
void set_quiet(Gpu* gpu, bool quiet);

// The D3D11 device the session's CUDA context must be created from (cuD3D11CtxCreate).
void* device(Gpu* gpu);

// Binds the session, creates the bridge-owned RGB textures and registers them in the session's context.
bool attach(Gpu* gpu, vfg::VfgSession* session, std::string& error);

// Same size only; colour metadata may change between frames.
bool configure(Gpu* gpu, const vdlssg_bridge_format& in, const vdlssg_bridge_format& out,
               std::string& error);

// Opens one output handle on the bridge device and checks format/size (submit-time validation).
bool check_output(Gpu* gpu, void* handle, const vdlssg_bridge_format& out, std::string& error);

// Drops the caches keyed by mpv's shared handles (textures, fences). Only after a drain: an execution
// in flight may still hold one. A seek replaces every handle, so without this they accumulate.
void reset_caches(Gpu* gpu);

// The dispatch-thread body: fence wait, VP in, CUDA copies, session interpolation, CUDA out, VP out.
void execute(Gpu* gpu, const vdlssg::WorkItem& work, vdlssg::TicketResult& result);

void destroy(Gpu* gpu);

}  // namespace vfgb
