// Process-wide NGX lifetime: one Init per process, reference counted, shared by every session that
// needs the RTX feature set (the DLSS-G frame generator and the DLSS super-resolution session).
//
// Why this exists: NGX loads its core and its snippets once per process, and a Shutdown1 followed by
// another Init in the same process never comes back (measured 2026-12-09 16:48: every run that did
// the cycle failed with 0xbad0000b). So two sessions each keeping their own "am I initialised" flag
// was a trap -- the frame generator's shutdown turned NGX off under a live SR session, and SR
// initialising first made the frame generator's Init fail outright.
//
// The lease is process-wide, not per caller: acquire() returns an opaque handle and bumps the
// reference count, release() drops it, and the last one shuts NGX down. A session that needs NGX
// holds the handle for as long as its feature exists.
#pragma once

#include "common/fg_types.h"

#include <string>

struct ID3D12Device;

namespace vdlssg {

// Takes a reference on the process-wide NGX core, initialising it on `device` when this is the
// first caller. Every later caller must name the same device (NGX binds to one) and gets the same
// handle back. On failure returns null and fills `error`.
void* ngxLeaseAcquire(ID3D12Device* device, const std::wstring& proxyDir, bool log,
                      std::string& error);
// Drops one reference; the last one calls NVSDK_NGX_D3D12_Shutdown1.
void ngxLeaseRelease(void* lease);
// The opaque handle every holder gets. It is a sentinel address, so a session can keep it and pass
// it back to ngxLeaseRelease.
void* ngxLeaseHandle();
bool ngxLeaseReady();
ID3D12Device* ngxLeaseDevice();

// Claims the process for this plugin family (vdlssg / vxessfg) so the two NGX engines cannot both
// load a proxy into one process. Called by the frame generator at init; the SR session relies on the
// frame generator having done it, because SR without frame generation shares the same DLSS runtime.
bool ngxLeaseClaimSlot(fg::Engine engine, std::string& error);

// The frame generator publishes the device it created before any SR session can exist, so a later
// SR session shares that device instead of making a second one: NGX's CUDA kernel chains are bound
// per device, and a second device in the same process made every SR evaluate fail with
// NvAPI_D3D12_LaunchCuKernelChain status -1.
void ngxLeasePublishDevice(ID3D12Device* device);
ID3D12Device* ngxLeaseSharedDevice();

}  // namespace vdlssg
