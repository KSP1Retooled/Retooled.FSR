#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// Unity's graphics headers expect the Direct3D, DXGI and Vulkan types to be declared already.
#if defined(_WIN32)
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi.h>
#endif
#include <vulkan/vulkan.h>

#include "Fsr.h"
#include "IUnityGraphics.h"
#if defined(_WIN32)
#include "IUnityGraphicsD3D11.h"
#include "IUnityGraphicsD3D12.h"
#endif
#include "IUnityGraphicsVulkan.h"
#include "IUnityInterface.h"
#include "IUnityLog.h"
#if defined(_WIN32)
#include "Sidecar.h"
#endif
#include "VulkanSetup.h"

namespace
{
    // Frames that the main thread may prepare before the render thread has evaluated the oldest of them.
    constexpr int FrameSlots = 8;

    enum class Stage : int32_t
    {
        Pending = 0,
        Ready = 1,
        Failed = -1,
    };

    enum Event
    {
        CreateEvent = 0,
        EvaluateEvent = 1,
        DestroyEvent = 2,
        CollectEvent = 3,
        QueryVersionsEvent = 4,
    };

    // Shared with C# as FsrLogLevel.
    enum LogLevel : int32_t
    {
        LogOff = 0,
        LogErrors = 1,
        LogWarnings = 2,
    };

    // Shared with C# as FsrNative.Status, field for field.
    struct Status
    {
        Stage stage = Stage::Pending;
        int32_t createResult = fsr::NotRun;
        int32_t evaluateResult = fsr::NotRun;
        uint32_t evaluations = 0;
        fsr::Info info{};
    };

    struct Context;

    // The data of an evaluate event. The main thread fills a slot each frame and the render thread reads it when it
    // reaches that frame's commands.
    struct FrameSlot
    {
        Context* context;
        fsr::Frame frame;
    };

    // The main thread writes the options and frame slots and reads the status. The render thread does the opposite,
    // and it alone uses the upscaler.
    struct Context
    {
        std::mutex mutex;
        Status status;
        // The FSR versions that the API offers for the device. Set with the status when the context leaves Pending.
        std::vector<std::string> versions;
        fsr::Options options{};
        void* upscaler = nullptr;
        FrameSlot slots[FrameSlots]{};
    };

    // An upscaler whose context was destroyed while the GPU might still have been running its passes.
    struct Retired
    {
        void* upscaler;
        // The value that marks when the GPU has finished the upscaler's last frame. On Direct3D 12 it is a value of
        // Unity's frame fence, and on Direct3D 11 a value of the sidecar's fence. On Vulkan it is Unity's frame number.
        uint64_t fenceValue;
    };

    IUnityInterfaces* interfaces;
    IUnityGraphics* graphics;
    IUnityLog* unityLog;
#if defined(_WIN32)
    IUnityGraphicsD3D12v8* d3d12;
    IUnityGraphicsD3D11* d3d11;
#endif
    IUnityGraphicsVulkanV2* vulkan;
    fsr::VulkanDevice vulkanDevice;
    UnityGfxRenderer renderer = kUnityGfxRendererNull;
    std::atomic<int32_t> logLevel{LogWarnings};

    // Used on the render thread only.
    std::vector<Retired> retired;

#if defined(_WIN32)
    // On Direct3D 11, FSR runs on a separate Direct3D 12 device. It is set up
    // with the first context, so that a game that never uses FSR never creates
    // the device. Used on the render thread only.
    std::unique_ptr<fsr::Sidecar> sidecar;
    bool sidecarTried;
#endif

    // The FSR versions that the API offers for Unity's device. The query that
    // finds them doesn't create an upscaler. Only the render thread writes
    // them, and it writes them once.
    std::mutex deviceVersionsMutex;
    std::vector<std::string> deviceVersions;
    bool deviceVersionsDone;

    // The FSR API may call this from threads that it starts. Unity's log
    // accepts messages from any thread.
    void OnLog(int32_t type, const char* message)
    {
        bool error = type == 0;
        if (unityLog == nullptr || logLevel < (error ? LogErrors : LogWarnings))
            return;

        std::string text = std::string("[FSR] ") + message;
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
            text.pop_back();
        unityLog->Log(error ? kUnityLogTypeError : kUnityLogTypeWarning, text.c_str(), "", 0);
    }

