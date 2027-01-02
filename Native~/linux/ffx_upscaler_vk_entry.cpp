// Provider registry for the MIT-licensed Linux Vulkan FSR 3.1.6 upscaler shared library
// (amd_fidelityfx_upscaler_vk.so). Hooks AMD's ffx_api.cpp dispatchers to ffxProvider_FSR3Upscale.

#include "api/internal/ffx_provider.h"
#include "upscalers/fsr3/include/ffx_provider_fsr3upscale.h"

namespace
{
    std::span<ffxProvider* const> UpscalerProviders()
    {
        static ffxProvider* const providers[] = {
            &ffxProvider_FSR3Upscale::GetInstance(),
        };
        return providers;
    }
}

ffxProvider* GetProvider(
    ffxStructType_t descType, uint64_t overrideId, void* device, std::optional<ffxProviderExternal>& extProviderSlot)
{
    return GetProvider(descType, overrideId, device, extProviderSlot, UpscalerProviders());
}

uint64_t GetProviderVersions(ffxStructType_t descType, void* device, uint64_t capacity, uint64_t* versionIds,
    const char** versionNames, std::optional<ffxProviderExternal>& extProviderSlot)
{
    return GetProviderVersions(
        descType, device, capacity, versionIds, versionNames, extProviderSlot, UpscalerProviders());
}
