#include "FsrBackends.h"

#include <vulkan/vulkan.h>

#include "api/include/vk/ffx_api_vk.h"

namespace fsr::backends
{
    namespace
    {
        VkDeviceContext ToDeviceContext(const VulkanDevice& device)
        {
            VkDeviceContext context{};
            context.vkDevice = static_cast<VkDevice>(device.device);
            context.vkPhysicalDevice = static_cast<VkPhysicalDevice>(device.physicalDevice);
            context.vkDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(device.getDeviceProcAddr);
            return context;
        }
    }

    ffxReturnCode_t CreateVulkan(PfnFfxCreateContext create, ffxContext* context, ffxApiHeader* first,
        ffxApiHeader* last, const VulkanDevice& device)
    {
        ffxCreateBackendVKDesc backend{};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
        backend.deviceContext = ToDeviceContext(device);
        last->pNext = &backend.header;
        return create(context, first, nullptr);
    }

    ffxReturnCode_t QueryVersionsVulkan(PfnFfxQuery query, ffxQueryDescGetVersions& versions, const VulkanDevice& device)
    {
        VkDeviceContext context = ToDeviceContext(device);
        versions.device = &context;
        ffxReturnCode_t result = query(nullptr, &versions.header);
        versions.device = nullptr;
        return result;
    }

    FfxApiResource ResourceVulkan(const VulkanImage& image, uint32_t state)
    {
        VkImageCreateInfo create{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        create.imageType = VK_IMAGE_TYPE_2D;
        create.format = static_cast<VkFormat>(image.format);
        create.extent = {image.width, image.height, 1};
        create.mipLevels = 1;
        create.arrayLayers = 1;
        create.samples = VK_SAMPLE_COUNT_1_BIT;
        create.usage = image.usage;
        FfxApiResourceDescription description = ffxApiGetImageResourceDescriptionVK(
            static_cast<VkImage>(image.image), create, FFX_API_RESOURCE_USAGE_READ_ONLY);
        return ffxApiGetResourceVK(image.image, description, state);
    }
}
