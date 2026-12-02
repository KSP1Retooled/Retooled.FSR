#pragma once

#include <deque>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>

// Copies of the create infos that Unity passes to vkCreateInstance and vkCreateDevice, with extensions and features
// added to them. A hook builds one of these and passes it on in place of Unity's create info.
namespace vulkan_device
{
    class InstanceInfo
    {
    public:
        InstanceInfo(const VkInstanceCreateInfo& info, PFN_vkGetInstanceProcAddr getInstanceProcAddr);

        // Raises the instance's API version to the given version, if it is lower.
        void RequireVersion(uint32_t version);
        uint32_t Version() const { return application.apiVersion; }
        // Adds the instance extensions. If the loader lacks any of them, nothing is added, missing holds that
        // extension's name, and the result is false.
        bool AddExtensions(const std::vector<std::string>& names, std::string& missing);
        const VkInstanceCreateInfo& Get() const { return info; }

    private:
        VkInstanceCreateInfo info;
        VkApplicationInfo application;
        std::vector<std::string> available;
        std::vector<const char*> extensions;
    };

    // Unity's device create info chains the feature structures of individual
    // extensions that later became core, such as
    // VkPhysicalDeviceShaderFloat16Int8Features. It doesn't chain
    // VkPhysicalDeviceVulkan12Features, and Vulkan doesn't allow both kinds in
    // one chain. So this class turns a feature on in the structure of the
    // extension that added it. It uses the structure for the feature's core
    // version only if the chain already has that structure. Structures that are
    // already in Unity's chain are changed in place, and missing ones are
    // added.
    class DeviceInfo
    {
    public:
        struct Field;

        // Pass the API version that the instance was created with. The device
        // then uses the lower of that version and the version that the physical
        // device supports.
        DeviceInfo(const VkDeviceCreateInfo& info, VkInstance instance, uint32_t instanceVersion,
            VkPhysicalDevice physicalDevice, PFN_vkGetInstanceProcAddr getInstanceProcAddr);

        bool HasExtension(const char* name) const;
        // Adds a device extension. Returns false if the device doesn't have it.
        bool AddExtension(const char* name);
        // Turns on a feature. The name is a member of VkPhysicalDeviceVulkan12Features or
        // VkPhysicalDeviceVulkan13Features, or a member of an extension's feature structure that this file lists.
        // Returns false if the feature isn't listed here or the device doesn't have it.
        bool EnableFeature(const char* name);
        const VkDeviceCreateInfo& Get() const { return info; }

    private:
        void* Find(VkStructureType type) const;
        void* FindOrAdd(VkStructureType type, size_t size);
        bool Supported(const Field& field) const;

        VkDeviceCreateInfo info;
        VkPhysicalDevice physicalDevice;
        uint32_t deviceVersion = 0;
        PFN_vkGetPhysicalDeviceFeatures2 getFeatures2;
        std::vector<std::string> available;
        std::vector<const char*> extensions;
        // The structures that this class added to the chain. They are in a deque so that adding one doesn't move the
        // others.
        std::deque<std::vector<unsigned char>> added;
    };
}
