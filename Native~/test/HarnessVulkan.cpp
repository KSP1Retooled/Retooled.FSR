// Runs FSR through Fsr.h on a headless Vulkan device, without Unity.
//
//     FsrHarness [all|native|upscale|missing] [frames]
//
// Fills a color image with diagonal stripes, evaluates FSR on Vulkan for a number of frames, and
// reads the output back. Exit code is zero when every step succeeded and the output matches the
// expected mean. amd_fidelityfx_upscaler_vk.so must sit next to the executable (except for
// 'missing', which verifies clean ErrorLibraryMissing handling when absent).

#include <cfloat>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <set>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>

#include "Fsr.h"

namespace
{
    constexpr uint32_t OutputWidth = 1280;
    constexpr uint32_t OutputHeight = 720;

    // FfxApiCreateContextUpscaleFlags: inverted depth, infinite far plane, debug checking, non-linear color.
    constexpr uint32_t ContextFlags = (1u << 3) | (1u << 4) | (1u << 7) | (1u << 8);

    // FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB.
    constexpr uint32_t FrameFlags = 1u << 1;

    void Log(int32_t type, const char* message)
    {
        static std::set<std::string> seen;
        if (seen.insert(message).second)
            std::printf("[fsr %s] %s\n", type == 0 ? "error" : "warn", message);
    }

    bool CheckFsr(const char* step, int32_t result)
    {
        std::printf("%s: %d\n", step, result);
        return result == fsr::Ok;
    }

    bool CheckVk(const char* step, VkResult result)
    {
        if (result != VK_SUCCESS)
            std::printf("%s: VkResult %d\n", step, static_cast<int>(result));
        return result == VK_SUCCESS;
    }

    float Halton(uint32_t index, uint32_t radix)
    {
        float result = 0.0f;
        float fraction = 1.0f / static_cast<float>(radix);
        while (index > 0)
        {
            result += static_cast<float>(index % radix) * fraction;
            index /= radix;
            fraction /= static_cast<float>(radix);
        }
        return result;
    }

    std::vector<uint32_t> Pattern(uint32_t width, uint32_t height)
    {
        std::vector<uint32_t> pixels(static_cast<size_t>(width) * height);
        const uint32_t stripe = std::max(16u, (48u * width) / OutputWidth);
        for (uint32_t y = 0; y < height; ++y)
        {
            for (uint32_t x = 0; x < width; ++x)
                pixels[static_cast<size_t>(y) * width + x] = ((x + 2 * y) / stripe) % 2 == 0 ? 0xFF2060E0u : 0xFFE0E0E0u;
        }
        return pixels;
    }

