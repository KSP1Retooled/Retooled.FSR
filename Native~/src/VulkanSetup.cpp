#include "VulkanSetup.h"

#include <cstring>
#include <string>

#include <vulkan/vulkan.h>

#include "IUnityGraphics.h"
#include "IUnityGraphicsVulkan.h"
#include "IUnityInterface.h"
#include "VulkanDevice.h"

namespace
{
    // XeSS registers its hook with priority 0. Unity places hooks with a higher priority nearer the driver, so this
    // hook gets the create info after XeSS's hook has changed it. It can then turn features on in the structures that
    // XeSS added, instead of adding structures that conflict with them.
    constexpr int32_t InterceptPriority = 1;

    // The features that AMD's samples turn on for FSR. The plugin turns on each one that the device has.
    const char* const OptionalFeatures[] = {
        "shaderFloat16",
        "shaderInt8",
        "subgroupSizeControl",
        "computeFullSubgroups",
        "shaderIntegerDotProduct",
        "cooperativeMatrix",
        "shaderFloat8",
        "shaderFloat8CooperativeMatrix",
    };

    fsr::LogFunction* logFunction;
    PFN_vkGetInstanceProcAddr loaderGetInstanceProcAddr;
    PFN_vkCreateInstance loaderCreateInstance;
    PFN_vkCreateDevice loaderCreateDevice;
    VkInstance createdInstance;
    uint32_t instanceVersion;

    VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(
        const VkInstanceCreateInfo* info, const VkAllocationCallbacks* allocator, VkInstance* instance)
    {
        // Most of the features above became core in Vulkan 1.2 and 1.3. A device accepts their structures without
        // the extensions only if the instance asks for that version.
        vulkan_device::InstanceInfo patched(*info, loaderGetInstanceProcAddr);
        patched.RequireVersion(VK_API_VERSION_1_3);
        VkResult result = loaderCreateInstance(&patched.Get(), allocator, instance);
        if (result != VK_SUCCESS)
            return loaderCreateInstance(info, allocator, instance);

        createdInstance = *instance;
        instanceVersion = patched.Version();
        return result;
    }

    VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* info,
        const VkAllocationCallbacks* allocator, VkDevice* device)
    {
        if (createdInstance == VK_NULL_HANDLE)
            return loaderCreateDevice(physicalDevice, info, allocator, device);

        vulkan_device::DeviceInfo patched(
            *info, createdInstance, instanceVersion, physicalDevice, loaderGetInstanceProcAddr);
        for (const char* name : OptionalFeatures)
            patched.EnableFeature(name);

        VkResult result = loaderCreateDevice(physicalDevice, &patched.Get(), allocator, device);
        if (result == VK_SUCCESS)
            return result;

        std::string message = "can't create the Vulkan device with the features that FSR uses: VkResult "
            + std::to_string(result);
        logFunction(1, message.c_str());
        return loaderCreateDevice(physicalDevice, info, allocator, device);
    }

    VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance instance, const char* name)
    {
        if (std::strcmp(name, "vkCreateInstance") == 0)
        {
            loaderCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(loaderGetInstanceProcAddr(instance, name));
            return reinterpret_cast<PFN_vkVoidFunction>(&CreateInstance);
        }

        if (std::strcmp(name, "vkCreateDevice") == 0)
        {
            loaderCreateDevice = reinterpret_cast<PFN_vkCreateDevice>(loaderGetInstanceProcAddr(instance, name));
            return reinterpret_cast<PFN_vkVoidFunction>(&CreateDevice);
        }

        return loaderGetInstanceProcAddr(instance, name);
    }

    PFN_vkGetInstanceProcAddr UNITY_INTERFACE_API OnVulkanInitialization(
        PFN_vkGetInstanceProcAddr getInstanceProcAddr, void*)
    {
        loaderGetInstanceProcAddr = getInstanceProcAddr;
        return &GetInstanceProcAddr;
    }
}

void InterceptVulkanInitialization(IUnityInterfaces* interfaces, fsr::LogFunction* log)
{
    // Registering fails if Unity has already created its device, on any graphics API. On Vulkan, FSR then runs without
    // the features.
    logFunction = log;
    auto* unity = UNITY_GET_INTERFACE(interfaces, IUnityGraphicsVulkanV2);
    if (unity != nullptr)
        unity->AddInterceptInitialization(&OnVulkanInitialization, nullptr, InterceptPriority);
}
