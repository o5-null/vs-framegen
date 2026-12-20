#pragma once

#include <cstdint>

// Minimal adapter-matching rule from MFG-Unlocker's ampere_policy.h (the rest of
// that policy header belongs to the wrapper-capacity track and is not ported).
namespace ampere_policy
{
constexpr bool AdapterMatches(uint64_t d3dLuid, uint64_t cudaLuid,
    unsigned matches, int major, int minor, unsigned nodeMask) noexcept
{
    return d3dLuid != 0 && d3dLuid == cudaLuid && matches == 1
        && ((major == 8 && minor == 6) || (major == 7 && minor == 5)) && nodeMask != 0
        && (nodeMask & (nodeMask - 1)) == 0;
}
}