    bool CheckOutput(const uint8_t* data, uint32_t width, uint32_t height)
    {
        uint64_t sum = 0;
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint8_t* row = data + static_cast<size_t>(y) * width * 4;
            for (uint32_t x = 0; x < width; ++x)
                sum += row[x * 4] + row[x * 4 + 1] + row[x * 4 + 2];
        }
        double mean = static_cast<double>(sum) / (3.0 * width * height);
        std::printf("output mean: %.2f (the pattern's mean is about 171)\n", mean);
        return mean > 160.0 && mean < 180.0;
    }

    struct VulkanContext
    {
        void* loader = nullptr;
        PFN_vkGetInstanceProcAddr getInstanceProcAddr = nullptr;
        PFN_vkGetDeviceProcAddr getDeviceProcAddr = nullptr;

        VkInstance instance = VK_NULL_HANDLE;
        VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
        VkDevice device = VK_NULL_HANDLE;
        VkQueue queue = VK_NULL_HANDLE;
        uint32_t queueFamily = 0;
        VkCommandPool commandPool = VK_NULL_HANDLE;
        VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkPhysicalDeviceMemoryProperties memoryProps{};

        // Device functions
        PFN_vkDestroyInstance vkDestroyInstance = nullptr;
        PFN_vkDestroyDevice vkDestroyDevice = nullptr;
        PFN_vkGetDeviceQueue vkGetDeviceQueue = nullptr;
        PFN_vkCreateCommandPool vkCreateCommandPool = nullptr;
        PFN_vkDestroyCommandPool vkDestroyCommandPool = nullptr;
        PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers = nullptr;
        PFN_vkBeginCommandBuffer vkBeginCommandBuffer = nullptr;
        PFN_vkEndCommandBuffer vkEndCommandBuffer = nullptr;
        PFN_vkResetCommandBuffer vkResetCommandBuffer = nullptr;
        PFN_vkCreateFence vkCreateFence = nullptr;
        PFN_vkDestroyFence vkDestroyFence = nullptr;
        PFN_vkResetFences vkResetFences = nullptr;
        PFN_vkWaitForFences vkWaitForFences = nullptr;
        PFN_vkQueueSubmit vkQueueSubmit = nullptr;
        PFN_vkDeviceWaitIdle vkDeviceWaitIdle = nullptr;
        PFN_vkCreateImage vkCreateImage = nullptr;
        PFN_vkDestroyImage vkDestroyImage = nullptr;
        PFN_vkGetImageMemoryRequirements vkGetImageMemoryRequirements = nullptr;
        PFN_vkBindImageMemory vkBindImageMemory = nullptr;
        PFN_vkCreateBuffer vkCreateBuffer = nullptr;
        PFN_vkDestroyBuffer vkDestroyBuffer = nullptr;
        PFN_vkGetBufferMemoryRequirements vkGetBufferMemoryRequirements = nullptr;
        PFN_vkBindBufferMemory vkBindBufferMemory = nullptr;
        PFN_vkAllocateMemory vkAllocateMemory = nullptr;
        PFN_vkFreeMemory vkFreeMemory = nullptr;
        PFN_vkMapMemory vkMapMemory = nullptr;
        PFN_vkUnmapMemory vkUnmapMemory = nullptr;
        PFN_vkCmdPipelineBarrier vkCmdPipelineBarrier = nullptr;
        PFN_vkCmdCopyBufferToImage vkCmdCopyBufferToImage = nullptr;
        PFN_vkCmdCopyImageToBuffer vkCmdCopyImageToBuffer = nullptr;

        template <typename Fn>
        Fn InstProc(const char* name) const
        {
            return reinterpret_cast<Fn>(getInstanceProcAddr(instance, name));
        }

        template <typename Fn>
        Fn DevProc(const char* name) const
        {
            return reinterpret_cast<Fn>(getDeviceProcAddr(device, name));
        }

        bool Init(bool minimalVk11 = false)
        {
            loader = dlopen("libvulkan.so.1", RTLD_LAZY | RTLD_LOCAL);
            if (!loader)
            {
                std::printf("dlopen libvulkan.so.1 failed: %s\n", dlerror());
                return false;
            }
            getInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(loader, "vkGetInstanceProcAddr"));
            if (!getInstanceProcAddr)
                return false;

            auto createInstance = reinterpret_cast<PFN_vkCreateInstance>(
                getInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));
            if (!createInstance)
                return false;

            VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
            app.pApplicationName = "FsrHarness";
            app.apiVersion = minimalVk11 ? VK_API_VERSION_1_1 : VK_API_VERSION_1_3;

            VkInstanceCreateInfo instInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
            instInfo.pApplicationInfo = &app;
            if (!CheckVk("vkCreateInstance", createInstance(&instInfo, nullptr, &instance)))
                return false;

            vkDestroyInstance = InstProc<PFN_vkDestroyInstance>("vkDestroyInstance");
            auto enumPhysical = InstProc<PFN_vkEnumeratePhysicalDevices>("vkEnumeratePhysicalDevices");
            auto getProps = InstProc<PFN_vkGetPhysicalDeviceProperties>("vkGetPhysicalDeviceProperties");
            auto getMemProps = InstProc<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties");
            auto getQueueProps = InstProc<PFN_vkGetPhysicalDeviceQueueFamilyProperties>("vkGetPhysicalDeviceQueueFamilyProperties");
            auto createDevice = InstProc<PFN_vkCreateDevice>("vkCreateDevice");
            getDeviceProcAddr = InstProc<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr");

            uint32_t gpuCount = 0;
            if (!CheckVk("vkEnumeratePhysicalDevices(count)", enumPhysical(instance, &gpuCount, nullptr)) || gpuCount == 0)
            {
                std::printf("no Vulkan devices found\n");
                return false;
            }
            std::vector<VkPhysicalDevice> gpus(gpuCount);
            if (!CheckVk("vkEnumeratePhysicalDevices", enumPhysical(instance, &gpuCount, gpus.data())))
                return false;

            // Prefer discrete > integrated > other > CPU (llvmpipe).
            auto score = [](VkPhysicalDeviceType type) {
                switch (type)
                {
                case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return 4;
                case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 3;
                case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return 2;
                case VK_PHYSICAL_DEVICE_TYPE_CPU: return 1;
                default: return 0;
                }
            };
            int bestScore = -1;
            VkPhysicalDeviceProperties chosenProps{};
            for (VkPhysicalDevice gpu : gpus)
            {
                VkPhysicalDeviceProperties props{};
                getProps(gpu, &props);
                if (score(props.deviceType) > bestScore)
                {
                    bestScore = score(props.deviceType);
                    physicalDevice = gpu;
                    chosenProps = props;
                }
            }

            std::printf("Vulkan device: %s (API %u.%u.%u, requested %s)\n", chosenProps.deviceName,
                VK_API_VERSION_MAJOR(chosenProps.apiVersion),
                VK_API_VERSION_MINOR(chosenProps.apiVersion),
                VK_API_VERSION_PATCH(chosenProps.apiVersion),
                minimalVk11 ? "1.1 minimal" : "1.3 full");

            getMemProps(physicalDevice, &memoryProps);

            uint32_t familyCount = 0;
            getQueueProps(physicalDevice, &familyCount, nullptr);
            std::vector<VkQueueFamilyProperties> families(familyCount);
            getQueueProps(physicalDevice, &familyCount, families.data());
            bool foundQueue = false;
            for (uint32_t i = 0; i < familyCount; ++i)
            {
                if ((families[i].queueFlags & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT))
                    == (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT))
                {
                    queueFamily = i;
                    foundQueue = true;
                    break;
                }
            }
            if (!foundQueue)
            {
                std::printf("no compute+transfer queue family found\n");
                return false;
            }

            float priority = 1.0f;
            VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
            queueInfo.queueFamilyIndex = queueFamily;
            queueInfo.queueCount = 1;
            queueInfo.pQueuePriorities = &priority;

            // Enable the same optional features that VulkanSetup.cpp enables on Unity's Vulkan device
            // (notably shaderFloat16, which ffx_vk.cpp queries on the physical device).
            auto getFeatures2 = InstProc<PFN_vkGetPhysicalDeviceFeatures2>("vkGetPhysicalDeviceFeatures2");
            VkPhysicalDeviceShaderFloat16Int8Features f16i8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES};
            VkPhysicalDeviceSubgroupSizeControlFeatures subSize{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES};
            VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            VkPhysicalDeviceShaderFloat16Int8Features enableF16i8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES};
            VkPhysicalDeviceSubgroupSizeControlFeatures enableSubSize{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES};
            VkDeviceCreateInfo devInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
            devInfo.queueCreateInfoCount = 1;
            devInfo.pQueueCreateInfos = &queueInfo;
            if (!minimalVk11 && getFeatures2 && chosenProps.apiVersion >= VK_API_VERSION_1_2)
            {
                supported.pNext = &f16i8;
                if (chosenProps.apiVersion >= VK_API_VERSION_1_3)
                    f16i8.pNext = &subSize;
                getFeatures2(physicalDevice, &supported);

                enableF16i8.shaderFloat16 = f16i8.shaderFloat16;
                enableF16i8.shaderInt8 = f16i8.shaderInt8;
                devInfo.pNext = &enableF16i8;
                if (chosenProps.apiVersion >= VK_API_VERSION_1_3)
                {
                    enableSubSize.subgroupSizeControl = subSize.subgroupSizeControl;
                    enableSubSize.computeFullSubgroups = subSize.computeFullSubgroups;
                    enableF16i8.pNext = &enableSubSize;
                }
                std::printf("optional features: float16=%u int8=%u subgroupSizeControl=%u computeFullSubgroups=%u\n",
                    enableF16i8.shaderFloat16, enableF16i8.shaderInt8,
                    enableSubSize.subgroupSizeControl, enableSubSize.computeFullSubgroups);
            }
            if (!CheckVk("vkCreateDevice", createDevice(physicalDevice, &devInfo, nullptr, &device)))
                return false;

            vkDestroyDevice = DevProc<PFN_vkDestroyDevice>("vkDestroyDevice");
            vkGetDeviceQueue = DevProc<PFN_vkGetDeviceQueue>("vkGetDeviceQueue");
            vkCreateCommandPool = DevProc<PFN_vkCreateCommandPool>("vkCreateCommandPool");
            vkDestroyCommandPool = DevProc<PFN_vkDestroyCommandPool>("vkDestroyCommandPool");
            vkAllocateCommandBuffers = DevProc<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers");
            vkBeginCommandBuffer = DevProc<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer");
            vkEndCommandBuffer = DevProc<PFN_vkEndCommandBuffer>("vkEndCommandBuffer");
            vkResetCommandBuffer = DevProc<PFN_vkResetCommandBuffer>("vkResetCommandBuffer");
            vkCreateFence = DevProc<PFN_vkCreateFence>("vkCreateFence");
            vkDestroyFence = DevProc<PFN_vkDestroyFence>("vkDestroyFence");
            vkResetFences = DevProc<PFN_vkResetFences>("vkResetFences");
            vkWaitForFences = DevProc<PFN_vkWaitForFences>("vkWaitForFences");
            vkQueueSubmit = DevProc<PFN_vkQueueSubmit>("vkQueueSubmit");
            vkDeviceWaitIdle = DevProc<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle");
            vkCreateImage = DevProc<PFN_vkCreateImage>("vkCreateImage");
            vkDestroyImage = DevProc<PFN_vkDestroyImage>("vkDestroyImage");
            vkGetImageMemoryRequirements = DevProc<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements");
            vkBindImageMemory = DevProc<PFN_vkBindImageMemory>("vkBindImageMemory");
            vkCreateBuffer = DevProc<PFN_vkCreateBuffer>("vkCreateBuffer");
            vkDestroyBuffer = DevProc<PFN_vkDestroyBuffer>("vkDestroyBuffer");
            vkGetBufferMemoryRequirements = DevProc<PFN_vkGetBufferMemoryRequirements>("vkGetBufferMemoryRequirements");
            vkBindBufferMemory = DevProc<PFN_vkBindBufferMemory>("vkBindBufferMemory");
            vkAllocateMemory = DevProc<PFN_vkAllocateMemory>("vkAllocateMemory");
            vkFreeMemory = DevProc<PFN_vkFreeMemory>("vkFreeMemory");
            vkMapMemory = DevProc<PFN_vkMapMemory>("vkMapMemory");
            vkUnmapMemory = DevProc<PFN_vkUnmapMemory>("vkUnmapMemory");
            vkCmdPipelineBarrier = DevProc<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier");
            vkCmdCopyBufferToImage = DevProc<PFN_vkCmdCopyBufferToImage>("vkCmdCopyBufferToImage");
            vkCmdCopyImageToBuffer = DevProc<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer");

            vkGetDeviceQueue(device, queueFamily, 0, &queue);

            VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            poolInfo.queueFamilyIndex = queueFamily;
            if (!CheckVk("vkCreateCommandPool", vkCreateCommandPool(device, &poolInfo, nullptr, &commandPool)))
                return false;

            VkCommandBufferAllocateInfo allocInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            allocInfo.commandPool = commandPool;
            allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            allocInfo.commandBufferCount = 1;
            if (!CheckVk("vkAllocateCommandBuffers", vkAllocateCommandBuffers(device, &allocInfo, &commandBuffer)))
                return false;

            VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            return CheckVk("vkCreateFence", vkCreateFence(device, &fenceInfo, nullptr, &fence));
        }

        uint32_t FindMemoryType(uint32_t typeBits, VkMemoryPropertyFlags required) const
        {
            for (uint32_t i = 0; i < memoryProps.memoryTypeCount; ++i)
            {
                if ((typeBits & (1u << i)) && (memoryProps.memoryTypes[i].propertyFlags & required) == required)
                    return i;
            }
            return UINT32_MAX;
        }

        bool Begin() const
        {
            VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            return CheckVk("vkResetCommandBuffer", vkResetCommandBuffer(commandBuffer, 0))
                && CheckVk("vkBeginCommandBuffer", vkBeginCommandBuffer(commandBuffer, &info));
        }

        bool SubmitAndWait() const
        {
            if (!CheckVk("vkEndCommandBuffer", vkEndCommandBuffer(commandBuffer)))
                return false;
            VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &commandBuffer;
            return CheckVk("vkResetFences", vkResetFences(device, 1, &fence))
                && CheckVk("vkQueueSubmit", vkQueueSubmit(queue, 1, &submit, fence))
                && CheckVk("vkWaitForFences", vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX));
        }

        void Transition(VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout,
            VkAccessFlags srcAccess, VkAccessFlags dstAccess,
            VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) const
        {
            VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            barrier.oldLayout = oldLayout;
            barrier.newLayout = newLayout;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = image;
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            barrier.srcAccessMask = srcAccess;
            barrier.dstAccessMask = dstAccess;
            vkCmdPipelineBarrier(commandBuffer, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        }

        ~VulkanContext()
        {
            if (device != VK_NULL_HANDLE && vkDeviceWaitIdle)
                vkDeviceWaitIdle(device);
            if (fence != VK_NULL_HANDLE)
                vkDestroyFence(device, fence, nullptr);
            if (commandPool != VK_NULL_HANDLE)
                vkDestroyCommandPool(device, commandPool, nullptr);
            if (device != VK_NULL_HANDLE)
                vkDestroyDevice(device, nullptr);
            if (instance != VK_NULL_HANDLE)
                vkDestroyInstance(instance, nullptr);
            if (loader)
                dlclose(loader);
        }
    };

    struct Image
    {
        VkImage handle = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t width = 0;
        uint32_t height = 0;
        VkImageUsageFlags usage = 0;

        bool Create(const VulkanContext& vk, VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags u)
        {
            format = fmt;
            width = w;
            height = h;
            usage = u;

            VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            info.imageType = VK_IMAGE_TYPE_2D;
            info.format = fmt;
            info.extent = {w, h, 1};
            info.mipLevels = 1;
            info.arrayLayers = 1;
            info.samples = VK_SAMPLE_COUNT_1_BIT;
            info.tiling = VK_IMAGE_TILING_OPTIMAL;
            info.usage = u;
            info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (!CheckVk("vkCreateImage", vk.vkCreateImage(vk.device, &info, nullptr, &handle)))
                return false;

            VkMemoryRequirements req{};
            vk.vkGetImageMemoryRequirements(vk.device, handle, &req);
            uint32_t type = vk.FindMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (type == UINT32_MAX)
                return false;

            VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            alloc.allocationSize = req.size;
            alloc.memoryTypeIndex = type;
            return CheckVk("vkAllocateMemory(image)", vk.vkAllocateMemory(vk.device, &alloc, nullptr, &memory))
                && CheckVk("vkBindImageMemory", vk.vkBindImageMemory(vk.device, handle, memory, 0));
        }

        fsr::VulkanImage Describe() const
        {
            return {handle, static_cast<uint32_t>(format), width, height, usage};
        }

        void Destroy(const VulkanContext& vk)
        {
            if (handle != VK_NULL_HANDLE)
                vk.vkDestroyImage(vk.device, handle, nullptr);
            if (memory != VK_NULL_HANDLE)
                vk.vkFreeMemory(vk.device, memory, nullptr);
            handle = VK_NULL_HANDLE;
            memory = VK_NULL_HANDLE;
        }
    };

    struct StagingBuffer
    {
        VkBuffer handle = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize size = 0;

        bool Create(const VulkanContext& vk, VkDeviceSize bytes, VkBufferUsageFlags usage)
        {
            size = bytes;
            VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            info.size = bytes;
            info.usage = usage;
            if (!CheckVk("vkCreateBuffer", vk.vkCreateBuffer(vk.device, &info, nullptr, &handle)))
                return false;

            VkMemoryRequirements req{};
            vk.vkGetBufferMemoryRequirements(vk.device, handle, &req);
            uint32_t type = vk.FindMemoryType(
                req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            if (type == UINT32_MAX)
                return false;

            VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            alloc.allocationSize = req.size;
            alloc.memoryTypeIndex = type;
            return CheckVk("vkAllocateMemory(buffer)", vk.vkAllocateMemory(vk.device, &alloc, nullptr, &memory))
                && CheckVk("vkBindBufferMemory", vk.vkBindBufferMemory(vk.device, handle, memory, 0));
        }

        void Destroy(const VulkanContext& vk)
        {
            if (handle != VK_NULL_HANDLE)
                vk.vkDestroyBuffer(vk.device, handle, nullptr);
            if (memory != VK_NULL_HANDLE)
                vk.vkFreeMemory(vk.device, memory, nullptr);
            handle = VK_NULL_HANDLE;
            memory = VK_NULL_HANDLE;
        }
    };

    bool RunCase(const VulkanContext& vk, const char* label, uint32_t renderWidth, uint32_t renderHeight,
        uint32_t outputWidth, uint32_t outputHeight, uint32_t frames)
    {
        std::printf("\n--- %s (%ux%u -> %ux%u, %u frames) ---\n",
            label, renderWidth, renderHeight, outputWidth, outputHeight, frames);

        Image color, depth, motion, output;
        StagingBuffer upload, zeroUpload, readback;
        auto cleanup = [&]() {
            readback.Destroy(vk);
            zeroUpload.Destroy(vk);
            upload.Destroy(vk);
            output.Destroy(vk);
            motion.Destroy(vk);
            depth.Destroy(vk);
            color.Destroy(vk);
        };

        const VkImageUsageFlags inputUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        const VkImageUsageFlags outputUsage =
            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

        if (!color.Create(vk, VK_FORMAT_R8G8B8A8_UNORM, renderWidth, renderHeight, inputUsage)
            || !depth.Create(vk, VK_FORMAT_R32_SFLOAT, renderWidth, renderHeight, inputUsage)
            || !motion.Create(vk, VK_FORMAT_R16G16_SFLOAT, renderWidth, renderHeight, inputUsage)
            || !output.Create(vk, VK_FORMAT_R8G8B8A8_UNORM, outputWidth, outputHeight, outputUsage))
        {
            cleanup();
            return false;
        }

        const VkDeviceSize colorBytes = static_cast<VkDeviceSize>(renderWidth) * renderHeight * 4;
        const VkDeviceSize outputBytes = static_cast<VkDeviceSize>(outputWidth) * outputHeight * 4;
        if (!upload.Create(vk, colorBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)
            || !zeroUpload.Create(vk, colorBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)
            || !readback.Create(vk, outputBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT))
        {
            cleanup();
            return false;
        }

        std::vector<uint32_t> pattern = Pattern(renderWidth, renderHeight);
        void* mapped = nullptr;
        if (!CheckVk("map upload", vk.vkMapMemory(vk.device, upload.memory, 0, colorBytes, 0, &mapped)))
        {
            cleanup();
            return false;
        }
        std::memcpy(mapped, pattern.data(), colorBytes);
        vk.vkUnmapMemory(vk.device, upload.memory);

        if (!CheckVk("map zeroUpload", vk.vkMapMemory(vk.device, zeroUpload.memory, 0, colorBytes, 0, &mapped)))
        {
            cleanup();
            return false;
        }
        std::memset(mapped, 0, colorBytes);
        vk.vkUnmapMemory(vk.device, zeroUpload.memory);

        // Upload color, zero depth & motion, and transition all images to FSR's expected layouts.
        if (!vk.Begin())
        {
            cleanup();
            return false;
        }
        vk.Transition(color.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vk.Transition(depth.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vk.Transition(motion.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

        VkBufferImageCopy copyRegion{};
        copyRegion.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copyRegion.imageExtent = {renderWidth, renderHeight, 1};
        vk.vkCmdCopyBufferToImage(vk.commandBuffer, upload.handle, color.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyRegion);
        vk.vkCmdCopyBufferToImage(vk.commandBuffer, zeroUpload.handle, depth.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyRegion);
        vk.vkCmdCopyBufferToImage(vk.commandBuffer, zeroUpload.handle, motion.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyRegion);

        vk.Transition(color.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        vk.Transition(depth.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        vk.Transition(motion.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        vk.Transition(output.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
            0, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

        if (!vk.SubmitAndWait())
        {
            cleanup();
            return false;
        }

        fsr::VulkanDevice fsrDevice{vk.physicalDevice, vk.device, reinterpret_cast<void*>(vk.getDeviceProcAddr)};
        fsr::SetLog(Log);

        std::vector<std::string> versions = fsr::ListVersions(&fsrDevice, fsr::GraphicsApi::Vulkan);
        std::printf("versions offered:");
        for (const std::string& v : versions)
            std::printf(" %s", v.c_str());
        std::printf("\n");
        if (versions.empty())
        {
            std::printf("no FSR versions offered\n");
            cleanup();
            return false;
        }

        fsr::Options options{renderWidth, renderHeight, outputWidth, outputHeight, ContextFlags};
        void* upscaler = nullptr;
        if (!CheckFsr("create", fsr::Create(&fsrDevice, fsr::GraphicsApi::Vulkan, options, &upscaler)))
        {
            cleanup();
            return false;
        }

        fsr::Info info = fsr::Describe(upscaler);
        std::printf("version: %s\n", info.version);
        std::printf("video memory: %.1f MB\n", static_cast<double>(info.videoMemory) / (1024.0 * 1024.0));

        const fsr::VulkanImage images[4] = {
            color.Describe(),
            depth.Describe(),
            motion.Describe(),
            output.Describe(),
        };

        const uint32_t phaseCount = renderWidth == outputWidth
            ? 8u
            : static_cast<uint32_t>(8.0f * (static_cast<float>(outputWidth) / renderWidth) * (static_cast<float>(outputWidth) / renderWidth) + 0.999f);

        for (uint32_t i = 0; i < frames; ++i)
        {
            fsr::Frame frame{};
            frame.renderWidth = renderWidth;
            frame.renderHeight = renderHeight;
            frame.outputWidth = outputWidth;
            frame.outputHeight = outputHeight;
            frame.jitterX = Halton(i % phaseCount + 1, 2) - 0.5f;
            frame.jitterY = Halton(i % phaseCount + 1, 3) - 0.5f;
            frame.motionScaleX = 1.0f;
            frame.motionScaleY = 1.0f;
            frame.cameraNear = 0.1f;
            frame.cameraFar = FLT_MAX;
            frame.cameraFovY = 1.0f;
            frame.frameTime = 16.6f;
            frame.flags = FrameFlags;
            frame.reset = i == 0 ? 1u : 0u;

            if (!vk.Begin())
            {
                fsr::Destroy(upscaler);
                cleanup();
                return false;
            }
            int32_t evaluated = fsr::Evaluate(upscaler, frame, vk.commandBuffer, images);
            bool submitted = evaluated == fsr::Ok && vk.SubmitAndWait();
            if (i == 0 || evaluated != fsr::Ok)
                std::printf("frame %u: evaluate %d\n", i, evaluated);
            if (!submitted)
            {
                fsr::Destroy(upscaler);
                cleanup();
                return false;
            }
        }

        // Read back output image to verify non-blank output and layout restoration.
        if (!vk.Begin())
        {
            fsr::Destroy(upscaler);
            cleanup();
            return false;
        }
        vk.Transition(output.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy readRegion{};
        readRegion.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        readRegion.imageExtent = {outputWidth, outputHeight, 1};
        vk.vkCmdCopyImageToBuffer(vk.commandBuffer, output.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.handle, 1, &readRegion);

        bool written = false;
        if (vk.SubmitAndWait()
            && CheckVk("map readback", vk.vkMapMemory(vk.device, readback.memory, 0, outputBytes, 0, &mapped)))
        {
            written = CheckOutput(static_cast<const uint8_t*>(mapped), outputWidth, outputHeight);
            vk.vkUnmapMemory(vk.device, readback.memory);
        }

        bool destroyed = CheckFsr("destroy", fsr::Destroy(upscaler));
        cleanup();
        return destroyed && written && info.version[0] != '\0' && info.videoMemory > 0;
    }

    bool RunDrs(const VulkanContext& vk)
    {
        std::printf("\n--- dynamic resolution scaling (1280x720 -> 853x480 -> 640x360 -> 1280x720) ---\n");
        const uint32_t maxW = OutputWidth;
        const uint32_t maxH = OutputHeight;
        Image color, depth, motion, output;
        StagingBuffer upload, zeroUpload, readback;
        auto cleanup = [&]() {
            readback.Destroy(vk);
            zeroUpload.Destroy(vk);
            upload.Destroy(vk);
            output.Destroy(vk);
            motion.Destroy(vk);
            depth.Destroy(vk);
            color.Destroy(vk);
        };

        const VkImageUsageFlags inputUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        const VkImageUsageFlags outputUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (!color.Create(vk, VK_FORMAT_R8G8B8A8_UNORM, maxW, maxH, inputUsage)
            || !depth.Create(vk, VK_FORMAT_R32_SFLOAT, maxW, maxH, inputUsage)
            || !motion.Create(vk, VK_FORMAT_R16G16_SFLOAT, maxW, maxH, inputUsage)
            || !output.Create(vk, VK_FORMAT_R8G8B8A8_UNORM, maxW, maxH, outputUsage))
        {
            cleanup();
            return false;
        }

        const VkDeviceSize bytes = static_cast<VkDeviceSize>(maxW) * maxH * 4;
        if (!upload.Create(vk, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)
            || !zeroUpload.Create(vk, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)
            || !readback.Create(vk, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT))
        {
            cleanup();
            return false;
        }

        std::vector<uint32_t> pattern = Pattern(maxW, maxH);
        void* mapped = nullptr;
        if (!CheckVk("map upload", vk.vkMapMemory(vk.device, upload.memory, 0, bytes, 0, &mapped)))
        {
            cleanup();
            return false;
        }
        std::memcpy(mapped, pattern.data(), bytes);
        vk.vkUnmapMemory(vk.device, upload.memory);

        if (!CheckVk("map zeroUpload", vk.vkMapMemory(vk.device, zeroUpload.memory, 0, bytes, 0, &mapped)))
        {
            cleanup();
            return false;
        }
        std::memset(mapped, 0, bytes);
        vk.vkUnmapMemory(vk.device, zeroUpload.memory);

        if (!vk.Begin())
        {
            cleanup();
            return false;
        }
        vk.Transition(color.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vk.Transition(depth.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vk.Transition(motion.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

        VkBufferImageCopy copyRegion{};
        copyRegion.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copyRegion.imageExtent = {maxW, maxH, 1};
        vk.vkCmdCopyBufferToImage(vk.commandBuffer, upload.handle, color.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyRegion);
        vk.vkCmdCopyBufferToImage(vk.commandBuffer, zeroUpload.handle, depth.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyRegion);
        vk.vkCmdCopyBufferToImage(vk.commandBuffer, zeroUpload.handle, motion.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyRegion);

        vk.Transition(color.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        vk.Transition(depth.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        vk.Transition(motion.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        vk.Transition(output.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
            0, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        if (!vk.SubmitAndWait())
        {
            cleanup();
            return false;
        }

        fsr::VulkanDevice fsrDevice{vk.physicalDevice, vk.device, reinterpret_cast<void*>(vk.getDeviceProcAddr)};
        fsr::SetLog(Log);

        fsr::Options options{maxW, maxH, maxW, maxH, ContextFlags};
        void* upscaler = nullptr;
        if (!CheckFsr("create", fsr::Create(&fsrDevice, fsr::GraphicsApi::Vulkan, options, &upscaler)))
        {
            cleanup();
            return false;
        }

        const fsr::VulkanImage images[4] = {
            color.Describe(),
            depth.Describe(),
            motion.Describe(),
            output.Describe(),
        };

        const uint32_t sizes[][2] = {{1280, 720}, {853, 480}, {640, 360}, {1280, 720}};
        for (uint32_t i = 0; i < 16; ++i)
        {
            const uint32_t rw = sizes[i / 4][0];
            const uint32_t rh = sizes[i / 4][1];
            fsr::Frame frame{};
            frame.renderWidth = rw;
            frame.renderHeight = rh;
            frame.outputWidth = maxW;
            frame.outputHeight = maxH;
            frame.jitterX = Halton((i % 8) + 1, 2) - 0.5f;
            frame.jitterY = Halton((i % 8) + 1, 3) - 0.5f;
            frame.motionScaleX = 1.0f;
            frame.motionScaleY = 1.0f;
            frame.cameraNear = 0.1f;
            frame.cameraFar = FLT_MAX;
            frame.cameraFovY = 1.0f;
            frame.frameTime = 16.6f;
            frame.flags = FrameFlags;
            frame.reset = i == 0 ? 1u : 0u;

            if (!vk.Begin())
            {
                fsr::Destroy(upscaler);
                cleanup();
                return false;
            }
            int32_t evaluated = fsr::Evaluate(upscaler, frame, vk.commandBuffer, images);
            if (evaluated != fsr::Ok || !vk.SubmitAndWait())
            {
                std::printf("DRS frame %u (%ux%u): evaluate %d\n", i, rw, rh, evaluated);
                fsr::Destroy(upscaler);
                cleanup();
                return false;
            }
        }

        if (!vk.Begin())
        {
            fsr::Destroy(upscaler);
            cleanup();
            return false;
        }
        vk.Transition(output.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy readRegion{};
        readRegion.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        readRegion.imageExtent = {maxW, maxH, 1};
        vk.vkCmdCopyImageToBuffer(vk.commandBuffer, output.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.handle, 1, &readRegion);

        bool written = false;
        if (vk.SubmitAndWait()
            && CheckVk("map readback", vk.vkMapMemory(vk.device, readback.memory, 0, bytes, 0, &mapped)))
        {
            written = CheckOutput(static_cast<const uint8_t*>(mapped), maxW, maxH);
            vk.vkUnmapMemory(vk.device, readback.memory);
        }

        bool destroyed = CheckFsr("destroy", fsr::Destroy(upscaler));
        cleanup();
        return destroyed && written;
    }

    bool RunStress(const VulkanContext& vk, uint32_t iterations)
    {
        std::printf("\n--- context lifecycle stress (%u create/destroy cycles) ---\n", iterations);
        fsr::VulkanDevice fsrDevice{vk.physicalDevice, vk.device, reinterpret_cast<void*>(vk.getDeviceProcAddr)};
        fsr::SetLog(Log);

        uint64_t firstMem = 0;
        for (uint32_t i = 0; i < iterations; ++i)
        {
            const uint32_t rw = (i % 2 == 0) ? 853u : 640u;
            const uint32_t rh = (i % 2 == 0) ? 480u : 360u;
            fsr::Options options{rw, rh, OutputWidth, OutputHeight, ContextFlags};
            void* upscaler = nullptr;
            if (!CheckFsr("stress create", fsr::Create(&fsrDevice, fsr::GraphicsApi::Vulkan, options, &upscaler)))
                return false;
            fsr::Info info = fsr::Describe(upscaler);
            if (i == 0)
                firstMem = info.videoMemory;
            if (!CheckFsr("stress destroy", fsr::Destroy(upscaler)))
                return false;
        }
        std::printf("completed %u create/destroy cycles cleanly (initial video memory: %.1f MB)\n",
            iterations, static_cast<double>(firstMem) / (1024.0 * 1024.0));
        return firstMem > 0;
    }

    bool RunMissingLibrary(const VulkanContext& vk)
    {
        std::printf("\n--- missing library check ---\n");
        fsr::VulkanDevice fsrDevice{vk.physicalDevice, vk.device, reinterpret_cast<void*>(vk.getDeviceProcAddr)};
        fsr::SetLog(Log);

        std::vector<std::string> versions = fsr::ListVersions(&fsrDevice, fsr::GraphicsApi::Vulkan);
        fsr::Options options{OutputWidth, OutputHeight, OutputWidth, OutputHeight, ContextFlags};
        void* upscaler = nullptr;
        int32_t result = fsr::Create(&fsrDevice, fsr::GraphicsApi::Vulkan, options, &upscaler);
        std::printf("missing-library create result: %d (expected %d), versions: %zu\n",
            result, fsr::ErrorLibraryMissing, versions.size());
        return result == fsr::ErrorLibraryMissing && upscaler == nullptr && versions.empty();
    }
}

int main(int argc, char** argv)
{
    const char* mode = argc > 1 ? argv[1] : "all";
    uint32_t frames = argc > 2 ? static_cast<uint32_t>(std::atoi(argv[2])) : 16;

    const bool minimalOnly = std::strcmp(mode, "vk11") == 0;
    VulkanContext vk;
    if (!vk.Init(minimalOnly))
    {
        std::printf("FAILED\n");
        return 1;
    }

    bool passed = false;
    if (std::strcmp(mode, "missing") == 0)
    {
        passed = RunMissingLibrary(vk);
    }
    else if (std::strcmp(mode, "native") == 0)
    {
        passed = RunCase(vk, "native AA", OutputWidth, OutputHeight, OutputWidth, OutputHeight, frames);
    }
    else if (std::strcmp(mode, "upscale") == 0)
    {
        passed = RunCase(vk, "quality upscale (1/1.5x)", 853, 480, OutputWidth, OutputHeight, frames);
    }
    else if (std::strcmp(mode, "drs") == 0)
    {
        passed = RunDrs(vk);
    }
    else if (std::strcmp(mode, "stress") == 0)
    {
        passed = RunStress(vk, 10);
    }
    else if (minimalOnly)
    {
        passed = RunCase(vk, "vk1.1 minimal upscale (1/1.5x)", 853, 480, OutputWidth, OutputHeight, 4);
    }
    else
    {
        passed = RunCase(vk, "native AA", OutputWidth, OutputHeight, OutputWidth, OutputHeight, frames)
            && RunCase(vk, "quality upscale (1/1.5x)", 853, 480, OutputWidth, OutputHeight, frames)
            && RunDrs(vk)
            && RunStress(vk, 10);

        if (passed)
        {
            VulkanContext vk11;
            passed = vk11.Init(true)
                && RunCase(vk11, "vk1.1 minimal upscale (1/1.5x)", 853, 480, OutputWidth, OutputHeight, 4);
        }
    }

    std::printf(passed ? "\nPASSED\n" : "\nFAILED\n");
    return passed ? 0 : 1;
}
