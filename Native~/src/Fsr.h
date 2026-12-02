#pragma once

#include <cstdint>
#include <string>
#include <vector>

// FSR upscaling through AMD's FSR API on Direct3D 12 or Vulkan, without anything from Unity. Plugin.cpp calls this
// from Unity's render thread, and the test harness calls it on a device that it creates itself.
//
// Every function must be called from the thread that records the device's command lists.
namespace fsr
{
    // Results are FfxApiReturnCodes values, plus the codes below for steps that never reached the FSR API.
    constexpr int32_t Ok = 0;
    constexpr int32_t NotRun = INT32_MAX;
    constexpr int32_t ErrorLibraryMissing = 1000;
    constexpr int32_t ErrorUnsupportedGraphicsApi = 1001;
    // The Direct3D 12 device that runs FSR next to a Direct3D 11 device could not be set up. See Sidecar.h.
    constexpr int32_t ErrorSidecarFailed = 1002;
    // On Vulkan, Unity didn't give the plugin a texture's image or the command buffer to record into.
    constexpr int32_t ErrorVulkanAccess = 1003;
    // The FSR API raised an exception, such as an access violation, while it
    // was creating a context or answering a query. After that happens, the
    // plugin doesn't call the API again.
    constexpr int32_t ErrorApiCrashed = 1004;

    // The type is an FfxApiMsgType: 0 for an error, 1 for a warning.
    using LogFunction = void(int32_t type, const char* message);

    // AMD ships a loader DLL and an upscaler DLL for each API: amd_fidelityfx_loader_dx12.dll and
    // amd_fidelityfx_loader_vk.dll, each with its upscaler. A process only uses the pair for one API.
    enum class GraphicsApi : int32_t
    {
        Direct3D12 = 0,
        Vulkan = 1,
    };

    // The device to create upscalers on with Vulkan. The handles are VkPhysicalDevice and VkDevice. The function is the
    // device's PFN_vkGetDeviceProcAddr.
    struct VulkanDevice
    {
        void* physicalDevice;
        void* device;
        void* getDeviceProcAddr;
    };

    // What FSR has to know about a texture on Vulkan. Vulkan has no way to look up an image's size or format from its
    // handle, so the caller passes them. The handle is a VkImage, the format is a VkFormat, and the usage is
    // VkImageUsageFlags.
    struct VulkanImage
    {
        void* image;
        uint32_t format;
        uint32_t width;
        uint32_t height;
        uint32_t usage;
    };

    // Shared with C# as FsrNative.Options, field for field.
    struct Options
    {
        // The largest size that the inputs of a frame may have.
        uint32_t renderWidth;
        uint32_t renderHeight;
        uint32_t outputWidth;
        uint32_t outputHeight;
        // FfxApiCreateContextUpscaleFlags.
        uint32_t flags;
    };

    // Shared with C# as FsrNative.Frame, field for field.
    //
    // Textures are ID3D12Resource pointers, or Unity's native texture pointers on Vulkan. When the frame is evaluated,
    // the inputs must be in the state D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE and the output in
    // D3D12_RESOURCE_STATE_UNORDERED_ACCESS. On Vulkan, the inputs must be in the layout
    // VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL and the output in VK_IMAGE_LAYOUT_GENERAL. FSR returns them in the same
    // states.
    struct Frame
    {
        void* color;
        void* depth;
        void* motion;
        void* output;
        uint32_t renderWidth;
        uint32_t renderHeight;
        uint32_t outputWidth;
        uint32_t outputHeight;
        // The distance that the projection jitter moved the image, in render pixels. Positive values move it towards
        // later columns and later rows of the texture.
        float jitterX;
        float jitterY;
        // Multiplying a motion vector by this scale gives the offset from a pixel to its previous position, as a
        // fraction of the image, with the origin at the top left.
        float motionScaleX;
        float motionScaleY;
        // The camera's planes in view space units and its vertical field of view in radians. A camera with an
        // infinite far plane passes FLT_MAX as the far plane.
        float cameraNear;
        float cameraFar;
        float cameraFovY;
        // The time since the previous frame, in milliseconds.
        float frameTime;
        // From zero to one. Zero skips FSR's sharpening pass.
        float sharpness;
        // FfxApiDispatchFsrUpscaleFlags.
        uint32_t flags;
        // Nonzero if the previous frame has no connection to this one, so that FSR drops its history.
        uint32_t reset;
    };

    // Shared with C# as part of FsrNative.Status.
    struct Info
    {
        // The video memory that the upscaler uses, in bytes, or zero if it is unknown.
        uint64_t videoMemory;
        // The FSR version that the API chose for the device, such as "4.1.2". A trailing " *" marks a version that the
        // graphics driver provided in place of the one in the upscaler DLL.
        char version[32];
    };

    // Messages from the FSR API go to this function, which may be called from any thread. Null drops them.
    void SetLog(LogFunction* log);

    // Sends an error from this module to the log function.
    void LogError(const char* message);

    // Creates an upscaler on an ID3D12Device or a VulkanDevice. The first call loads the loader DLL for the API from
    // the folder of this module. Creating an upscaler compiles FSR's shaders, so it can take a moment.
    int32_t Create(void* device, GraphicsApi api, const Options& options, void** upscaler);

    Info Describe(void* upscaler);

    // Every FSR version that the API offers for the device, in the API's order.
    // Returns none if the API didn't load. The first call loads the API, as
    // Create does. An upscaler doesn't have to exist.
    std::vector<std::string> ListVersions(void* device, GraphicsApi api);

    // Records the FSR passes into an ID3D12GraphicsCommandList or a
    // VkCommandBuffer. FSR binds its descriptors and pipeline, so the caller
    // restores the command buffer's state afterwards. On Vulkan, also pass
    // images: the color, depth, motion and output textures, in that order. On
    // Direct3D 12, images isn't used.
    int32_t Evaluate(void* upscaler, const Frame& frame, void* commandList, const VulkanImage* images = nullptr);

    // Releases the upscaler and its textures at once. The GPU must have finished every command list that Evaluate
    // recorded into.
    int32_t Destroy(void* upscaler);
}
