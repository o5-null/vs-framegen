#pragma once
#include <Windows.h>
#include <cstdint>

// vs-fg port of MFG-Unlocker's ampere_gpu.h: Ampere (SM86) DLSS-G program preparation
// (kernel descriptor discovery + SM89->SM86 PTX retarget + publication into the provider).
// Font/Turing/native-cache/CUDA-validation/Vulkan-physical parts are not ported.
namespace ampere_gpu
{
// Widened from the reference's wchar_t* to UTF-8 char* so vs-fg keeps ONE log sink format.
using LogCallback = void (*)(const char* message);
void SetLogCallback(LogCallback) noexcept;
bool ObserveD3D12Device(void*) noexcept;
bool ObserveAdapter(void*) noexcept;
bool ObserveAdapterLuid(const LUID& luid, const wchar_t* api) noexcept;

struct PreparationBoundary
{
    uint64_t providerGeneration = 0;
    uint64_t freshLoadToken = 0;
    bool beforeFirstPipelineCreate = false;
    bool earlyInitializationProven = false;
    bool (*stillCurrent)(HMODULE, const PreparationBoundary&) noexcept = nullptr;
    constexpr bool Proven() const noexcept
    {
        return providerGeneration && freshLoadToken
            && beforeFirstPipelineCreate && earlyInitializationProven && stillCurrent;
    }
    bool Current(HMODULE provider) const noexcept
    { return Proven() && stillCurrent(provider, *this); }
};
// An empty boundary permits revalidation only. The host resolves fresh-load
// and first-init evidence while serializing preparation against feature Create.
// vs-fg passes no boundary: provider admission is only patched once, before Create.
bool PatchProvider(HMODULE, const wchar_t*, const PreparationBoundary& = {}) noexcept;
bool PreparedProvider(HMODULE) noexcept;
bool BindProvider(HMODULE) noexcept;
bool AdapterVerified() noexcept;
bool Ready() noexcept;
uint32_t FailureCode() noexcept;
uint32_t PreparationStage() noexcept;
uint32_t KernelImage() noexcept;
uint64_t AdapterLuid() noexcept;
uint64_t Publication() noexcept;
HMODULE Provider() noexcept;
}
