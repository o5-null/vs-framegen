#pragma once
#include <atomic>
#include <cstdint>

// Diagnostic enums shared by the Ampere MFG program preparation port (from MFG-Unlocker).
namespace ampere_diagnostics
{
inline constexpr uint32_t kCreateSubmissionFailure = 172;
inline constexpr uint32_t kEvaluationSubmissionFailure = 173;
inline constexpr uint32_t kStartupAdmissionFailure = 174;
inline constexpr uint32_t kRuntimeDispatchFailure = 176;
inline constexpr uint32_t kStartupWrapperMissingFailure = 177;

enum class Preparation : uint32_t
{
    ePending, eEligibility, eVersion, eProfile, eImage, eDescriptorTable,
    eModuleLifetime, eKernelDescriptor, ePtxIdentity, ePtxTransform,
    eNativeCache, eDescriptorClone, ePublication, eRevalidation, eReady,
    eCudaValidation, eFontProgram
};
constexpr const char* PreparationName(uint32_t stage) noexcept
{
    switch (static_cast<Preparation>(stage))
    {
    case Preparation::ePending: return "pending";
    case Preparation::eEligibility: return "provider eligibility";
    case Preparation::eVersion: return "embedded version";
    case Preparation::eProfile: return "temporal profile";
    case Preparation::eImage: return "provider PE image";
    case Preparation::eDescriptorTable: return "kernel descriptor table";
    case Preparation::eModuleLifetime: return "provider module lifetime";
    case Preparation::eKernelDescriptor: return "kernel descriptor ownership";
    case Preparation::ePtxIdentity: return "PTX identity";
    case Preparation::ePtxTransform: return "PTX transform";
    case Preparation::eNativeCache: return "native cache";
    case Preparation::eDescriptorClone: return "descriptor clone";
    case Preparation::ePublication: return "kernel publication";
    case Preparation::eRevalidation: return "publication revalidation";
    case Preparation::eReady: return "program prepared";
    case Preparation::eCudaValidation: return "CUDA program loadability";
    case Preparation::eFontProgram: return "auxiliary font program";
    default: return "unknown";
    }
}

struct Failure
{
    uint32_t code = 0;
    uint32_t ngxResult = 0;
};
}
