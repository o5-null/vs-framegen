#pragma once
#include <Windows.h>

// vs-fg port of MFG-Unlocker's DeviceGate "modern" profile (ampere_backend.cpp FindDeviceGatePlan /
// PublishDeviceGatePlan). The provider's DLSS-G validation starts with `test dl, dl; jz count==1;
// mov esi, 5`: an unsupported (non-Ada) device takes the count==1 path, which caps Ampere at 2x.
// Rewriting the JZ opcode `0f 84` to `jmp +4` skips the device branch and keeps the bounded
// count<=5 path (the count/index bounds and resource checks stay in place).
namespace ampere_device_gate
{
// Patches the mapped provider image in place. Returns true when the gate was patched now or had
// already been patched; false when the unique pattern is absent/ambiguous or publication failed.
bool ExtendProviderCountLimit(HMODULE provider) noexcept;
// True when the provider already carries the patched `eb 04` gate (e.g. a second provider load).
bool ProviderCountLimitExtended(HMODULE provider) noexcept;
}  // namespace ampere_device_gate
