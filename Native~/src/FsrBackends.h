#pragma once

#include "Fsr.h"
#if !defined(_WIN32)
// AMD's ffx_api.h defines FFX_API_ENTRY as __declspec(dllexport). FsrCore loads the library via
// dlopen and never links those symbols, so neutralize __declspec while keeping the header verbatim.
#define __declspec(x)
#endif
#include "api/include/ffx_api.h"
#if !defined(_WIN32)
#undef __declspec
#endif
#include "api/include/ffx_api_types.h"

// The parts of the FSR API that differ between Direct3D 12 and Vulkan. AMD's
// headers for the two APIs declare types that conflict, so the code for each
// API is in a separate file.
namespace fsr::backends
{
    // Adds the backend's description to the end of a chain of descriptions, then calls create with the chain. first is
    // the start of the chain and last is its current end.
#if defined(_WIN32)
    ffxReturnCode_t CreateD3D12(
        PfnFfxCreateContext create, ffxContext* context, ffxApiHeader* first, ffxApiHeader* last, void* device);
#endif
    ffxReturnCode_t CreateVulkan(PfnFfxCreateContext create, ffxContext* context, ffxApiHeader* first,
        ffxApiHeader* last, const VulkanDevice& device);

    // Runs a version query for the Vulkan device. The query's device field must point to a VkDeviceContext, so this
    // function builds one from the device.
    ffxReturnCode_t QueryVersionsVulkan(PfnFfxQuery query, ffxQueryDescGetVersions& versions, const VulkanDevice& device);

#if defined(_WIN32)
    FfxApiResource ResourceD3D12(void* texture, uint32_t state);
#endif
    FfxApiResource ResourceVulkan(const VulkanImage& image, uint32_t state);
}
