#include "engines/ngx/mfg/ampere_device_gate.h"
#include "engines/ngx/mfg/protected_pointer.h"
#include "engines/ngx/mfg/provider_image.h"
#include <psapi.h>
#include <vector>

namespace
{
// The "modern" device gate of provider 310.9.16 (verified on disk at file offset 0x61ab2 of
// nvngx_dlssg.dll):
//   84 d2              test dl, dl
//   0f 84 03 01 00 00  jz   count==1 route (relative +0x103)
//   be 05 00 00 00     mov  esi, 5
// The pattern has no image-relative operand, so it survives relocation unchanged. A match whose
// JZ opcode already reads `eb 04` is the patched form.
constexpr uint8_t kModernPattern[] = {0x84, 0xd2, 0x0f, 0x84, 0x03, 0x01, 0x00,
                                      0x00, 0xbe, 0x05, 0x00, 0x00, 0x00};
constexpr size_t kJzOpcodeOffset = 2;          // 0f 84
constexpr size_t kJzDisplacementOffset = 4;
constexpr int32_t kCountOneRouteOffset = 0x103;  // relative to the end of the JZ (match + 8)
constexpr uint8_t kPatchedOpcode[2] = {0xeb, 0x04};  // jmp +4 skips the old JZ operand

struct RegionSearch
{
  uintptr_t matches[2] = {};
  unsigned count = 0;
};

bool ExecutableImageMemory(uintptr_t base, size_t imageSize, uintptr_t address) noexcept
{
  if (address < base || address - base >= imageSize) return false;
  MEMORY_BASIC_INFORMATION memory{};
  if (VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) != sizeof(memory))
    return false;
  if (memory.State != MEM_COMMIT || (memory.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
  const DWORD protection = memory.Protect & 0xffu;
  return protection == PAGE_EXECUTE_READ || protection == PAGE_EXECUTE_READWRITE ||
         protection == PAGE_EXECUTE || protection == PAGE_EXECUTE_WRITECOPY;
}

// Searches only committed executable MEM_IMAGE regions of the mapped provider; records at most two
// matches so the caller can reject an ambiguous image.
RegionSearch FindModernGate(uintptr_t base, size_t imageSize) noexcept
{
  RegionSearch result{};
  const uintptr_t end = base + imageSize;
  uintptr_t cursor = base;
  while (cursor < end)
  {
    MEMORY_BASIC_INFORMATION memory{};
    if (VirtualQuery(reinterpret_cast<const void*>(cursor), &memory, sizeof(memory)) != sizeof(memory))
      break;
    const uintptr_t regionBase = reinterpret_cast<uintptr_t>(memory.BaseAddress);
    const uintptr_t regionEnd = regionBase + memory.RegionSize;
    if (regionEnd <= cursor) break;  // defensive: no forward progress
    if (memory.Type == MEM_IMAGE && memory.State == MEM_COMMIT &&
        !(memory.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
        ExecutableImageMemory(base, imageSize, regionBase))
    {
      const size_t bytes = memory.RegionSize;
      std::vector<uint8_t> buffer(bytes);
      if (provider_image::SafeCopy(buffer.data(), reinterpret_cast<const void*>(regionBase), bytes))
      {
        for (size_t i = 0; i + sizeof(kModernPattern) <= bytes; ++i)
        {
          if (std::memcmp(buffer.data() + i, kModernPattern, sizeof(kModernPattern)) != 0) continue;
          if (result.count < 2) result.matches[result.count] = regionBase + i;
          if (++result.count >= 2) return result;
        }
      }
    }
    cursor = regionEnd;
  }
  return result;
}

bool LocateGate(HMODULE provider, uintptr_t& gate) noexcept
{
  gate = 0;
  uint32_t imageSize = 0;
  if (!provider || !provider_image::ImageSize(provider, imageSize)) return false;
  const uintptr_t base = reinterpret_cast<uintptr_t>(provider);
  const RegionSearch found = FindModernGate(base, imageSize);
  if (found.count != 1) return false;
  gate = found.matches[0];
  return true;
}
}  // namespace

namespace ampere_device_gate
{
bool ProviderCountLimitExtended(HMODULE provider) noexcept
{
  uintptr_t gate = 0;
  if (!LocateGate(provider, gate)) return false;
  uint8_t opcode[2] = {};
  if (!provider_image::SafeCopy(opcode, reinterpret_cast<const void*>(gate + kJzOpcodeOffset),
                                sizeof(opcode)))
    return false;
  return opcode[0] == kPatchedOpcode[0] && opcode[1] == kPatchedOpcode[1];
}

bool ExtendProviderCountLimit(HMODULE provider) noexcept
{
  uintptr_t gate = 0;
  if (!LocateGate(provider, gate)) return false;
  uint32_t imageSize = 0;
  if (!provider_image::ImageSize(provider, imageSize)) return false;
  const uintptr_t base = reinterpret_cast<uintptr_t>(provider);
  const uintptr_t jz = gate + kJzOpcodeOffset;
  uint8_t opcode[2] = {};
  if (!provider_image::SafeCopy(opcode, reinterpret_cast<const void*>(jz), sizeof(opcode)))
    return false;
  if (opcode[0] == kPatchedOpcode[0] && opcode[1] == kPatchedOpcode[1]) return true;  // already patched
  if (opcode[0] != 0x0f || opcode[1] != 0x84) return false;
  int32_t displacement = 0;
  if (!provider_image::SafeCopy(&displacement,
                                reinterpret_cast<const void*>(gate + kJzDisplacementOffset),
                                sizeof(displacement)))
    return false;
  if (displacement != kCountOneRouteOffset) return false;
  const uintptr_t target =
      gate + 8 + static_cast<uintptr_t>(static_cast<intptr_t>(displacement));
  if (!ExecutableImageMemory(base, imageSize, target)) return false;
  // Shared image pages first become copy-on-write; private pages take the direct RW route.
  PSAPI_WORKING_SET_EX_INFORMATION working{};
  working.VirtualAddress = reinterpret_cast<void*>(jz);
  const bool privatePage = QueryWorkingSetEx(GetCurrentProcess(), &working, sizeof(working)) &&
                           working.VirtualAttributes.Valid && !working.VirtualAttributes.Shared;
  constexpr uint8_t kExpected[2] = {0x0f, 0x84};
  const auto result = protected_pointer::ReplaceProtectedBytes(
      jz, kExpected, kPatchedOpcode, sizeof(kExpected), PAGE_EXECUTE_READ, &VirtualProtect,
      &FlushInstructionCache, privatePage ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_WRITECOPY);
  return result.disposition == protected_pointer::PublishDisposition::ePublishedRestored;
}
}  // namespace ampere_device_gate
