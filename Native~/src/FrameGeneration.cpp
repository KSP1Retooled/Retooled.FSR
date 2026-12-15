#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "FrameData.h"
#include "FrameGenerationD3D12.h"
#include "FrameGenerationProvider.h"
#include "IUnityGraphics.h"
#include "IUnityGraphicsVulkan.h"
#include "IUnityLog.h"
#include "framegeneration/include/ffx_framegeneration.h"
#include "framegeneration/include/vk/ffx_api_framegeneration_vk.h"

namespace
{
    using namespace retooled::fg;

    enum class Mode { Off, Proxy, On };
    constexpr size_t MaxImages = 6;
    constexpr size_t CaptureSlots = 3;
    constexpr uint32_t InterceptPriority = 2;

    IUnityGraphics* unityGraphics;
    IUnityGraphicsVulkanV2* unityVulkan;
    IUnityLog* unityLog;
    Mode mode = Mode::Off;
    int startupSelection;
    std::atomic<Availability> availability;
    bool presentCompatibilityProfile;
    bool d3d12Requested;
    bool vulkanIntercept;
    std::atomic<UnityGfxRenderer> renderer{ kUnityGfxRendererNull };
    std::atomic<bool> graphicsReady;
    bool deviceCallbackRegistered;

    std::mutex traceLock;
    FILE* traceFile;
    uint64_t traceRows;
    int64_t qpcFrequency;
    std::atomic<uint64_t> lastTracedFrame;
    std::atomic<bool> reportedExtensionNegotiation;

    std::mutex frameLock;
    std::array<FrameData, 64> frames;

    PFN_vkGetInstanceProcAddr nextInstanceProc;
    PFN_vkGetDeviceProcAddr nextDeviceProc;
    VkInstance instance;
    uint32_t instanceVersion;
    VkPhysicalDevice physicalDevice;
    VkDevice fgDevice;
    uint32_t graphicsFamily = VK_QUEUE_FAMILY_IGNORED;
    uint32_t presentQueueIndex;
    uint32_t acquireQueueIndex;

    std::mutex stateLock;
    std::mutex gameQueueLock;
    std::atomic<VkQueue> gameQueue;
    std::atomic<bool> canCapture;
    VkSwapchainKHR primary;
    VkSurfaceKHR primarySurface;
    uint64_t realPresentSequence;
    bool disableProxy;

    Provider api;

    struct CaptureImage
    {
        VkImage image;
        VkDeviceMemory memory;
        bool ready;
    };

    struct PreparedFrame
    {
        uint64_t id;
        uint64_t acquisition;
        uint32_t imageIndex;
        FfxApiResource color;
        bool reset;
    };

    struct Proxy
    {
        VkSwapchainKHR handle;
        VkDevice device;
        VkSurfaceKHR surface;
        VkExtent2D extent;
        VkFormat format;
        VkColorSpaceKHR colorSpace;
        VkFormat hudlessFormat;
        uint32_t imageCount;
        ffxContext context;
        ffxContext effect;
        ffxQueryDescSwapchainReplacementFunctionsVK functions;
        std::array<CaptureImage, CaptureSlots> captures;
        std::array<uint64_t, MaxImages> acquired;
        uint64_t acquisition;
        uint64_t lastPrepared;
        int64_t lastQpc;
        uint64_t lastPresented;
        PreparedFrame pending;
        PreparedFrame presenting;
        bool enabled;
        bool hasGenerated;
        bool captureBlocked;
        bool failed;
        bool retired;
    } proxy;

    // In-place AMD recreation keeps its VkSwapchainKHR. Give Unity a new identity so its later destroy call
    // for the previous generation cannot destroy the live proxy.
    struct SwapchainIdentity { uint64_t serial; };
    std::vector<SwapchainIdentity*> identities;
    uint64_t identitySerial;
    VkSwapchainKHR proxyIdentity;

    void Log(const char* message, bool warning = false)
    {
        if (unityLog)
            unityLog->Log(warning ? kUnityLogTypeWarning : kUnityLogTypeLog, message, "", 0);
    }

    int64_t Qpc()
    {
        LARGE_INTEGER time{};
        QueryPerformanceCounter(&time);
        return time.QuadPart;
    }

