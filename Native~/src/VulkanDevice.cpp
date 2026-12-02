#include "VulkanDevice.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace vulkan_device
{
    namespace
    {
        bool Contains(const std::vector<const char*>& names, const char* name)
        {
            return std::any_of(names.begin(), names.end(), [&](const char* n) { return std::strcmp(n, name) == 0; });
        }

        bool Contains(const std::vector<std::string>& names, const char* name)
        {
            return std::find(names.begin(), names.end(), name) != names.end();
        }

        template <typename Enumerate>
        std::vector<std::string> ExtensionNames(Enumerate enumerate)
        {
            uint32_t count = 0;
            if (enumerate(&count, nullptr) != VK_SUCCESS)
                return {};

            std::vector<VkExtensionProperties> properties(count);
            if (enumerate(&count, properties.data()) != VK_SUCCESS)
                return {};

            std::vector<std::string> names;
            for (const VkExtensionProperties& property : properties)
                names.emplace_back(property.extensionName);
            return names;
        }

        constexpr uint32_t NoCore = 0;
    }

    InstanceInfo::InstanceInfo(const VkInstanceCreateInfo& createInfo, PFN_vkGetInstanceProcAddr getInstanceProcAddr)
        : info(createInfo), application{VK_STRUCTURE_TYPE_APPLICATION_INFO}
    {
        if (info.pApplicationInfo != nullptr)
            application = *info.pApplicationInfo;
        info.pApplicationInfo = &application;
        extensions.assign(info.ppEnabledExtensionNames, info.ppEnabledExtensionNames + info.enabledExtensionCount);

        auto enumerate = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
            getInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
        if (enumerate != nullptr)
            available = ExtensionNames([&](uint32_t* count, VkExtensionProperties* properties) {
                return enumerate(nullptr, count, properties);
            });
    }

    void InstanceInfo::RequireVersion(uint32_t version)
    {
        application.apiVersion = std::max(application.apiVersion, version);
    }

    bool InstanceInfo::AddExtensions(const std::vector<std::string>& names, std::string& missing)
    {
        for (const std::string& name : names)
        {
            if (Contains(available, name.c_str()))
                continue;
            missing = name;
            return false;
        }

        for (const std::string& name : names)
        {
            if (!Contains(extensions, name.c_str()))
                extensions.push_back(name.c_str());
        }

        info.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
        info.ppEnabledExtensionNames = extensions.data();
        return true;
    }

    // Where a feature's VkBool32 is. Each feature has a place in the feature
    // structure of the extension that added it. A feature that later became
    // core also has a place in the structure for that core version. Features
    // that have no separate structure, such as descriptorIndexing, aren't
    // listed.
    struct DeviceInfo::Field
    {
        const char* name;
        const char* extension;
        VkStructureType type;
        size_t size;
        size_t offset;
        uint32_t core;
        VkStructureType coreType;
        size_t coreOffset;
    };

#define VK12_FIELD(Structure, structureType, extension, field)                                                       \
    {#field, extension, structureType, sizeof(Structure), offsetof(Structure, field), VK_API_VERSION_1_2,           \
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, offsetof(VkPhysicalDeviceVulkan12Features, field)}
#define VK13_FIELD(Structure, structureType, extension, field)                                                       \
    {#field, extension, structureType, sizeof(Structure), offsetof(Structure, field), VK_API_VERSION_1_3,           \
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, offsetof(VkPhysicalDeviceVulkan13Features, field)}
#define EXTENSION_FIELD(Structure, structureType, extension, field)                                                  \
    {#field, extension, structureType, sizeof(Structure), offsetof(Structure, field), NoCore,                       \
        VK_STRUCTURE_TYPE_MAX_ENUM, 0}

    namespace
    {
        using Field = DeviceInfo::Field;

        const Field Fields[] = {
            VK12_FIELD(VkPhysicalDeviceTimelineSemaphoreFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
                "VK_KHR_timeline_semaphore", timelineSemaphore),
            VK12_FIELD(VkPhysicalDeviceBufferDeviceAddressFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES,
                "VK_KHR_buffer_device_address", bufferDeviceAddress),
            VK12_FIELD(VkPhysicalDeviceShaderFloat16Int8Features, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES,
                "VK_KHR_shader_float16_int8", shaderFloat16),
            VK12_FIELD(VkPhysicalDeviceShaderFloat16Int8Features, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES,
                "VK_KHR_shader_float16_int8", shaderInt8),
            VK12_FIELD(VkPhysicalDeviceScalarBlockLayoutFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES,
                "VK_EXT_scalar_block_layout", scalarBlockLayout),
            VK12_FIELD(VkPhysicalDeviceHostQueryResetFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES,
                "VK_EXT_host_query_reset", hostQueryReset),
            VK12_FIELD(VkPhysicalDevice8BitStorageFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES,
                "VK_KHR_8bit_storage", storageBuffer8BitAccess),
            VK12_FIELD(VkPhysicalDevice8BitStorageFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES,
                "VK_KHR_8bit_storage", uniformAndStorageBuffer8BitAccess),
            VK12_FIELD(VkPhysicalDeviceShaderAtomicInt64Features, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES,
                "VK_KHR_shader_atomic_int64", shaderBufferInt64Atomics),
            VK12_FIELD(VkPhysicalDeviceVulkanMemoryModelFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES,
                "VK_KHR_vulkan_memory_model", vulkanMemoryModel),
            VK12_FIELD(VkPhysicalDeviceDescriptorIndexingFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES,
                "VK_EXT_descriptor_indexing", runtimeDescriptorArray),
            VK12_FIELD(VkPhysicalDeviceDescriptorIndexingFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES,
                "VK_EXT_descriptor_indexing", descriptorBindingPartiallyBound),
            VK12_FIELD(VkPhysicalDeviceDescriptorIndexingFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES,
                "VK_EXT_descriptor_indexing", descriptorBindingVariableDescriptorCount),
            VK12_FIELD(VkPhysicalDeviceDescriptorIndexingFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES,
                "VK_EXT_descriptor_indexing", shaderSampledImageArrayNonUniformIndexing),
            VK12_FIELD(VkPhysicalDeviceDescriptorIndexingFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES,
                "VK_EXT_descriptor_indexing", shaderStorageImageArrayNonUniformIndexing),
            VK12_FIELD(VkPhysicalDeviceDescriptorIndexingFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES,
                "VK_EXT_descriptor_indexing", descriptorBindingSampledImageUpdateAfterBind),
            VK12_FIELD(VkPhysicalDeviceDescriptorIndexingFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES,
                "VK_EXT_descriptor_indexing", descriptorBindingStorageImageUpdateAfterBind),
            VK12_FIELD(VkPhysicalDeviceDescriptorIndexingFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES,
                "VK_EXT_descriptor_indexing", descriptorBindingUpdateUnusedWhilePending),
            VK13_FIELD(VkPhysicalDeviceSynchronization2Features, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES,
                "VK_KHR_synchronization2", synchronization2),
            VK13_FIELD(VkPhysicalDeviceDynamicRenderingFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES,
                "VK_KHR_dynamic_rendering", dynamicRendering),
            VK13_FIELD(VkPhysicalDeviceMaintenance4Features, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES,
                "VK_KHR_maintenance4", maintenance4),
            VK13_FIELD(VkPhysicalDeviceShaderIntegerDotProductFeatures,
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES, "VK_KHR_shader_integer_dot_product",
                shaderIntegerDotProduct),
            VK13_FIELD(VkPhysicalDeviceSubgroupSizeControlFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES,
                "VK_EXT_subgroup_size_control", subgroupSizeControl),
            VK13_FIELD(VkPhysicalDeviceSubgroupSizeControlFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES,
                "VK_EXT_subgroup_size_control", computeFullSubgroups),
            VK13_FIELD(VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures,
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES,
                "VK_EXT_shader_demote_to_helper_invocation", shaderDemoteToHelperInvocation),
            EXTENSION_FIELD(VkPhysicalDeviceCooperativeMatrixFeaturesKHR,
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR, "VK_KHR_cooperative_matrix",
                cooperativeMatrix),
            EXTENSION_FIELD(VkPhysicalDeviceShaderFloat8FeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT,
                "VK_EXT_shader_float8", shaderFloat8),
            EXTENSION_FIELD(VkPhysicalDeviceShaderFloat8FeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT,
                "VK_EXT_shader_float8", shaderFloat8CooperativeMatrix),
        };

        const Field* FindField(const char* name)
        {
            for (const Field& field : Fields)
            {
                if (std::strcmp(field.name, name) == 0)
                    return &field;
            }
            return nullptr;
        }

        VkBool32& At(void* structure, size_t offset)
        {
            return *reinterpret_cast<VkBool32*>(static_cast<unsigned char*>(structure) + offset);
        }
    }

    DeviceInfo::DeviceInfo(const VkDeviceCreateInfo& createInfo, VkInstance instance, uint32_t instanceVersion,
        VkPhysicalDevice device, PFN_vkGetInstanceProcAddr getInstanceProcAddr)
        : info(createInfo), physicalDevice(device)
    {
        extensions.assign(info.ppEnabledExtensionNames, info.ppEnabledExtensionNames + info.enabledExtensionCount);
        getFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
            getInstanceProcAddr(instance, "vkGetPhysicalDeviceFeatures2"));

        auto getProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
            getInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties"));
        if (getProperties != nullptr)
        {
            VkPhysicalDeviceProperties properties{};
            getProperties(physicalDevice, &properties);
            deviceVersion = std::min(properties.apiVersion, instanceVersion);
        }

        auto enumerate = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
            getInstanceProcAddr(instance, "vkEnumerateDeviceExtensionProperties"));
        if (enumerate != nullptr)
            available = ExtensionNames([&](uint32_t* count, VkExtensionProperties* properties) {
                return enumerate(physicalDevice, nullptr, count, properties);
            });
    }

    bool DeviceInfo::HasExtension(const char* name) const
    {
        return Contains(available, name);
    }

    bool DeviceInfo::AddExtension(const char* name)
    {
        if (!HasExtension(name))
            return false;

        if (!Contains(extensions, name))
            extensions.push_back(name);
        info.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
        info.ppEnabledExtensionNames = extensions.data();
        return true;
    }

    bool DeviceInfo::EnableFeature(const char* name)
    {
        // VkPhysicalDeviceVulkan12Features::descriptorIndexing means that VK_EXT_descriptor_indexing is enabled. Without
        // that structure in the chain, the extension is enabled instead.
        if (std::strcmp(name, "descriptorIndexing") == 0)
        {
            if (void* core = Find(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES))
            {
                At(core, offsetof(VkPhysicalDeviceVulkan12Features, descriptorIndexing)) = VK_TRUE;
                return true;
            }
            return AddExtension("VK_EXT_descriptor_indexing");
        }

        const Field* field = FindField(name);
        if (field == nullptr || getFeatures2 == nullptr || !Supported(*field))
            return false;

        if (field->core != NoCore)
        {
            if (void* core = Find(field->coreType))
            {
                At(core, field->coreOffset) = VK_TRUE;
                return true;
            }
        }

        // An extension that became core is enabled only on a device older than that core version. On a newer device,
        // enabling some of these extensions is an error. For example, VK_KHR_buffer_device_address can't be enabled
        // next to VK_EXT_buffer_device_address, which DLSS asks for.
        bool needsExtension = field->core == NoCore || deviceVersion < field->core;
        if (needsExtension && !AddExtension(field->extension))
            return false;

        At(FindOrAdd(field->type, field->size), field->offset) = VK_TRUE;
        return true;
    }

    void* DeviceInfo::Find(VkStructureType type) const
    {
        for (auto* next = static_cast<const VkBaseInStructure*>(info.pNext); next != nullptr; next = next->pNext)
        {
            if (next->sType == type)
                return const_cast<VkBaseInStructure*>(next);
        }
        return nullptr;
    }

    void* DeviceInfo::FindOrAdd(VkStructureType type, size_t size)
    {
        if (void* found = Find(type))
            return found;

        std::vector<unsigned char>& storage = added.emplace_back(size, 0);
        auto* structure = reinterpret_cast<VkBaseOutStructure*>(storage.data());
        structure->sType = type;
        structure->pNext = static_cast<VkBaseOutStructure*>(const_cast<void*>(info.pNext));
        info.pNext = structure;
        return structure;
    }

    bool DeviceInfo::Supported(const Field& field) const
    {
        std::vector<unsigned char> query(field.size, 0);
        auto* structure = reinterpret_cast<VkBaseOutStructure*>(query.data());
        structure->sType = field.type;

        VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        features.pNext = structure;
        getFeatures2(physicalDevice, &features);
        return At(query.data(), field.offset) == VK_TRUE;
    }
}