    // Reads Unity's frame numbers on Vulkan: the number of the frame that Unity is recording, and of the last frame
    // that the GPU has finished.
    bool VulkanFrames(uint64_t& current, uint64_t& safe)
    {
        UnityVulkanRecordingState recording{};
        if (!vulkan->CommandRecordingState(&recording, kUnityVulkanGraphicsQueueAccess_DontCare))
            return false;

        current = recording.currentFrameNumber;
        safe = recording.safeFrameNumber;
        return true;
    }

    uint64_t CompletedFence()
    {
#if defined(_WIN32)
        if (d3d12 != nullptr)
            return d3d12->GetFrameFence()->GetCompletedValue();
        if (sidecar != nullptr)
            return sidecar->Completed();
#endif

        uint64_t current = 0;
        uint64_t safe = 0;
        if (vulkan != nullptr && VulkanFrames(current, safe))
            return safe;
        return 0;
    }

    void WaitForVulkanIdle()
    {
        UnityVulkanInstance instance = vulkan->Instance();
        auto getDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(vulkanDevice.getDeviceProcAddr);
        auto waitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(getDeviceProcAddr(instance.device, "vkDeviceWaitIdle"));
        waitIdle(instance.device);
    }

    // Destroys the retired upscalers that the GPU has finished with, or all of them.
    void Collect(bool all)
    {
        if (retired.empty())
            return;

#if defined(_WIN32)
        if (all && sidecar != nullptr)
            sidecar->WaitForIdle();
#endif
        if (all && vulkan != nullptr)
            WaitForVulkanIdle();
        uint64_t completed = CompletedFence();
        std::erase_if(retired, [&](const Retired& entry)
        {
            if (!all && completed < entry.fenceValue)
                return false;
            fsr::Destroy(entry.upscaler);
            return true;
        });
    }

    void SetUpVulkan()
    {
        vulkan = UNITY_GET_INTERFACE(interfaces, IUnityGraphicsVulkanV2);
        if (vulkan == nullptr)
            return;

        UnityVulkanInstance instance = vulkan->Instance();
        vulkanDevice.physicalDevice = instance.physicalDevice;
        vulkanDevice.device = instance.device;
        vulkanDevice.getDeviceProcAddr = reinterpret_cast<void*>(
            instance.getInstanceProcAddr(instance.instance, "vkGetDeviceProcAddr"));

        // FSR runs compute shaders, which can't run inside a render pass. It
        // also binds its pipeline and descriptors, so Unity has to restore the
        // state that it had set.
        UnityVulkanPluginEventConfig config{};
        config.renderPassPrecondition = kUnityVulkanRenderPass_EnsureOutside;
        config.graphicsQueueAccess = kUnityVulkanGraphicsQueueAccess_DontCare;
        config.flags = kUnityVulkanEventConfigFlag_EnsurePreviousFrameSubmission
            | kUnityVulkanEventConfigFlag_ModifiesCommandBuffersState;
        vulkan->ConfigureEvent(EvaluateEvent, &config);
    }

#if defined(_WIN32)
    void SetUpD3D12()
    {
        // Version 8 is the first that lets a plugin ask Unity for a resource state.
        d3d12 = UNITY_GET_INTERFACE(interfaces, IUnityGraphicsD3D12v8);
        if (d3d12 == nullptr)
            return;

        // FSR binds its own descriptor heaps and pipeline, so Unity has to restore its own state afterwards.
        UnityD3D12PluginEventConfig config{};
        config.graphicsQueueAccess = kUnityD3D12GraphicsQueueAccess_DontCare;
        config.flags = kUnityD3D12EventConfigFlag_ModifiesCommandBuffersState;
        config.ensureActiveRenderTextureIsBound = false;
        d3d12->ConfigureEvent(EvaluateEvent, &config);
    }
#endif