    void Trace(const char* event, VkSwapchainKHR swapchain = VK_NULL_HANDLE, uint64_t frame = 0,
        uint64_t value = 0, int64_t result = 0, int64_t qpc = 0)
    {
        if (!traceFile)
            return;

        std::lock_guard lock(traceLock);
        std::fprintf(traceFile, "%lld,%lld,%s,%llx,%llu,%llu,%lld\n",
            static_cast<long long>(qpc ? qpc : Qpc()), static_cast<long long>(qpcFrequency), event,
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(swapchain)),
            static_cast<unsigned long long>(frame), static_cast<unsigned long long>(value), static_cast<long long>(result));
        if (++traceRows % 120 == 0)
            std::fflush(traceFile);
    }

    std::string_view Trim(std::string_view text)
    {
        constexpr std::string_view whitespace = " \t\r\n";
        const auto first = text.find_first_not_of(whitespace);
        return first == text.npos ? std::string_view{} : text.substr(first, text.find_last_not_of(whitespace) - first + 1);
    }

    int ReadSavedSelection()
    {
        // Unity creates the Vulkan device before the managed settings loader runs. Read the setting from the
        // installation that owns this executable, even when a launcher starts it with another working directory.
        std::wstring executable(32768, L'\0');
        const auto length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
        if (!length || length >= executable.size())
            return 0;
        executable.resize(length);
        const auto root = std::filesystem::path(executable).parent_path();
        std::ifstream settings(root / L"settings.cfg");
        int selection = 0;
        int depth = 0;
        for (std::string line; std::getline(settings, line);)
        {
            auto text = Trim(std::string_view(line).substr(0, line.find("//")));
            if (text.starts_with("\xef\xbb\xbf"))
                text = Trim(text.substr(3));
            if (text == "{")
                ++depth;
            else if (text == "}" && depth > 0)
                --depth;
            else if (depth == 0)
            {
                const auto equals = text.find('=');
                if (equals != text.npos && Trim(text.substr(0, equals)) == "FRAME_GENERATION_MODE")
                {
                    auto value = Trim(text.substr(equals + 1));
                    if (value.starts_with('+'))
                        value.remove_prefix(1);
                    selection = 0;
                    if (value.empty())
                        continue;
                    int parsed = 0;
                    const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
                    selection = result.ec == std::errc{} && result.ptr == value.data() + value.size() && parsed == 1 ? 1 : 0;
                }
            }
        }
        return selection;
    }

    void ReadOptions()
    {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        qpcFrequency = frequency.QuadPart;

        int count = 0;
        LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &count);
        bool launchOverride = false;
        bool explicitlyD3d12Compatible = true;
        std::wstring path;
        for (int i = 1; i < count; ++i)
        {
            const std::wstring arg = arguments[i];
            if (arg == L"-force-d3d12")
                explicitlyD3d12Compatible = true;
            else if (arg == L"-force-vulkan" || arg == L"-force-d3d11" || arg == L"-force-glcore")
                explicitlyD3d12Compatible = false;

            if (arg.starts_with(L"-retooled-fg="))
            {
                launchOverride = true;
                if (arg == L"-retooled-fg=on")
                    mode = Mode::On;
                else if (arg == L"-retooled-fg=proxy")
                    mode = Mode::Proxy;
                else
                    mode = Mode::Off;
                // Off leaves Unity's Vulkan device and presentation alone, the same as an unset setting.
                presentCompatibilityProfile = mode != Mode::Off;
            }
            else if (arg == L"-retooled-fg-trace")
            {
                wchar_t temp[MAX_PATH]{};
                if (GetTempPathW(MAX_PATH, temp))
                    path = std::wstring(temp) + L"Retooled.FrameGeneration-" + std::to_wstring(GetCurrentProcessId()) + L".csv";
            }
            else if (arg.starts_with(L"-retooled-fg-trace="))
                path = arg.substr(std::wcslen(L"-retooled-fg-trace="));
        }
        LocalFree(arguments);
        startupSelection = launchOverride ? -1 : ReadSavedSelection();
        if (startupSelection == 1)
        {
            mode = Mode::On;
            presentCompatibilityProfile = true;
        }
        d3d12Requested = mode == Mode::On && explicitlyD3d12Compatible;
        if (!path.empty())
        {
            traceFile = _wfopen(path.c_str(), L"w");
            if (traceFile)
            {
                std::fputs("qpc,qpc_frequency,event,swapchain,frame_id,value,result\n", traceFile);
                Trace("startup", VK_NULL_HANDLE, 0, static_cast<uint64_t>(mode));
            }
            else
                Log("[FrameGeneration] could not open the requested CSV trace", true);
        }
    }

    template <class Fn>
    Fn FromInstance(const char* name)
    {
        return reinterpret_cast<Fn>(nextInstanceProc(instance, name));
    }

    template <class Fn>
    Fn FromDevice(VkDevice device, const char* name)
    {
        return reinterpret_cast<Fn>(nextDeviceProc(device, name));
    }

    uint64_t ProviderVersion(VkDevice device, uint64_t createType, const char* wanted)
    {
        VkDeviceContext vkContext{ device, physicalDevice, nextDeviceProc };
        return api.Version(&vkContext, createType, wanted);
    }

    void LogProvider(ffxContext* context, const char* prefix)
    {
        const auto version = api.ContextName(context);
        if (!version.empty())
            Log((prefix + version).c_str());
    }

    bool IsProxyIdentity(VkSwapchainKHR handle)
    {
        for (auto* identity : identities)
        {
            if (reinterpret_cast<VkSwapchainKHR>(identity) == handle)
                return true;
        }
        return false;
    }

    VkSwapchainKHR NewIdentity()
    {
        auto* identity = new SwapchainIdentity{ ++identitySerial };
        identities.push_back(identity);
        return reinterpret_cast<VkSwapchainKHR>(identity);
    }

    void ForgetIdentity(VkSwapchainKHR handle)
    {
        for (auto it = identities.begin(); it != identities.end(); ++it)
        {
            if (reinterpret_cast<VkSwapchainKHR>(*it) == handle)
            {
                delete *it;
                identities.erase(it);
                return;
            }
        }
    }

    template <class T>
    const T* FindChain(const void* chain, VkStructureType type)
    {
        for (auto* entry = static_cast<const VkBaseInStructure*>(chain); entry; entry = entry->pNext)
        {
            if (entry->sType == type)
                return reinterpret_cast<const T*>(entry);
        }
        return nullptr;
    }

    // Unity and other plugins can already have added these structures. Vulkan forbids adding a second copy, or
    // mixing Vulkan12Features with a promoted feature structure. Restore the caller's fields before returning.
    struct FeatureOverride
    {
        VkBool32& field;
        const VkBool32 original;

        explicit FeatureOverride(VkBool32& value) : field(value), original(value) { field = VK_TRUE; }
        ~FeatureOverride() { field = original; }
    };

    VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo* info,
        const VkAllocationCallbacks* allocator, VkInstance* output)
    {
        auto create = reinterpret_cast<PFN_vkCreateInstance>(nextInstanceProc(VK_NULL_HANDLE, "vkCreateInstance"));
        const VkResult result = create(info, allocator, output);
        if (result == VK_SUCCESS)
        {
            instance = *output;
            instanceVersion = info->pApplicationInfo ? info->pApplicationInfo->apiVersion : VK_API_VERSION_1_0;
            nextDeviceProc = FromInstance<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr");
        }
        return result;
    }

    // Whether the GPU has what AMD's frame generation needs: Vulkan 1.2, timeline semaphores and storage images
    // without a declared format.
    bool SupportsFrameGeneration(VkPhysicalDevice physical)
    {
        if (instanceVersion < VK_API_VERSION_1_2)
            return false;

        auto getProperties = FromInstance<PFN_vkGetPhysicalDeviceProperties>("vkGetPhysicalDeviceProperties");
        auto getFeatures = FromInstance<PFN_vkGetPhysicalDeviceFeatures2>("vkGetPhysicalDeviceFeatures2");
        auto formatProperties = FromInstance<PFN_vkGetPhysicalDeviceFormatProperties>("vkGetPhysicalDeviceFormatProperties");
        if (!getProperties || !getFeatures || !formatProperties)
            return false;

        VkPhysicalDeviceProperties adapter{};
        getProperties(physical, &adapter);
        if (adapter.apiVersion < VK_API_VERSION_1_2)
            return false;

        VkFormatProperties format{};
        formatProperties(physical, VK_FORMAT_R16G16B16A16_UNORM, &format);
        VkPhysicalDeviceTimelineSemaphoreFeatures timeline{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES };
        VkPhysicalDeviceFeatures2 available{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &timeline };
        getFeatures(physical, &available);
        return (format.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && timeline.timelineSemaphore
            && available.features.shaderStorageImageExtendedFormats && available.features.shaderStorageImageReadWithoutFormat
            && available.features.shaderStorageImageWriteWithoutFormat;
    }

    // Whether a presentable graphics queue family has two queues left for AMD's swapchain after Unity takes one.
    bool HasSpareGraphicsQueues(VkPhysicalDevice physical)
    {
        auto queueProperties = FromInstance<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
            "vkGetPhysicalDeviceQueueFamilyProperties");
        auto win32Present = FromInstance<PFN_vkGetPhysicalDeviceWin32PresentationSupportKHR>(
            "vkGetPhysicalDeviceWin32PresentationSupportKHR");
        if (!queueProperties || !win32Present)
            return false;

        uint32_t familyCount = 0;
        queueProperties(physical, &familyCount, nullptr);
        std::vector<VkQueueFamilyProperties> families(familyCount);
        queueProperties(physical, &familyCount, families.data());
        constexpr auto graphicsCompute = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
        for (uint32_t family = 0; family < familyCount; ++family)
        {
            if ((families[family].queueFlags & graphicsCompute) == graphicsCompute && families[family].queueCount >= 3
                && win32Present(physical, family))
                return true;
        }
        return false;
    }

    bool IsSdkIncompatiblePresentExtension(const char* name)
    {
        constexpr const char* names[] = {
            "VK_KHR_present_id", "VK_KHR_present_wait", "VK_KHR_present_id2", "VK_KHR_present_wait2",
            "VK_EXT_present_timing", "VK_GOOGLE_display_timing", "VK_NV_low_latency2"
        };
        for (const char* incompatible : names)
        {
            if (std::strcmp(name, incompatible) == 0)
                return true;
        }
        return false;
    }

    VKAPI_ATTR VkResult VKAPI_CALL EnumerateDeviceExtensions(VkPhysicalDevice physical, const char* layer,
        uint32_t* count, VkExtensionProperties* output)
    {
        const auto enumerate = FromInstance<PFN_vkEnumerateDeviceExtensionProperties>("vkEnumerateDeviceExtensionProperties");
        if (layer)
            return enumerate(physical, layer, count, output);

        // AMD's swapchain has no present ID or wait-by-ID API. Hide these optional extensions before Unity sets its
        // device capabilities, so its render loop never relies on IDs that AMD can't pass on. A device that can't
        // host AMD's swapchain keeps them, because CreateDevice gives it conventional presentation anyway.
        if (!api.create || !SupportsFrameGeneration(physical) || !HasSpareGraphicsQueues(physical))
            return enumerate(physical, layer, count, output);

        std::vector<VkExtensionProperties> extensions;
        VkResult result = VK_INCOMPLETE;
        for (int attempt = 0; attempt < 3 && result == VK_INCOMPLETE; ++attempt)
        {
            uint32_t available = 0;
            result = enumerate(physical, nullptr, &available, nullptr);
            if (result != VK_SUCCESS || !available)
            {
                *count = available;
                return result;
            }

            extensions.resize(available);
            result = enumerate(physical, nullptr, &available, extensions.data());
            if (result == VK_SUCCESS)
                extensions.resize(available);
        }
        if (result != VK_SUCCESS)
            return result == VK_INCOMPLETE ? enumerate(physical, nullptr, count, output) : result;

        const auto removed = std::erase_if(extensions, [](const VkExtensionProperties& extension)
        {
            return IsSdkIncompatiblePresentExtension(extension.extensionName);
        });
        if (removed && !reportedExtensionNegotiation.exchange(true))
        {
            Trace("vulkan_present_extensions_negotiated", VK_NULL_HANDLE, 0, removed);
            Log("[FrameGeneration] Vulkan presentation IDs and present timing are disabled for frame generation");
        }

        const auto total = static_cast<uint32_t>(extensions.size());
        const uint32_t written = output ? std::min(*count, total) : total;
        if (output && written)
            std::copy_n(extensions.data(), written, output);
        *count = written;
        return written == total ? VK_SUCCESS : VK_INCOMPLETE;
    }

    VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* info,
        const VkAllocationCallbacks* allocator, VkDevice* output)
    {
        auto create = FromInstance<PFN_vkCreateDevice>("vkCreateDevice");
        if (mode == Mode::Off || !api.create || fgDevice)
            return create(physical, info, allocator, output);

        availability = Availability::DeviceUnsupported;
        auto queueProperties = FromInstance<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
            "vkGetPhysicalDeviceQueueFamilyProperties");
        auto win32Present = FromInstance<PFN_vkGetPhysicalDeviceWin32PresentationSupportKHR>(
            "vkGetPhysicalDeviceWin32PresentationSupportKHR");
        if (!queueProperties || !win32Present)
            return create(physical, info, allocator, output);

        for (uint32_t i = 0; i < info->enabledExtensionCount; ++i)
        {
            const auto* name = info->ppEnabledExtensionNames[i];
            if (IsSdkIncompatiblePresentExtension(name))
            {
                Log((std::string("[FrameGeneration] enabled extension requires conventional presentation: ") + name).c_str(), true);
                Trace("vulkan_present_extension_fallback", VK_NULL_HANDLE, 0, i);
                return create(physical, info, allocator, output);
            }
        }

        if (!SupportsFrameGeneration(physical))
        {
            Log("[FrameGeneration] Vulkan device lacks Vulkan 1.2, timeline semaphores or storage image features", true);
            return create(physical, info, allocator, output);
        }
        VkPhysicalDeviceTimelineSemaphoreFeatures timeline{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES };

        availability = Availability::QueuesUnavailable;
        uint32_t familyCount = 0;
        queueProperties(physical, &familyCount, nullptr);
        std::vector<VkQueueFamilyProperties> families(familyCount);
        queueProperties(physical, &familyCount, families.data());
        std::vector<VkDeviceQueueCreateInfo> queues(info->pQueueCreateInfos,
            info->pQueueCreateInfos + info->queueCreateInfoCount);
        for (auto& queue : queues)
        {
            const uint32_t family = queue.queueFamilyIndex;
            if (family >= families.size() || queue.flags || queue.pNext || !win32Present(physical, family))
                continue;

            const auto& caps = families[family];
            constexpr auto graphicsCompute = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
            if ((caps.queueFlags & graphicsCompute) != graphicsCompute || caps.queueCount < queue.queueCount + 2)
                continue;

            bool separateQueueGroup = false;
            for (const auto& other : queues)
                separateQueueGroup |= &other != &queue && other.queueFamilyIndex == family;
            if (separateQueueGroup)
                continue;

            const uint32_t unityQueues = queue.queueCount;
            std::vector<float> priorities(queue.pQueuePriorities, queue.pQueuePriorities + unityQueues);
            priorities.resize(unityQueues + 2, 1.0f);
            queue.queueCount = static_cast<uint32_t>(priorities.size());
            queue.pQueuePriorities = priorities.data();
            VkDeviceCreateInfo patched = *info;
            patched.pQueueCreateInfos = queues.data();
            VkPhysicalDeviceFeatures legacy = info->pEnabledFeatures ? *info->pEnabledFeatures : VkPhysicalDeviceFeatures{};

            auto* aggregated = const_cast<VkPhysicalDeviceFeatures2*>(FindChain<VkPhysicalDeviceFeatures2>(
                info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2));
            auto* vulkan12 = const_cast<VkPhysicalDeviceVulkan12Features*>(FindChain<VkPhysicalDeviceVulkan12Features>(
                info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES));
            auto* timelineFeature = const_cast<VkPhysicalDeviceTimelineSemaphoreFeatures*>(
                FindChain<VkPhysicalDeviceTimelineSemaphoreFeatures>(info->pNext,
                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES));
            if (!aggregated)
                patched.pEnabledFeatures = &legacy;
            VkPhysicalDeviceFeatures& enabled = aggregated ? aggregated->features : legacy;
            VkBool32& timelineEnabled = vulkan12 ? vulkan12->timelineSemaphore
                : timelineFeature ? timelineFeature->timelineSemaphore : timeline.timelineSemaphore;
            if (!vulkan12 && !timelineFeature)
            {
                timeline.pNext = const_cast<void*>(patched.pNext);
                patched.pNext = &timeline;
            }

            VkResult result;
            {
                FeatureOverride timelineOverride(timelineEnabled);
                FeatureOverride formatOverride(enabled.shaderStorageImageExtendedFormats);
                FeatureOverride readOverride(enabled.shaderStorageImageReadWithoutFormat);
                FeatureOverride writeOverride(enabled.shaderStorageImageWriteWithoutFormat);
                result = create(physical, &patched, allocator, output);
            }
            if (result == VK_SUCCESS)
            {
                fgDevice = *output;
                physicalDevice = physical;
                graphicsFamily = family;
                presentQueueIndex = unityQueues;
                acquireQueueIndex = unityQueues + 1;
                availability = Availability::Initializing;
                Trace("device_queues", VK_NULL_HANDLE, 0, family, unityQueues);
                return result;
            }
            Trace("device_fallback", VK_NULL_HANDLE, 0, family, result);
            Log("[FrameGeneration] Vulkan could not reserve separate present/acquire queues", true);
            return create(physical, info, allocator, output);
        }
        Log("[FrameGeneration] no Unity graphics queue family has two free present/acquire queues", true);
        return create(physical, info, allocator, output);
    }

    // AMD's presenter threads submit to Unity's graphics queue through SubmitFidelityFx. Vulkan requires every call
    // that uses a queue to be externally synchronized, so Unity's own calls on that queue take the same lock. The
    // loader's trampolines from vkGetInstanceProcAddr work for any device, so the hot paths look them up once.
    VKAPI_ATTR VkResult VKAPI_CALL Submit(VkQueue queue, uint32_t count, const VkSubmitInfo* infos, VkFence fence)
    {
        static const auto submit = FromInstance<PFN_vkQueueSubmit>("vkQueueSubmit");
        if (queue != gameQueue)
            return submit(queue, count, infos, fence);

        std::lock_guard lock(gameQueueLock);
        return submit(queue, count, infos, fence);
    }

    VkResult SubmitFidelityFx(uint32_t count, const VkSubmitInfo* infos, VkFence fence)
    {
        return Submit(gameQueue, count, infos, fence);
    }

    template <bool khr>
    VKAPI_ATTR VkResult VKAPI_CALL Submit2(VkQueue queue, uint32_t count, const VkSubmitInfo2* infos, VkFence fence)
    {
        static const auto submit = []
        {
            const char* name = khr ? "vkQueueSubmit2KHR" : "vkQueueSubmit2";
            const auto fromInstance = FromInstance<PFN_vkQueueSubmit2>(name);
            return fromInstance || !fgDevice ? fromInstance : FromDevice<PFN_vkQueueSubmit2>(fgDevice, name);
        }();
        if (queue != gameQueue)
            return submit(queue, count, infos, fence);

        std::lock_guard lock(gameQueueLock);
        return submit(queue, count, infos, fence);
    }

    VKAPI_ATTR VkResult VKAPI_CALL QueueBindSparse(VkQueue queue, uint32_t count, const VkBindSparseInfo* infos, VkFence fence)
    {
        static const auto bind = FromInstance<PFN_vkQueueBindSparse>("vkQueueBindSparse");
        if (queue != gameQueue)
            return bind(queue, count, infos, fence);

        std::lock_guard lock(gameQueueLock);
        return bind(queue, count, infos, fence);
    }

    // Waiting on the queue while holding the lock could block an AMD submission that the queued work waits for.
    // Submit a fence behind the queued work instead, and wait for it outside the lock.
    VKAPI_ATTR VkResult VKAPI_CALL QueueWaitIdle(VkQueue queue)
    {
        static const auto wait = FromInstance<PFN_vkQueueWaitIdle>("vkQueueWaitIdle");
        const VkDevice device = fgDevice;
        if (queue != gameQueue || !device)
            return wait(queue);

        const VkFenceCreateInfo info{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        VkFence fence{};
        VkResult result = FromDevice<PFN_vkCreateFence>(device, "vkCreateFence")(device, &info, nullptr, &fence);
        if (result != VK_SUCCESS)
            return result;
        result = Submit(queue, 0, nullptr, fence);
        if (result == VK_SUCCESS)
            result = FromDevice<PFN_vkWaitForFences>(device, "vkWaitForFences")(device, 1, &fence, VK_TRUE, UINT64_MAX);
        FromDevice<PFN_vkDestroyFence>(device, "vkDestroyFence")(device, fence, nullptr);
        return result;
    }

    // The game encodes its 3D image for the display before it hands it over, so the image has the backbuffer's
    // encoding: 8-bit sRGB, 10-bit PQ (HDR10) or linear half floats (scRGB). AMD finds the UI by comparing the two.
    VkFormat HudlessFormat(VkFormat backBuffer)
    {
        switch (backBuffer)
        {
            case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
            case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
                return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
            case VK_FORMAT_R16G16B16A16_SFLOAT:
                return VK_FORMAT_R16G16B16A16_SFLOAT;
            default:
                return VK_FORMAT_R8G8B8A8_UNORM;
        }
    }

    bool IsPresentable(VkFormat format, VkColorSpaceKHR colorSpace)
    {
        switch (colorSpace)
        {
            case VK_COLOR_SPACE_SRGB_NONLINEAR_KHR:
                return format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_R8G8B8A8_UNORM
                    || format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || format == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
            case VK_COLOR_SPACE_HDR10_ST2084_EXT:
                return format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || format == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
            case VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT:
                return format == VK_FORMAT_R16G16B16A16_SFLOAT;
            default:
                return false;
        }
    }

    bool SupportsSwapchain(VkDevice device, const VkSwapchainCreateInfoKHR& info)
    {
        if (device != fgDevice || !device || info.flags || info.imageExtent.width == 0 || info.imageExtent.height == 0
            || info.imageArrayLayers != 1 || info.minImageCount == 0 || info.minImageCount > MaxImages
            || info.imageSharingMode != VK_SHARING_MODE_EXCLUSIVE || !IsPresentable(info.imageFormat, info.imageColorSpace))
            return false;

        for (auto* entry = static_cast<const VkBaseInStructure*>(info.pNext); entry; entry = entry->pNext)
        {
            switch (entry->sType)
            {
                case VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT:
                case VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO:
                case VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_EXT:
                    break;
                default:
                    return false;
            }
        }

        auto getSurfaceSupport = FromInstance<PFN_vkGetPhysicalDeviceSurfaceSupportKHR>("vkGetPhysicalDeviceSurfaceSupportKHR");
        auto getSurfaceCaps = FromInstance<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(
            "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
        auto imageFormat = FromInstance<PFN_vkGetPhysicalDeviceImageFormatProperties>(
            "vkGetPhysicalDeviceImageFormatProperties");
        VkSurfaceCapabilitiesKHR surface{};
        VkBool32 present = VK_FALSE;
        VkImageFormatProperties image{};
        constexpr auto surfaceUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        constexpr auto proxyUsage = surfaceUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_STORAGE_BIT;
        return getSurfaceSupport && getSurfaceCaps && imageFormat
            && getSurfaceSupport(physicalDevice, graphicsFamily, info.surface, &present) == VK_SUCCESS && present
            && getSurfaceCaps(physicalDevice, info.surface, &surface) == VK_SUCCESS
            && (surface.supportedUsageFlags & surfaceUsage) == surfaceUsage
            && imageFormat(physicalDevice, info.imageFormat, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, proxyUsage,
                0, &image) == VK_SUCCESS;
    }

    bool CreateEffect()
    {
        const uint64_t versionId = ProviderVersion(proxy.device, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, "3.1.6");
        if (!versionId)
        {
            Log("[FrameGeneration] AMD analytical frame generation 3.1.6 is unavailable", true);
            return false;
        }

        ffxOverrideVersion select{ { FFX_API_DESC_TYPE_OVERRIDE_VERSION }, versionId };
        ffxCreateBackendVKDesc backend{};
        backend.header = { FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK, &select.header };
        backend.deviceContext = { proxy.device, physicalDevice, nextDeviceProc };
        ffxCreateContextDescFrameGenerationVersion abi{};
        abi.header = { FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION, &backend.header };
        abi.version = FFX_FRAMEGENERATION_VERSION;
        ffxCreateContextDescFrameGenerationHudless hudless{};
        hudless.header = { FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS, &abi.header };
        hudless.hudlessBackBufferFormat = ffxApiGetSurfaceFormatVK(proxy.hudlessFormat);
        ffxCreateContextDescFrameGeneration effect{};
        effect.header = { FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, &hudless.header };
        effect.flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED | FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;
        if (proxy.colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
            effect.flags |= FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE;
        effect.displaySize = { proxy.extent.width, proxy.extent.height };
        effect.maxRenderSize = effect.displaySize;
        effect.backBufferFormat = ffxApiGetSurfaceFormatVK(proxy.format);
        const auto result = api.create(&proxy.effect, &effect.header, nullptr);
        Trace("effect_create", proxyIdentity, 0, versionId, result);
        if (result != FFX_API_RETURN_OK)
        {
            Log("[FrameGeneration] AMD frame generation context creation failed; the proxy will present real frames", true);
            return false;
        }

        LogProvider(&proxy.effect, "[FrameGeneration] Vulkan frame generation provider ");
        return true;
    }

    void SetProxyDescription(const VkSwapchainCreateInfoKHR& info)
    {
        proxy.extent = info.imageExtent;
        proxy.format = info.imageFormat;
        proxy.colorSpace = info.imageColorSpace;
        proxy.hudlessFormat = HudlessFormat(info.imageFormat);
        proxy.imageCount = info.minImageCount;
        proxy.acquired.fill(0);
        proxy.lastPrepared = 0;
        proxy.lastPresented = 0;
        proxy.pending = {};
        proxy.presenting = {};
        proxy.hasGenerated = false;
        proxy.captureBlocked = false;
        proxy.failed = false;
        if (mode == Mode::On)
        {
            const bool ready = CreateEffect();
            availability = ready ? Availability::Initializing : Availability::EffectUnavailable;
            canCapture = ready;
        }
    }

    struct ProxyCreation
    {
        bool ready{};
        VkSwapchainKHR conventional{};
        VkResult failure{ VK_SUCCESS };
    };

    ProxyCreation CreateProxy(VkDevice device, VkSwapchainCreateInfoKHR& createInfo)
    {
        const uint64_t versionId = ProviderVersion(device, FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK, "3.1.7");
        if (!versionId)
        {
            Log("[FrameGeneration] AMD Vulkan swapchain provider 3.1.7 is unavailable", true);
            return {};
        }

        const auto getQueue = FromDevice<PFN_vkGetDeviceQueue>(device, "vkGetDeviceQueue");
        const UnityVulkanInstance unityInstance = graphicsReady ? unityVulkan->Instance() : UnityVulkanInstance{};
        VkQueue graphics = unityInstance.device == device && unityInstance.queueFamilyIndex == graphicsFamily
            ? unityInstance.graphicsQueue : VK_NULL_HANDLE;
        if (!graphics)
            getQueue(device, graphicsFamily, 0, &graphics);

        VkQueue present{};
        VkQueue acquire{};
        getQueue(device, graphicsFamily, presentQueueIndex, &present);
        getQueue(device, graphicsFamily, acquireQueueIndex, &acquire);
        if (!graphics || !present || !acquire || graphics == present || graphics == acquire || present == acquire)
            return {};

        ffxOverrideVersion select{ { FFX_API_DESC_TYPE_OVERRIDE_VERSION }, versionId };
        ffxCreateContextDescFrameGenerationSwapChainVersionVK abi{};
        abi.header = { FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_VK, &select.header };
        abi.version = FFX_FRAMEGENERATION_SWAPCHAIN_VK_VERSION;
        ffxCreateContextDescFrameGenerationSwapChainVK swapchain{};
        swapchain.header = { FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK, &abi.header };
        swapchain.physicalDevice = physicalDevice;
        swapchain.device = device;
        swapchain.swapchain = &proxy.handle;
        swapchain.createInfo = createInfo;
        swapchain.gameQueue = { graphics, graphicsFamily, &SubmitFidelityFx };
        swapchain.presentQueue = { present, graphicsFamily, nullptr };
        swapchain.imageAcquireQueue = { acquire, graphicsFamily, nullptr };
        swapchain.asyncComputeQueue = { VK_NULL_HANDLE, graphicsFamily, nullptr };

        VkSwapchainKHR transition{};
        if (createInfo.oldSwapchain)
        {
            // AMD takes ownership of its input swapchain. Give it a new chain so Unity retains ownership of its
            // retired chain and can finish with its images before destroying it.
            const auto create = FromDevice<PFN_vkCreateSwapchainKHR>(device, "vkCreateSwapchainKHR");
            const VkResult result = create(device, &createInfo, nullptr, &transition);
            Trace("swapchain_recovery_transition", transition, 0, 0, result);
            if (result != VK_SUCCESS)
                return { false, VK_NULL_HANDLE, result };

            proxy.handle = transition;
            swapchain.createInfo.oldSwapchain = transition;
            createInfo.oldSwapchain = VK_NULL_HANDLE;
        }

        gameQueue = graphics;
        const auto result = api.create(&proxy.context, &swapchain.header, nullptr);
        Trace("swapchain_provider_create", VK_NULL_HANDLE, 0, versionId, result);
        if (result != FFX_API_RETURN_OK)
        {
            proxy = {};
            // With matching handles, the pinned provider destroys the input even if creating its replacement fails.
            // A failure before entering the replacement leaves the transition available for ordinary presentation.
            if (result == FFX_API_RETURN_ERROR_RUNTIME_ERROR)
                transition = VK_NULL_HANDLE;
            return { false, transition };
        }

        proxy.functions.header.type = FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_FUNCTIONS_VK;
        const auto query = api.query(&proxy.context, &proxy.functions.header);
        if (query != FFX_API_RETURN_OK || !proxy.functions.pOutCreateSwapchainFFXAPI
            || !proxy.functions.pOutDestroySwapchainFFXAPI || !proxy.functions.pOutGetSwapchainImagesKHR
            || !proxy.functions.pOutAcquireNextImageKHR || !proxy.functions.pOutQueuePresentKHR)
        {
            // After a successful create only AMD can dispose its proxy handle. AMD's shutdown order destroys the
            // swapchain context first and the swapchain after it.
            const auto destroySwapchain = proxy.functions.pOutDestroySwapchainFFXAPI;
            api.destroy(&proxy.context, nullptr);
            if (destroySwapchain)
                destroySwapchain(device, proxy.handle, nullptr, proxy.handle);
            proxy = {};
            return {};
        }

        proxy.device = device;
        proxy.surface = createInfo.surface;
        proxyIdentity = NewIdentity();
        SetProxyDescription(createInfo);
        LogProvider(&proxy.context, "[FrameGeneration] Vulkan swapchain provider ");
        return { true };
    }
    void DisableGeneration()
    {
        if (!proxy.enabled || !proxy.effect)
            return;

        ffxConfigureDescFrameGeneration config{};
        config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        config.swapChain = proxy.handle;
        config.frameID = proxy.lastPresented;
        const auto result = api.configure(&proxy.effect, &config.header);
        Trace("generation_disable", proxyIdentity, proxy.lastPresented, 0, result);
        proxy.enabled = false;
    }

    void Drain()
    {
        canCapture = false;
        DisableGeneration();
        const ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK wait{
            { FFX_API_DISPATCH_DESC_TYPE_FGSWAPCHAIN_WAIT_FOR_PRESENTS_VK }
        };
        const auto result = api.dispatch(&proxy.context, &wait.header);
        Trace("proxy_drain", proxyIdentity, proxy.lastPresented,
            proxy.functions.pOutGetLastPresentCountFFXAPI ? proxy.functions.pOutGetLastPresentCountFFXAPI(proxy.handle) : 0,
            result);
    }

    void DestroyEffect()
    {
        for (auto& capture : proxy.captures)
        {
            if (capture.image)
                FromDevice<PFN_vkDestroyImage>(proxy.device, "vkDestroyImage")(proxy.device, capture.image, nullptr);
            if (capture.memory)
                FromDevice<PFN_vkFreeMemory>(proxy.device, "vkFreeMemory")(proxy.device, capture.memory, nullptr);
            capture = {};
        }
        if (proxy.effect)
            api.destroy(&proxy.effect, nullptr);
        proxy.effect = nullptr;
    }

    void DestroyProxy()
    {
        if (!proxy.context)
            return;

        Drain();
        DestroyEffect();
        const auto destroy = proxy.functions.pOutDestroySwapchainFFXAPI;
        api.destroy(&proxy.context, nullptr);
        destroy(proxy.device, proxy.handle, nullptr, proxy.handle);
        Trace("proxy_destroy", proxyIdentity);
        proxy = {};
        proxyIdentity = VK_NULL_HANDLE;
    }

    bool RecreateProxy(const VkSwapchainCreateInfoKHR& info)
    {
        Drain();
        DestroyEffect();
        VkSwapchainCreateInfoKHR copy = info;
        copy.oldSwapchain = VK_NULL_HANDLE;
        VkSwapchainKHR replacement = VK_NULL_HANDLE;
        const VkResult result = proxy.functions.pOutCreateSwapchainFFXAPI(proxy.device, &copy, nullptr,
            &replacement, proxy.handle);
        Trace("proxy_recreate", proxyIdentity, 0, 0, result);
        if (result != VK_SUCCESS || replacement != proxy.handle)
            return false;

        proxyIdentity = NewIdentity();
        SetProxyDescription(info);
        return true;
    }

    bool HasAcquiredImage();

    VKAPI_ATTR VkResult VKAPI_CALL CreateSwapchain(VkDevice device, const VkSwapchainCreateInfoKHR* info,
        const VkAllocationCallbacks* allocator, VkSwapchainKHR* output)
    {
        std::lock_guard lock(stateLock);
        auto create = FromDevice<PFN_vkCreateSwapchainKHR>(device, "vkCreateSwapchainKHR");
        VkSwapchainCreateInfoKHR real = *info;
        const bool sameSurface = proxy.context && proxy.device == device && proxy.surface == info->surface;
        const bool isMain = !primarySurface || primarySurface == info->surface;
        VkSwapchainKHR conventional{};
        if (mode != Mode::Off && isMain && !disableProxy && !allocator && SupportsSwapchain(device, *info))
        {
            // In-place resize retains acquire and present counters and the image count. Replace the proxy after an
            // abandoned acquire or a layout change so Unity and AMD agree on which images belong to the new chain.
            const bool replaceProxy = sameSurface && (HasAcquiredImage() || info->imageFormat != proxy.format
                || info->imageColorSpace != proxy.colorSpace || info->minImageCount != proxy.imageCount);
            if (replaceProxy)
            {
                Trace("proxy_recreate_abandoned_acquire", proxyIdentity, 0, proxy.acquisition);
                DestroyProxy();
                real.oldSwapchain = VK_NULL_HANDLE;
            }

            bool ready = false;
            if (sameSurface && !replaceProxy)
                ready = RecreateProxy(*info);
            else if (!proxy.context)
            {
                if (IsProxyIdentity(real.oldSwapchain))
                    real.oldSwapchain = VK_NULL_HANDLE;
                const auto attempt = CreateProxy(device, real);
                if (attempt.failure != VK_SUCCESS)
                    return attempt.failure;
                ready = attempt.ready;
                conventional = attempt.conventional;
            }
            if (ready)
            {
                *output = proxyIdentity;
                primary = *output;
                primarySurface = info->surface;
                Trace("swapchain_proxy", primary, 0, info->presentMode, info->imageFormat);
                Log(mode == Mode::On ? "[FrameGeneration] AMD Vulkan swapchain active (generation awaits valid flight frames)"
                    : "[FrameGeneration] AMD Vulkan swapchain active (proxy-only mode)");
                return VK_SUCCESS;
            }
        }

        if (sameSurface)
            DestroyProxy();

        if (IsProxyIdentity(real.oldSwapchain))
            real.oldSwapchain = VK_NULL_HANDLE;

        VkResult result = VK_SUCCESS;
        if (conventional)
            *output = conventional;
        else
            result = create(device, &real, allocator, output);
        if (isMain && result == VK_SUCCESS)
        {
            primary = *output;
            primarySurface = info->surface;
            Trace("swapchain_real", primary, 0, info->presentMode, info->imageFormat);
            if (mode != Mode::Off)
            {
                if (device == fgDevice)
                    availability = Availability::PresentationUnavailable;
                Log("[FrameGeneration] using conventional Vulkan presentation for this swapchain", true);
            }
        }
        return result;
    }

    VKAPI_ATTR void VKAPI_CALL DestroySwapchain(VkDevice device, VkSwapchainKHR handle,
        const VkAllocationCallbacks* allocator)
    {
        std::lock_guard lock(stateLock);
        if (IsProxyIdentity(handle))
        {
            if (handle == proxyIdentity)
                DestroyProxy();
            ForgetIdentity(handle);
        }
        else
            FromDevice<PFN_vkDestroySwapchainKHR>(device, "vkDestroySwapchainKHR")(device, handle, allocator);

        if (primary == handle)
        {
            primary = VK_NULL_HANDLE;
            primarySurface = VK_NULL_HANDLE;
        }
    }

    VKAPI_ATTR VkResult VKAPI_CALL GetSwapchainImages(VkDevice device, VkSwapchainKHR handle,
        uint32_t* count, VkImage* images)
    {
        std::lock_guard lock(stateLock);
        if (handle == proxyIdentity && proxy.context)
            return proxy.functions.pOutGetSwapchainImagesKHR(device, proxy.handle, count, images);
        if (IsProxyIdentity(handle))
            return VK_ERROR_OUT_OF_DATE_KHR;
        return FromDevice<PFN_vkGetSwapchainImagesKHR>(device, "vkGetSwapchainImagesKHR")(device, handle, count, images);
    }

    bool HasAcquiredImage()
    {
        for (const uint64_t acquisition : proxy.acquired)
        {
            if (acquisition)
                return true;
        }
        return false;
    }

    VkResult AcquireProxy(VkDevice device, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* image)
    {
        if (proxy.retired)
            return VK_ERROR_OUT_OF_DATE_KHR;

        const auto result = proxy.functions.pOutAcquireNextImageKHR(device, proxy.handle, timeout, semaphore, fence, image);
        if ((result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) && *image < proxy.acquired.size())
        {
            // The AA event does not expose a backbuffer index. An overlap is legal Vulkan, but this consumer
            // cannot prove which acquired image a capture belongs to. Present the whole overlap as real frames.
            if (HasAcquiredImage())
            {
                proxy.captureBlocked = true;
                proxy.pending = {};
                Trace("capture_acquire_overlap", proxyIdentity, 0, *image);
            }
            const uint64_t acquisition = ++proxy.acquisition;
            proxy.acquired[*image] = acquisition;
            if (!proxy.captureBlocked && proxy.pending.id && !proxy.pending.acquisition)
            {
                proxy.pending.acquisition = acquisition;
                proxy.pending.imageIndex = *image;
            }
            Trace("acquire_proxy", proxyIdentity, 0, *image, result);
        }
        return result;
    }

    VKAPI_ATTR VkResult VKAPI_CALL AcquireNextImage(VkDevice device, VkSwapchainKHR handle, uint64_t timeout,
        VkSemaphore semaphore, VkFence fence, uint32_t* image)
    {
        std::lock_guard lock(stateLock);
        if (handle == proxyIdentity && proxy.context)
            return AcquireProxy(device, timeout, semaphore, fence, image);
        if (IsProxyIdentity(handle))
            return VK_ERROR_OUT_OF_DATE_KHR;
        return FromDevice<PFN_vkAcquireNextImageKHR>(device, "vkAcquireNextImageKHR")(
            device, handle, timeout, semaphore, fence, image);
    }

    VKAPI_ATTR VkResult VKAPI_CALL AcquireNextImage2(VkDevice device, const VkAcquireNextImageInfoKHR* info, uint32_t* image)
    {
        std::lock_guard lock(stateLock);
        if (info->swapchain == proxyIdentity && proxy.context)
        {
            if (info->pNext || info->deviceMask != 1)
            {
                disableProxy = true;
                proxy.retired = true;
                return VK_ERROR_OUT_OF_DATE_KHR;
            }
            return AcquireProxy(device, info->timeout, info->semaphore, info->fence, image);
        }
        if (IsProxyIdentity(info->swapchain))
            return VK_ERROR_OUT_OF_DATE_KHR;
        return FromDevice<PFN_vkAcquireNextImage2KHR>(device, "vkAcquireNextImage2KHR")(device, info, image);
    }

    bool CreateCapture(CaptureImage& capture)
    {
        const VkDevice device = proxy.device;
        VkImageCreateInfo image{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = proxy.hudlessFormat;
        image.extent = { proxy.extent.width, proxy.extent.height, 1 };
        image.mipLevels = 1;
        image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (FromDevice<PFN_vkCreateImage>(device, "vkCreateImage")(device, &image, nullptr, &capture.image) != VK_SUCCESS)
            return false;

        VkPhysicalDeviceMemoryProperties memories{};
        FromInstance<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties")(physicalDevice, &memories);
        VkMemoryRequirements requirements{};
        FromDevice<PFN_vkGetImageMemoryRequirements>(device, "vkGetImageMemoryRequirements")(device, capture.image, &requirements);
        for (uint32_t i = 0; i < memories.memoryTypeCount; ++i)
        {
            if (!(requirements.memoryTypeBits & (1u << i))
                || !(memories.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
                continue;

            const VkMemoryAllocateInfo memory{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, requirements.size, i };
            if (FromDevice<PFN_vkAllocateMemory>(device, "vkAllocateMemory")(device, &memory, nullptr, &capture.memory) != VK_SUCCESS)
                return false;
            return FromDevice<PFN_vkBindImageMemory>(device, "vkBindImageMemory")(device, capture.image, capture.memory, 0)
                == VK_SUCCESS;
        }
        return false;
    }

    bool GetInputImage(void* texture, VkFormat format, VkImageLayout layout, VkPipelineStageFlags stage,
        VkAccessFlags access, VkImageUsageFlags usage, VkExtent2D extent, UnityVulkanImage& image)
    {
        return unityVulkan->AccessTexture(texture, UnityVulkanWholeImage, layout, stage, access,
            kUnityVulkanResourceAccess_PipelineBarrier, &image)
            && image.image && image.format == format && image.samples == VK_SAMPLE_COUNT_1_BIT
            && image.extent.width == extent.width && image.extent.height == extent.height
            && (image.usage & usage) == usage;
    }

    FfxApiResource ShaderResource(VkImage image, VkFormat format, VkExtent3D size, VkImageUsageFlags usage)
    {
        VkImageCreateInfo desc{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        desc.imageType = VK_IMAGE_TYPE_2D;
        desc.format = format;
        desc.extent = size;
        desc.mipLevels = 1;
        desc.arrayLayers = 1;
        desc.samples = VK_SAMPLE_COUNT_1_BIT;
        desc.usage = usage;
        return ffxApiGetResourceVK(image, ffxApiGetImageResourceDescriptionVK(image, desc, FFX_API_RESOURCE_USAGE_READ_ONLY),
            FFX_API_RESOURCE_STATE_COMPUTE_READ);
    }

    FfxApiResource CopyHudless(VkCommandBuffer commands, const UnityVulkanImage& source, CaptureImage& capture)
    {
        auto barrier = FromDevice<PFN_vkCmdPipelineBarrier>(proxy.device, "vkCmdPipelineBarrier");
        auto copy = FromDevice<PFN_vkCmdCopyImage>(proxy.device, "vkCmdCopyImage");
        VkImageMemoryBarrier transition{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        transition.srcAccessMask = capture.ready ? VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT : 0;
        transition.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        transition.oldLayout = capture.ready ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        transition.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        transition.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        transition.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        transition.image = capture.image;
        transition.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        const auto previousStage = capture.ready
            ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        barrier(commands, previousStage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &transition);

        const VkImageSubresourceLayers layer{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        const VkImageCopy region{ layer, {}, layer, {}, source.extent };
        copy(commands, source.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, capture.image,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        transition.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        transition.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        transition.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        transition.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &transition);
        capture.ready = true;
        return ShaderResource(capture.image, proxy.hudlessFormat, source.extent,
            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    }

    void Prepare(const FrameData& frame)
    {
        std::lock_guard lock(stateLock);
        const VkExtent2D renderExtent{ static_cast<uint32_t>(frame.renderWidth), static_cast<uint32_t>(frame.renderHeight) };
        if (!canCapture || !proxy.effect || proxy.retired || proxy.failed || frame.id <= proxy.lastPrepared
            || proxy.captureBlocked || !graphicsReady || unityVulkan->Instance().graphicsQueue != gameQueue
            || renderExtent.width > proxy.extent.width || renderExtent.height > proxy.extent.height)
            return;

        // FSR 3.1.6's synchronous effect uses the most recently prepared dilated inputs. In a pipelined frame
        // discard the later interpolation opportunity until the pending frame's generation has been recorded.
        if (proxy.pending.id)
        {
            Trace("prepare_previous_pending", proxyIdentity, frame.id, proxy.pending.id);
            return;
        }

        uint32_t imageIndex = static_cast<uint32_t>(proxy.acquired.size());
        uint64_t acquisition = 0;
        for (uint32_t i = 0; i < proxy.acquired.size(); ++i)
        {
            if (proxy.acquired[i] && (!acquisition || proxy.acquired[i] < acquisition))
            {
                imageIndex = i;
                acquisition = proxy.acquired[i];
            }
        }

        UnityVulkanImage color{};
        UnityVulkanImage depth{};
        UnityVulkanImage motion{};
        constexpr auto shaderLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        constexpr auto shaderStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        constexpr auto shaderRead = VK_ACCESS_SHADER_READ_BIT;
        constexpr auto sampled = VK_IMAGE_USAGE_SAMPLED_BIT;
        if (!GetInputImage(frame.color, proxy.hudlessFormat, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_USAGE_TRANSFER_SRC_BIT, proxy.extent, color)
            || !GetInputImage(frame.depth, VK_FORMAT_R32_SFLOAT, shaderLayout, shaderStage, shaderRead, sampled,
                renderExtent, depth)
            || !GetInputImage(frame.motion, VK_FORMAT_R16G16_SFLOAT, shaderLayout, shaderStage, shaderRead, sampled,
                renderExtent, motion))
        {
            Trace("prepare_inputs_unavailable", proxyIdentity, frame.id, acquisition);
            return;
        }

        UnityVulkanRecordingState recording{};
        if (!unityVulkan->CommandRecordingState(&recording, kUnityVulkanGraphicsQueueAccess_DontCare) || !recording.commandBuffer)
            return;

        CaptureImage& capture = proxy.captures[frame.id % proxy.captures.size()];
        if (!capture.ready && !CreateCapture(capture))
        {
            Log("[FrameGeneration] could not allocate a private Vulkan HUDless image", true);
            proxy.failed = true;
            availability = Availability::RuntimeFailure;
            canCapture = false;
            return;
        }

        // Copy on Unity's graphics queue. The analytical callback also submits on that queue. Its read is ordered
        // before any later copy into this slot, while the AMD presenter consumes only AMD's output and backbuffer.
        const FfxApiResource hudless = CopyHudless(recording.commandBuffer, color, capture);
        const double delta = 1000.0 * (frame.qpc - proxy.lastQpc) / qpcFrequency;
        const bool reset = frame.reset || !proxy.lastPrepared || proxy.lastPrepared + 1 != frame.id
            || delta <= 0.0 || delta > 100.0;
        auto prepare = PrepareFrame(frame, recording.commandBuffer, delta, reset);
        prepare.depth = ShaderResource(depth.image, depth.format, depth.extent, depth.usage);
        prepare.motionVectors = ShaderResource(motion.image, motion.format, motion.extent, motion.usage);
        const auto result = api.dispatch(&proxy.effect, &prepare.header);
        Trace(reset ? "prepare_reset" : "prepare", proxyIdentity, frame.id, acquisition, result);
        if (result != FFX_API_RETURN_OK)
        {
            Log("[FrameGeneration] AMD PrepareV2 failed; the proxy will present real frames", true);
            proxy.failed = true;
            availability = Availability::RuntimeFailure;
            canCapture = false;
            return;
        }

        proxy.lastPrepared = frame.id;
        proxy.lastQpc = frame.qpc;
        proxy.pending = { frame.id, acquisition, imageIndex, hudless, reset };
        if (!acquisition)
            Trace("prepare_waiting_for_acquire", proxyIdentity, frame.id);
    }

    bool CanCapture()
    {
        return renderer == kUnityGfxRendererD3D12 ? d3d12::CanCapture() : canCapture.load();
    }

    void UNITY_INTERFACE_API OnPrepare(int eventId, void* data)
    {
        if (eventId != PrepareEvent || !CanCapture())
            return;

        const uint64_t id = reinterpret_cast<uintptr_t>(data);
        FrameData frame{};
        {
            std::lock_guard lock(frameLock);
            frame = frames[id % frames.size()];
        }
        if (frame.id != id)
            return;
        if (renderer == kUnityGfxRendererD3D12)
            d3d12::Prepare(frame);
        else
            Prepare(frame);
    }
    ffxReturnCode_t Generate(ffxDispatchDescFrameGeneration* desc, void*)
    {
        if (!proxy.presenting.id || desc->frameID != proxy.presenting.id || proxy.failed)
        {
            desc->numGeneratedFrames = 0;
            return FFX_API_RETURN_OK;
        }

        const bool reset = proxy.presenting.reset || desc->reset;
        desc->reset = reset;
        const auto result = api.dispatch(&proxy.effect, &desc->header);
        if (result != FFX_API_RETURN_OK)
            desc->numGeneratedFrames = 0;

        // AMD clears its reset latch only after it accepts an output. Mark this submission separately because its
        // output can repeat the current frame while optical flow reinitializes.
        Trace(result != FFX_API_RETURN_OK ? "generation_failed" : reset ? "generation_reset" : "generation_recorded",
            proxyIdentity, desc->frameID, desc->numGeneratedFrames, result);
        if (result != FFX_API_RETURN_OK)
        {
            Log("[FrameGeneration] analytical interpolation failed; the proxy will present real frames", true);
            proxy.failed = true;
            availability = Availability::RuntimeFailure;
            canCapture = false;
        }
        else if (!reset && desc->numGeneratedFrames && !proxy.hasGenerated)
        {
            proxy.hasGenerated = true;
            Log("[FrameGeneration] analytical Vulkan interpolation active on a flight frame");
        }
        // On this path AMD retains responsibility for presenting the real frame.
        return FFX_API_RETURN_OK;
    }

    bool ConfigureGeneration(const PreparedFrame& frame)
    {
        ffxConfigureDescFrameGeneration config{};
        config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        config.swapChain = proxy.handle;
        config.frameGenerationEnabled = true;
        config.frameGenerationCallback = &Generate;
        config.HUDLessColor = frame.color;
        config.generationRect = { 0, 0, static_cast<int32_t>(proxy.extent.width), static_cast<int32_t>(proxy.extent.height) };
        config.frameID = frame.id;
        const auto result = api.configure(&proxy.effect, &config.header);
        if (result != FFX_API_RETURN_OK)
        {
            Trace("generation_configure_failed", proxyIdentity, frame.id, 0, result);
            Log("[FrameGeneration] AMD frame generation configuration failed; the proxy will present real frames", true);
            proxy.failed = true;
            availability = Availability::RuntimeFailure;
            canCapture = false;
            return false;
        }

        proxy.enabled = true;
        return true;
    }

    enum class PresentRetirement
    {
        Inactive = 1,
        MultipleSwapchains,
        StaleSwapchain,
        ExtensionChain,
        DifferentQueueWithoutWait,
        ImageNotAcquired
    };

    VkResult RetirePresent(VkQueue queue, const VkPresentInfoKHR* info, PresentRetirement reason)
    {
        DisableGeneration();
        availability = Availability::RuntimeFailure;
        canCapture = false;
        disableProxy = true;
        proxy.retired = true;
        const uint32_t image = info->swapchainCount ? info->pImageIndices[0] : UINT32_MAX;
        Trace("proxy_present_unsupported", proxyIdentity, image, info->swapchainCount, static_cast<int64_t>(reason));
        Trace("proxy_present_unsupported_queue", proxyIdentity, 0, reinterpret_cast<uintptr_t>(queue),
            info->waitSemaphoreCount);
        for (auto* entry = static_cast<const VkBaseInStructure*>(info->pNext); entry; entry = entry->pNext)
            Trace("proxy_present_unsupported_pnext", proxyIdentity, image, entry->sType);

        char message[240];
        std::snprintf(message, sizeof(message),
            "[FrameGeneration] Vulkan proxy present rejected (reason %d, image %u, pNext %d, game queue %d, waits %u); requesting a conventional swapchain",
            static_cast<int>(reason), image,
            info->pNext ? static_cast<int>(static_cast<const VkBaseInStructure*>(info->pNext)->sType) : 0,
            queue == gameQueue, info->waitSemaphoreCount);
        Log(message, true);

        if (info->waitSemaphoreCount)
        {
            // Consume Unity's binary render-finished semaphores before it recreates the swapchain.
            std::vector<VkPipelineStageFlags> stages(info->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
            VkSubmitInfo wait{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
            wait.waitSemaphoreCount = info->waitSemaphoreCount;
            wait.pWaitSemaphores = info->pWaitSemaphores;
            wait.pWaitDstStageMask = stages.data();
            const auto result = Submit(queue, 1, &wait, VK_NULL_HANDLE);
            if (result != VK_SUCCESS)
                return result;
        }
        const auto* completion = FindChain<VkSwapchainPresentFenceInfoKHR>(info->pNext,
            VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_KHR);
        if (completion)
        {
            for (uint32_t i = 0; i < completion->swapchainCount; ++i)
            {
                if (!completion->pFences[i])
                    continue;
                const auto result = Submit(queue, 0, nullptr, completion->pFences[i]);
                if (result != VK_SUCCESS)
                    return result;
            }
        }

        if (info->pResults)
        {
            for (uint32_t i = 0; i < info->swapchainCount; ++i)
                info->pResults[i] = VK_ERROR_OUT_OF_DATE_KHR;
        }
        return VK_ERROR_OUT_OF_DATE_KHR;
    }

    VKAPI_ATTR VkResult VKAPI_CALL QueuePresent(VkQueue queue, const VkPresentInfoKHR* info)
    {
        std::lock_guard lock(stateLock);
        bool hasProxy = false;
        bool hasPrimary = false;
        for (uint32_t i = 0; i < info->swapchainCount; ++i)
        {
            hasProxy |= IsProxyIdentity(info->pSwapchains[i]);
            hasPrimary |= info->pSwapchains[i] == primary;
        }
        if (!hasProxy)
        {
            static const auto present = FromInstance<PFN_vkQueuePresentKHR>("vkQueuePresentKHR");
            VkResult result;
            if (queue == gameQueue)
            {
                std::lock_guard queueLock(gameQueueLock);
                result = present(queue, info);
            }
            else
                result = present(queue, info);
            if (hasPrimary)
                Trace("present_real", primary, 0, ++realPresentSequence, result);
            return result;
        }
        if (!proxy.context || proxy.retired)
            return RetirePresent(queue, info, PresentRetirement::Inactive);
        if (info->swapchainCount != 1)
            return RetirePresent(queue, info, PresentRetirement::MultipleSwapchains);
        if (info->pSwapchains[0] != proxyIdentity)
            return RetirePresent(queue, info, PresentRetirement::StaleSwapchain);
        if (info->pNext)
            return RetirePresent(queue, info, PresentRetirement::ExtensionChain);
        if (queue != gameQueue && !info->waitSemaphoreCount)
            return RetirePresent(queue, info, PresentRetirement::DifferentQueueWithoutWait);

        const uint32_t image = info->pImageIndices[0];
        if (image >= proxy.acquired.size() || !proxy.acquired[image])
            return RetirePresent(queue, info, PresentRetirement::ImageNotAcquired);

        proxy.presenting = {};
        const bool matched = proxy.pending.id && proxy.pending.imageIndex == image
            && proxy.pending.acquisition == proxy.acquired[image];
        if (canCapture && matched && ConfigureGeneration(proxy.pending))
        {
            proxy.presenting = proxy.pending;
            proxy.presenting.reset |= !proxy.lastPresented || proxy.lastPresented + 1 != proxy.pending.id;
        }
        else
            DisableGeneration();

        if (matched)
            proxy.pending = {};
        proxy.acquired[image] = 0;
        if (!HasAcquiredImage())
            proxy.captureBlocked = false;
        VkPresentInfoKHR forwarded = *info;
        forwarded.pSwapchains = &proxy.handle;
        const auto result = proxy.functions.pOutQueuePresentKHR(queue, &forwarded);
        const uint64_t count = proxy.functions.pOutGetLastPresentCountFFXAPI
            ? proxy.functions.pOutGetLastPresentCountFFXAPI(proxy.handle) : 0;
        Trace("present_proxy", proxyIdentity, proxy.presenting.id, count, result);
        if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR)
            proxy.lastPresented = proxy.presenting.id;
        else
        {
            proxy.lastPresented = 0;
            DisableGeneration();
        }
        proxy.presenting = {};
        return result;
    }

    VKAPI_ATTR void VKAPI_CALL SetHdrMetadata(VkDevice device, uint32_t count,
        const VkSwapchainKHR* handles, const VkHdrMetadataEXT* metadata)
    {
        std::lock_guard lock(stateLock);
        for (uint32_t i = 0; i < count; ++i)
        {
            if (handles[i] == proxyIdentity && proxy.context)
            {
                if (proxy.functions.pOutSetHdrMetadataEXT)
                    proxy.functions.pOutSetHdrMetadataEXT(device, 1, &proxy.handle, &metadata[i]);
            }
            else if (!IsProxyIdentity(handles[i]))
                FromDevice<PFN_vkSetHdrMetadataEXT>(device, "vkSetHdrMetadataEXT")(device, 1, &handles[i], &metadata[i]);
        }
    }

    VKAPI_ATTR VkResult VKAPI_CALL SetDebugName(VkDevice device, const VkDebugUtilsObjectNameInfoEXT* info)
    {
        std::lock_guard lock(stateLock);
        if (info->objectType == VK_OBJECT_TYPE_SWAPCHAIN_KHR
            && IsProxyIdentity(reinterpret_cast<VkSwapchainKHR>(info->objectHandle)))
            return VK_SUCCESS;
        return FromDevice<PFN_vkSetDebugUtilsObjectNameEXT>(device, "vkSetDebugUtilsObjectNameEXT")(device, info);
    }


    VkResult UnsupportedSwapchainOperation()
    {
        disableProxy = true;
        proxy.retired = true;
        canCapture = false;
        return VK_ERROR_OUT_OF_DATE_KHR;
    }

    VKAPI_ATTR VkResult VKAPI_CALL SwapchainStatus(VkDevice device, VkSwapchainKHR handle)
    {
        std::lock_guard lock(stateLock);
        if (IsProxyIdentity(handle))
            return handle == proxyIdentity && !proxy.retired ? VK_SUCCESS : VK_ERROR_OUT_OF_DATE_KHR;
        return FromDevice<PFN_vkGetSwapchainStatusKHR>(device, "vkGetSwapchainStatusKHR")(device, handle);
    }

    template <bool acquire>
    VKAPI_ATTR VkResult VKAPI_CALL FullScreen(VkDevice device, VkSwapchainKHR handle)
    {
        std::lock_guard lock(stateLock);
        if (!IsProxyIdentity(handle))
            return FromDevice<PFN_vkAcquireFullScreenExclusiveModeEXT>(device, acquire
                ? "vkAcquireFullScreenExclusiveModeEXT" : "vkReleaseFullScreenExclusiveModeEXT")(device, handle);
        if (!acquire)
            return VK_SUCCESS;
        UnsupportedSwapchainOperation();
        return VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT;
    }

    template <bool khr>
    VKAPI_ATTR VkResult VKAPI_CALL ReleaseImages(VkDevice device, const VkReleaseSwapchainImagesInfoKHR* info)
    {
        std::lock_guard lock(stateLock);
        if (IsProxyIdentity(info->swapchain))
            return UnsupportedSwapchainOperation();
        return FromDevice<PFN_vkReleaseSwapchainImagesKHR>(device, khr
            ? "vkReleaseSwapchainImagesKHR" : "vkReleaseSwapchainImagesEXT")(device, info);
    }

#define RETOOLED_GUARD_SWAPCHAIN(name, parameters, arguments) \
    VKAPI_ATTR VkResult VKAPI_CALL name parameters \
    { \
        std::lock_guard lock(stateLock); \
        if (IsProxyIdentity(handle)) \
            return UnsupportedSwapchainOperation(); \
        return FromDevice<PFN_vk##name>(device, "vk" #name) arguments; \
    }

    RETOOLED_GUARD_SWAPCHAIN(WaitForPresentKHR, (VkDevice device, VkSwapchainKHR handle, uint64_t id, uint64_t timeout),
        (device, handle, id, timeout))
    RETOOLED_GUARD_SWAPCHAIN(WaitForPresent2KHR, (VkDevice device, VkSwapchainKHR handle, const VkPresentWait2InfoKHR* info),
        (device, handle, info))
    RETOOLED_GUARD_SWAPCHAIN(GetSwapchainCounterEXT,
        (VkDevice device, VkSwapchainKHR handle, VkSurfaceCounterFlagBitsEXT counter, uint64_t* value),
        (device, handle, counter, value))
    RETOOLED_GUARD_SWAPCHAIN(GetRefreshCycleDurationGOOGLE,
        (VkDevice device, VkSwapchainKHR handle, VkRefreshCycleDurationGOOGLE* duration), (device, handle, duration))
    RETOOLED_GUARD_SWAPCHAIN(GetPastPresentationTimingGOOGLE,
        (VkDevice device, VkSwapchainKHR handle, uint32_t* count, VkPastPresentationTimingGOOGLE* timing),
        (device, handle, count, timing))
    RETOOLED_GUARD_SWAPCHAIN(SetLatencySleepModeNV,
        (VkDevice device, VkSwapchainKHR handle, const VkLatencySleepModeInfoNV* info), (device, handle, info))
    RETOOLED_GUARD_SWAPCHAIN(LatencySleepNV,
        (VkDevice device, VkSwapchainKHR handle, const VkLatencySleepInfoNV* info), (device, handle, info))
#undef RETOOLED_GUARD_SWAPCHAIN

    VKAPI_ATTR void VKAPI_CALL SetLatencyMarkerNV(VkDevice device, VkSwapchainKHR handle, const VkSetLatencyMarkerInfoNV* info)
    {
        std::lock_guard lock(stateLock);
        if (!IsProxyIdentity(handle))
            FromDevice<PFN_vkSetLatencyMarkerNV>(device, "vkSetLatencyMarkerNV")(device, handle, info);
    }

    VKAPI_ATTR void VKAPI_CALL GetLatencyTimingsNV(VkDevice device, VkSwapchainKHR handle, VkGetLatencyMarkerInfoNV* info)
    {
        std::lock_guard lock(stateLock);
        if (!IsProxyIdentity(handle))
            FromDevice<PFN_vkGetLatencyTimingsNV>(device, "vkGetLatencyTimingsNV")(device, handle, info);
        else
            info->timingCount = 0;
    }

    VKAPI_ATTR void VKAPI_CALL SetLocalDimmingAMD(VkDevice device, VkSwapchainKHR handle, VkBool32 enable)
    {
        std::lock_guard lock(stateLock);
        if (!IsProxyIdentity(handle))
            FromDevice<PFN_vkSetLocalDimmingAMD>(device, "vkSetLocalDimmingAMD")(device, handle, enable);
    }

    // vkDeviceWaitIdle uses every queue, including the ones AMD's presenter threads own. Let AMD finish its queued
    // presents first, then hold the game queue's lock so AMD can't submit while the device waits.
    VKAPI_ATTR VkResult VKAPI_CALL DeviceWaitIdle(VkDevice device)
    {
        static const auto wait = FromInstance<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle");
        if (device != fgDevice)
            return wait(device);

        std::lock_guard state(stateLock);
        if (proxy.context)
        {
            const ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK presents{
                { FFX_API_DISPATCH_DESC_TYPE_FGSWAPCHAIN_WAIT_FOR_PRESENTS_VK }
            };
            api.dispatch(&proxy.context, &presents.header);
        }
        std::lock_guard queue(gameQueueLock);
        return wait(device);
    }

    VKAPI_ATTR void VKAPI_CALL DestroyDevice(VkDevice device, const VkAllocationCallbacks* allocator)
    {
        std::lock_guard lock(stateLock);
        if (device == fgDevice)
        {
            DestroyProxy();
            for (auto* identity : identities)
                delete identity;
            identities.clear();
            fgDevice = VK_NULL_HANDLE;
            physicalDevice = VK_NULL_HANDLE;
            graphicsFamily = VK_QUEUE_FAMILY_IGNORED;
            gameQueue = VK_NULL_HANDLE;
            primary = VK_NULL_HANDLE;
            primarySurface = VK_NULL_HANDLE;
            disableProxy = false;
        }
        FromDevice<PFN_vkDestroyDevice>(device, "vkDestroyDevice")(device, allocator);
    }

    PFN_vkVoidFunction HookDeviceFunction(const char* name, PFN_vkVoidFunction next)
    {
        if (!next)
            return nullptr;

#define RETOOLED_HOOK(vkName, hook) \
        if (std::strcmp(name, #vkName) == 0) \
            return reinterpret_cast<PFN_vkVoidFunction>(&hook)

        RETOOLED_HOOK(vkCreateSwapchainKHR, CreateSwapchain);
        RETOOLED_HOOK(vkDestroySwapchainKHR, DestroySwapchain);
        RETOOLED_HOOK(vkQueuePresentKHR, QueuePresent);
        if (mode != Mode::Off && api.create)
        {
            RETOOLED_HOOK(vkDestroyDevice, DestroyDevice);
            RETOOLED_HOOK(vkGetSwapchainImagesKHR, GetSwapchainImages);
            RETOOLED_HOOK(vkAcquireNextImageKHR, AcquireNextImage);
            RETOOLED_HOOK(vkAcquireNextImage2KHR, AcquireNextImage2);
            RETOOLED_HOOK(vkSetHdrMetadataEXT, SetHdrMetadata);
            RETOOLED_HOOK(vkSetDebugUtilsObjectNameEXT, SetDebugName);
            RETOOLED_HOOK(vkGetSwapchainStatusKHR, SwapchainStatus);
            RETOOLED_HOOK(vkAcquireFullScreenExclusiveModeEXT, FullScreen<true>);
            RETOOLED_HOOK(vkReleaseFullScreenExclusiveModeEXT, FullScreen<false>);
            RETOOLED_HOOK(vkReleaseSwapchainImagesKHR, ReleaseImages<true>);
            RETOOLED_HOOK(vkReleaseSwapchainImagesEXT, ReleaseImages<false>);
            RETOOLED_HOOK(vkWaitForPresentKHR, WaitForPresentKHR);
            RETOOLED_HOOK(vkWaitForPresent2KHR, WaitForPresent2KHR);
            RETOOLED_HOOK(vkGetSwapchainCounterEXT, GetSwapchainCounterEXT);
            RETOOLED_HOOK(vkGetRefreshCycleDurationGOOGLE, GetRefreshCycleDurationGOOGLE);
            RETOOLED_HOOK(vkGetPastPresentationTimingGOOGLE, GetPastPresentationTimingGOOGLE);
            RETOOLED_HOOK(vkSetLatencySleepModeNV, SetLatencySleepModeNV);
            RETOOLED_HOOK(vkLatencySleepNV, LatencySleepNV);
            RETOOLED_HOOK(vkSetLatencyMarkerNV, SetLatencyMarkerNV);
            RETOOLED_HOOK(vkGetLatencyTimingsNV, GetLatencyTimingsNV);
            RETOOLED_HOOK(vkSetLocalDimmingAMD, SetLocalDimmingAMD);
            RETOOLED_HOOK(vkQueueSubmit, Submit);
            RETOOLED_HOOK(vkQueueSubmit2, Submit2<false>);
            RETOOLED_HOOK(vkQueueSubmit2KHR, Submit2<true>);
            RETOOLED_HOOK(vkQueueBindSparse, QueueBindSparse);
            RETOOLED_HOOK(vkQueueWaitIdle, QueueWaitIdle);
            RETOOLED_HOOK(vkDeviceWaitIdle, DeviceWaitIdle);
        }
#undef RETOOLED_HOOK
        return next;
    }

    VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL DeviceProc(VkDevice device, const char* name)
    {
        return HookDeviceFunction(name, nextDeviceProc(device, name));
    }

    VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL InstanceProc(VkInstance candidate, const char* name)
    {
        auto next = nextInstanceProc(candidate, name);
        if (next && std::strcmp(name, "vkCreateInstance") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&CreateInstance);
        if (next && std::strcmp(name, "vkGetDeviceProcAddr") == 0)
        {
            nextDeviceProc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(next);
            return reinterpret_cast<PFN_vkVoidFunction>(&DeviceProc);
        }
        if (next && presentCompatibilityProfile && std::strcmp(name, "vkEnumerateDeviceExtensionProperties") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&EnumerateDeviceExtensions);
        if (next && std::strcmp(name, "vkCreateDevice") == 0 && mode != Mode::Off && api.create)
            return reinterpret_cast<PFN_vkVoidFunction>(&CreateDevice);
        return HookDeviceFunction(name, next);
    }

    PFN_vkGetInstanceProcAddr UNITY_INTERFACE_API InterceptVulkan(PFN_vkGetInstanceProcAddr next, void*)
    {
        nextInstanceProc = next;
        return &InstanceProc;
    }

    void UNITY_INTERFACE_API GraphicsEvent(UnityGfxDeviceEventType event)
    {
        if (event == kUnityGfxDeviceEventShutdown)
        {
            graphicsReady = false;
            d3d12::Shutdown();
            renderer = kUnityGfxRendererNull;
        }
        if (event != kUnityGfxDeviceEventInitialize)
            return;

        const auto activeRenderer = unityGraphics->GetRenderer();
        renderer = activeRenderer;
        if (activeRenderer == kUnityGfxRendererD3D12)
        {
            d3d12::Initialize();
            return;
        }
        if (activeRenderer != kUnityGfxRendererVulkan || !vulkanIntercept)
            return;

        UnityVulkanPluginEventConfig config{};
        config.renderPassPrecondition = kUnityVulkanRenderPass_EnsureOutside;
        config.graphicsQueueAccess = kUnityVulkanGraphicsQueueAccess_DontCare;
        config.flags = kUnityVulkanEventConfigFlag_EnsurePreviousFrameSubmission
            | kUnityVulkanEventConfigFlag_ModifiesCommandBuffersState;
        unityVulkan->ConfigureEvent(PrepareEvent, &config);
        graphicsReady = true;
    }

    void DxTrace(const char* event, const void* chain, uint64_t frame, uint64_t value, int64_t result)
    {
        Trace(event, reinterpret_cast<VkSwapchainKHR>(const_cast<void*>(chain)), frame, value, result);
    }
}

extern "C" UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API UnityPluginLoad(IUnityInterfaces* interfaces)
{
    unityGraphics = UNITY_GET_INTERFACE(interfaces, IUnityGraphics);
    unityVulkan = UNITY_GET_INTERFACE(interfaces, IUnityGraphicsVulkanV2);
    unityLog = UNITY_GET_INTERFACE(interfaces, IUnityLog);
    ReadOptions();
    if (!presentCompatibilityProfile && !traceFile)
        return;
    if (!unityGraphics)
        return;

    d3d12::Install(interfaces, d3d12Requested, qpcFrequency, &Log, &DxTrace);
    if (!unityVulkan)
    {
        availability = Availability::DeviceUnsupported;
    }
    else
    {
        if (mode != Mode::Off && !api.Load(L"amd_fidelityfx_framegeneration_vk.dll", L"amd_fidelityfx_loader_vk.dll"))
        {
            availability = Availability::ProviderUnavailable;
            Log("[FrameGeneration] could not load the packaged AMD Vulkan provider; using conventional presentation", true);
            mode = Mode::Off;
            presentCompatibilityProfile = false;
        }
        if (presentCompatibilityProfile || traceFile)
        {
            vulkanIntercept = unityVulkan->AddInterceptInitialization(&InterceptVulkan, nullptr, InterceptPriority);
            if (!vulkanIntercept)
            {
                availability = Availability::DeviceUnsupported;
                Log("[FrameGeneration] Unity already initialized Vulkan; using conventional presentation", true);
            }
        }
    }

    unityGraphics->RegisterDeviceEventCallback(&GraphicsEvent);
    deviceCallbackRegistered = true;
    if (d3d12Requested && unityGraphics->GetRenderer() == kUnityGfxRendererD3D12)
        GraphicsEvent(kUnityGfxDeviceEventInitialize);
}

extern "C" UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API UnityPluginUnload()
{
    if (deviceCallbackRegistered)
        unityGraphics->UnregisterDeviceEventCallback(&GraphicsEvent);
    d3d12::Uninstall();
    if (traceFile)
    {
        Trace("shutdown");
        std::lock_guard lock(traceLock);
        std::fclose(traceFile);
        traceFile = nullptr;
    }
    if (api.module && !proxy.context)
        FreeLibrary(api.module);
}

extern "C" UNITY_INTERFACE_EXPORT int FgGetAbiVersion() { return AbiVersion; }
extern "C" UNITY_INTERFACE_EXPORT int FgGetStartupSelection() { return startupSelection; }
extern "C" UNITY_INTERFACE_EXPORT int FgGetAvailability()
{
    if (renderer == kUnityGfxRendererD3D12)
        return static_cast<int>(d3d12::Status());
    return static_cast<int>(canCapture ? Availability::Ready : availability.load());
}
extern "C" UNITY_INTERFACE_EXPORT int FgCanCapture() { return CanCapture(); }
extern "C" UNITY_INTERFACE_EXPORT UnityRenderingEventAndData FgGetPrepareCallback()
{
    return (renderer == kUnityGfxRendererD3D12 ? d3d12Requested : mode == Mode::On) ? &OnPrepare : nullptr;
}

extern "C" UNITY_INTERFACE_EXPORT int FgQueueFrame(int version, int size, const FrameData* frame)
{
    if (version != AbiVersion || size != sizeof(FrameData) || !CanCapture() || !frame || !frame->id || frame->qpc <= 0
        || !std::isfinite(frame->jitterX) || !std::isfinite(frame->jitterY) || !frame->color || !frame->depth
        || !frame->motion || frame->renderWidth <= 0 || frame->renderHeight <= 0
        || !std::isfinite(frame->nearPlane) || frame->nearPlane <= 0.0f
        || !std::isfinite(frame->fovY) || frame->fovY <= 0.0f || frame->fovY >= 3.141593f)
        return 0;

    std::lock_guard lock(frameLock);
    frames[frame->id % frames.size()] = *frame;
    return 1;
}

extern "C" UNITY_INTERFACE_EXPORT void FgTrackRealFrame(uint64_t id, int64_t qpc)
{
    if (traceFile && lastTracedFrame.exchange(id) != id)
        Trace("render_real", VK_NULL_HANDLE, id, 1, 0, qpc);
}