    void UNITY_INTERFACE_API OnGraphicsDeviceEvent(UnityGfxDeviceEventType type)
    {
        if (type == kUnityGfxDeviceEventInitialize)
        {
            renderer = graphics->GetRenderer();
#if defined(_WIN32)
            d3d12 = nullptr;
            d3d11 = nullptr;
#endif
            vulkan = nullptr;
            // UNITY_GET_INTERFACE ends in a semicolon, so an else can't follow it.
#if defined(_WIN32)
            if (renderer == kUnityGfxRendererD3D12)
                SetUpD3D12();
            if (renderer == kUnityGfxRendererD3D11)
                d3d11 = UNITY_GET_INTERFACE(interfaces, IUnityGraphicsD3D11);
#endif
            if (renderer == kUnityGfxRendererVulkan)
                SetUpVulkan();
        }
        else if (type == kUnityGfxDeviceEventShutdown)
        {
            // The upscalers hold textures of the device, so they go before it does. The sidecar's shared textures
            // belong to Unity's Direct3D 11 device too.
            Collect(true);
#if defined(_WIN32)
            sidecar.reset();
            sidecarTried = false;
            d3d12 = nullptr;
            d3d11 = nullptr;
#endif
            renderer = kUnityGfxRendererNull;
            vulkan = nullptr;
        }
    }

    // The device that upscalers are created on, or null with the reason in result.
    void* UpscalerDevice(int32_t& result, fsr::GraphicsApi& api)
    {
        api = fsr::GraphicsApi::Direct3D12;
#if defined(_WIN32)
        if (d3d12 != nullptr)
            return d3d12->GetDevice();
#endif

        if (vulkan != nullptr)
        {
            api = fsr::GraphicsApi::Vulkan;
            return &vulkanDevice;
        }

#if defined(_WIN32)
        if (d3d11 == nullptr)
        {
            result = fsr::ErrorUnsupportedGraphicsApi;
            return nullptr;
        }

        if (!sidecarTried)
        {
            sidecarTried = true;
            sidecar = fsr::Sidecar::Create(d3d11->GetDevice());
            if (sidecar == nullptr)
                fsr::LogError("cannot set up a Direct3D 12 device next to Unity's Direct3D 11 device");
        }
        result = fsr::ErrorSidecarFailed;
        return sidecar != nullptr ? sidecar->Device() : nullptr;
#else
        result = fsr::ErrorUnsupportedGraphicsApi;
        return nullptr;
#endif
    }

    void Create(Context& context)
    {
        fsr::Options options;
        {
            std::lock_guard lock(context.mutex);
            options = context.options;
        }

        fsr::SetLog(OnLog);
        int32_t result = fsr::NotRun;
        fsr::Info info{};
        std::vector<std::string> versions;
        fsr::GraphicsApi api;
        if (void* device = UpscalerDevice(result, api))
        {
            result = fsr::Create(device, api, options, &context.upscaler);
            if (result == fsr::Ok)
                info = fsr::Describe(context.upscaler);
            versions = fsr::ListVersions(device, api);
        }

        std::lock_guard lock(context.mutex);
        context.status.createResult = result;
        context.status.info = info;
        context.versions = std::move(versions);
        context.status.stage = result == fsr::Ok ? Stage::Ready : Stage::Failed;
    }

    // Asks Unity to move a texture into the layout that FSR needs, and fills in what FSR has to know about its image.
    bool AccessImage(void* texture, VkImageLayout layout, VkAccessFlags access, fsr::VulkanImage& result)
    {
        UnityVulkanImage image{};
        VkImageSubresource subresource{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
        if (!vulkan->AccessTexture(texture, &subresource, layout, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, access,
                kUnityVulkanResourceAccess_PipelineBarrier, &image))
            return false;

        result = {image.image, static_cast<uint32_t>(image.format), image.extent.width, image.extent.height,
            image.usage};
        return true;
    }

    int32_t EvaluateVulkan(void* upscaler, const fsr::Frame& frame)
    {
        constexpr VkImageLayout read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        constexpr VkAccessFlags readAccess = VK_ACCESS_SHADER_READ_BIT;
        fsr::VulkanImage images[4]{};
        bool accessed = AccessImage(frame.color, read, readAccess, images[0])
            && AccessImage(frame.depth, read, readAccess, images[1])
            && AccessImage(frame.motion, read, readAccess, images[2])
            && AccessImage(frame.output, VK_IMAGE_LAYOUT_GENERAL, readAccess | VK_ACCESS_SHADER_WRITE_BIT, images[3]);
        if (!accessed)
            return fsr::ErrorVulkanAccess;

        // Unity may record barriers into the command buffer while it gives out the textures, so the recording state is
        // read after that.
        UnityVulkanRecordingState recording{};
        if (!vulkan->CommandRecordingState(&recording, kUnityVulkanGraphicsQueueAccess_DontCare))
            return fsr::ErrorVulkanAccess;
        return fsr::Evaluate(upscaler, frame, recording.commandBuffer, images);
    }

    void Evaluate(const FrameSlot& slot)
    {
        Context& context = *slot.context;
        if (context.upscaler == nullptr)
            return;

        fsr::Frame frame;
        {
            std::lock_guard lock(context.mutex);
            frame = slot.frame;
        }

        int32_t result;
#if defined(_WIN32)
        if (sidecar != nullptr)
        {
            result = sidecar->Evaluate(context.upscaler, frame);
        }
        else if (vulkan != nullptr)
        {
            result = EvaluateVulkan(context.upscaler, frame);
        }
        else
        {
            UnityGraphicsD3D12RecordingState recording{};
            if (!d3d12->CommandRecordingState(&recording))
                return;

            // Unity adds the barriers to its command list and tracks the new states. FSR returns the textures in these
            // states.
            const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            d3d12->RequestResourceState(static_cast<ID3D12Resource*>(frame.color), read);
            d3d12->RequestResourceState(static_cast<ID3D12Resource*>(frame.depth), read);
            d3d12->RequestResourceState(static_cast<ID3D12Resource*>(frame.motion), read);
            d3d12->RequestResourceState(
                static_cast<ID3D12Resource*>(frame.output), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            result = fsr::Evaluate(context.upscaler, frame, recording.commandList);
        }
#else
        if (vulkan == nullptr)
            return;
        result = EvaluateVulkan(context.upscaler, frame);
#endif

        std::lock_guard lock(context.mutex);
        context.status.evaluateResult = result;
        context.status.evaluations++;
    }

    // The GPU may still be running this upscaler's passes, and FSR releases its textures as soon as the upscaler is
    // destroyed. So the upscaler waits in the retired list until the GPU has finished those passes. On Direct3D 12 and
    // Vulkan, it waits for the frame that Unity is recording. On Direct3D 11, it waits for the sidecar's last
    // evaluation.
    //
    // Unity can send this event after the device's shutdown event when it quits. The device is gone by then, so the
    // upscaler is left to the end of the process.
    void Destroy(Context* context)
    {
        uint64_t current = 0;
        uint64_t safe = 0;
#if defined(_WIN32)
        if (context->upscaler != nullptr && d3d12 != nullptr)
            retired.push_back({context->upscaler, d3d12->GetNextFrameFenceValue()});
        else if (context->upscaler != nullptr && sidecar != nullptr)
            retired.push_back({context->upscaler, sidecar->Submitted()});
        else
#endif
        if (context->upscaler != nullptr && vulkan != nullptr && VulkanFrames(current, safe))
            retired.push_back({context->upscaler, current});
        delete context;
    }

    // On Direct3D 11, the query needs a Direct3D 12 device. This function
    // creates only that device instead of a whole sidecar, and releases the
    // device when the query is done.
    std::vector<std::string> ListDeviceVersions()
    {
#if defined(_WIN32)
        if (d3d12 != nullptr)
            return fsr::ListVersions(d3d12->GetDevice(), fsr::GraphicsApi::Direct3D12);
#endif
        if (vulkan != nullptr)
            return fsr::ListVersions(&vulkanDevice, fsr::GraphicsApi::Vulkan);
#if defined(_WIN32)
        if (d3d11 == nullptr)
            return {};

        ID3D12Device* device = fsr::Sidecar::CreateDevice(d3d11->GetDevice());
        if (device == nullptr)
            return {};
        std::vector<std::string> versions = fsr::ListVersions(device, fsr::GraphicsApi::Direct3D12);
        device->Release();
        return versions;
#else
        return {};
#endif
    }

    void QueryVersions()
    {
        if (deviceVersionsDone)
            return;

        fsr::SetLog(OnLog);
        std::vector<std::string> versions = ListDeviceVersions();
        std::lock_guard lock(deviceVersionsMutex);
        deviceVersions = std::move(versions);
        deviceVersionsDone = true;
    }

    void UNITY_INTERFACE_API OnRenderEvent(int event, void* data)
    {
        switch (event)
        {
        case CreateEvent:
            Create(*static_cast<Context*>(data));
            break;
        case EvaluateEvent:
            Evaluate(*static_cast<FrameSlot*>(data));
            break;
        case DestroyEvent:
            Destroy(static_cast<Context*>(data));
            break;
        case CollectEvent:
            Collect(false);
            break;
        case QueryVersionsEvent:
            QueryVersions();
            break;
        default:
            break;
        }
    }
}

extern "C"
{
    UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API UnityPluginLoad(IUnityInterfaces* unityInterfaces)
    {
        interfaces = unityInterfaces;
        graphics = UNITY_GET_INTERFACE(interfaces, IUnityGraphics);
        unityLog = UNITY_GET_INTERFACE(interfaces, IUnityLog);
        graphics->RegisterDeviceEventCallback(OnGraphicsDeviceEvent);
        InterceptVulkanInitialization(interfaces, OnLog);

        // A plugin loaded after the device was created misses the initialize event.
        OnGraphicsDeviceEvent(kUnityGfxDeviceEventInitialize);
    }

    UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API UnityPluginUnload()
    {
        graphics->UnregisterDeviceEventCallback(OnGraphicsDeviceEvent);
    }

    UNITY_INTERFACE_EXPORT int RetooledFSR_GetRenderer()
    {
        return renderer;
    }

    UNITY_INTERFACE_EXPORT void RetooledFSR_SetLogLevel(int level)
    {
        logLevel = level;
    }

    UNITY_INTERFACE_EXPORT UnityRenderingEventAndData RetooledFSR_GetEventFunction()
    {
        return OnRenderEvent;
    }

    // The context is freed by its destroy event on the render thread.
    UNITY_INTERFACE_EXPORT Context* RetooledFSR_NewContext(const fsr::Options* options)
    {
        auto* context = new Context();
        context->options = *options;
        for (FrameSlot& slot : context->slots)
            slot.context = context;
        return context;
    }

    UNITY_INTERFACE_EXPORT void RetooledFSR_GetStatus(Context* context, Status* status)
    {
        std::lock_guard lock(context->mutex);
        *status = context->status;
    }

    // Writes up to capacity of the versions that the API offers into names and returns how many it offers. The names
    // stay valid until the context is destroyed.
    UNITY_INTERFACE_EXPORT int32_t RetooledFSR_GetVersions(Context* context, const char** names, int32_t capacity)
    {
        std::lock_guard lock(context->mutex);
        int32_t count = static_cast<int32_t>(context->versions.size());
        for (int32_t i = 0; i < count && i < capacity; i++)
            names[i] = context->versions[i].c_str();
        return count;
    }

    // Writes the versions that the API offers for Unity's device into names, up
    // to capacity of them. Returns how many versions the API offers, or -1 if
    // the query event hasn't run yet. The names stay valid while the plugin is
    // loaded.
    UNITY_INTERFACE_EXPORT int32_t RetooledFSR_GetDeviceVersions(const char** names, int32_t capacity)
    {
        std::lock_guard lock(deviceVersionsMutex);
        if (!deviceVersionsDone)
            return -1;

        int32_t count = static_cast<int32_t>(deviceVersions.size());
        for (int32_t i = 0; i < count && i < capacity; i++)
            names[i] = deviceVersions[i].c_str();
        return count;
    }

    // Stores a frame's inputs in a slot and returns the slot, which is the data of that frame's evaluate event.
    UNITY_INTERFACE_EXPORT FrameSlot* RetooledFSR_SetFrame(Context* context, int index, const fsr::Frame* frame)
    {
        FrameSlot& slot = context->slots[static_cast<uint32_t>(index) % FrameSlots];
        std::lock_guard lock(context->mutex);
        slot.frame = *frame;
        return &slot;
    }
}
