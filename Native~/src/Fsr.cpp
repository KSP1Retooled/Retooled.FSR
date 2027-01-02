#include "Fsr.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#include <filesystem>
#endif

#include "FsrBackends.h"
#include "upscalers/include/ffx_upscale.h"

namespace
{
    struct Library
    {
        PfnFfxCreateContext CreateContext = nullptr;
        PfnFfxDestroyContext DestroyContext = nullptr;
        PfnFfxQuery Query = nullptr;
        PfnFfxDispatch Dispatch = nullptr;
        bool loaded = false;
        std::once_flag loadOnce;
    };

    // One library for each fsr::GraphicsApi. Only the library for the API that Create was called with gets loaded.
    Library libraries[2];
    std::atomic<Library*> current{nullptr};
    std::atomic<fsr::LogFunction*> logFunction{nullptr};

    // On some GPUs and drivers, the FSR API crashes inside AMD's DLL while it
    // creates a context. The functions below catch that crash and return a
    // failed result instead. After a crash, the plugin doesn't call the API
    // again, because the API's state is unknown.
    std::atomic<bool> apiCrashed{false};

#if defined(_WIN32)
    // Each of these functions takes the same arguments as the API function that
    // it calls, so the backends can call it instead of the API function. A
    // function that uses __try can't hold objects that need unwinding, so these
    // functions do nothing else.
    ffxReturnCode_t GuardedCreateContext(
        ffxContext* context, ffxCreateContextDescHeader* desc, const ffxAllocationCallbacks* memCb)
    {
        __try
        {
            return current.load()->CreateContext(context, desc, memCb);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            apiCrashed = true;
            return fsr::ErrorApiCrashed;
        }
    }

    ffxReturnCode_t GuardedQuery(ffxContext* context, ffxQueryDescHeader* desc)
    {
        __try
        {
            return current.load()->Query(context, desc);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            apiCrashed = true;
            return fsr::ErrorApiCrashed;
        }
    }

    std::wstring ModuleDirectory()
    {
        HMODULE self = nullptr;
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&ModuleDirectory),
            &self);

        std::wstring path(MAX_PATH, L'\0');
        while (true)
        {
            DWORD length = GetModuleFileNameW(self, path.data(), static_cast<DWORD>(path.size()));
            if (length < path.size())
            {
                path.resize(length);
                break;
            }
            path.resize(path.size() * 2);
        }
        return path.substr(0, path.find_last_of(L"\\/") + 1);
    }

    template <typename T>
    bool Resolve(HMODULE module, const char* name, T& function)
    {
        function = reinterpret_cast<T>(GetProcAddress(module, name));
        return function != nullptr;
    }

    // The loader DLL first uses an upscaler DLL that is already loaded. Then it
    // looks next to the application's executable, and only then in the folder
    // that holds the loader. Unity ships an older Direct3D 12 upscaler DLL next
    // to its executables. So this function loads the upscaler in this module's
    // folder first. The loader then finds it by name, and the loader and
    // upscaler versions match.
    void Load(Library& library, fsr::GraphicsApi api)
    {
        const wchar_t* suffix = api == fsr::GraphicsApi::Vulkan ? L"vk" : L"dx12";
        std::wstring directory = ModuleDirectory();
        std::wstring upscaler = directory + L"amd_fidelityfx_upscaler_" + suffix + L".dll";
        if (LoadLibraryExW(upscaler.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH) == nullptr)
            return;

        std::wstring path = directory + L"amd_fidelityfx_loader_" + suffix + L".dll";
        HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (module == nullptr)
            return;

        library.loaded = Resolve(module, "ffxCreateContext", library.CreateContext)
            && Resolve(module, "ffxDestroyContext", library.DestroyContext)
            && Resolve(module, "ffxQuery", library.Query)
            && Resolve(module, "ffxDispatch", library.Dispatch);
    }

    void OnMessage(uint32_t type, const wchar_t* message)
    {
        fsr::LogFunction* log = logFunction;
        if (log == nullptr || message == nullptr)
            return;

        int length = WideCharToMultiByte(CP_UTF8, 0, message, -1, nullptr, 0, nullptr, nullptr);
        std::string text(static_cast<size_t>(length), '\0');
        WideCharToMultiByte(CP_UTF8, 0, message, -1, text.data(), length, nullptr, nullptr);
        log(static_cast<int32_t>(type), text.c_str());
    }
#else
    // On Linux, Mono/Unity installs its own SIGSEGV handler for managed null checks, so we avoid
    // replacing process-wide signal handlers and call through to the FSR library directly.
    ffxReturnCode_t GuardedCreateContext(
        ffxContext* context, ffxCreateContextDescHeader* desc, const ffxAllocationCallbacks* memCb)
    {
        return current.load()->CreateContext(context, desc, memCb);
    }

    ffxReturnCode_t GuardedQuery(ffxContext* context, ffxQueryDescHeader* desc)
    {
        return current.load()->Query(context, desc);
    }

    std::filesystem::path ModuleDirectory()
    {
        Dl_info info{};
        if (dladdr(reinterpret_cast<const void*>(&ModuleDirectory), &info) == 0 || info.dli_fname == nullptr)
            return {};
        return std::filesystem::path(info.dli_fname).parent_path();
    }

    template <typename T>
    bool Resolve(void* module, const char* name, T& function)
    {
        function = reinterpret_cast<T>(dlsym(module, name));
        return function != nullptr;
    }

    // Loads the FSR Vulkan shared library from this module's folder without relying on
    // LD_LIBRARY_PATH. If an amd_fidelityfx_loader_vk.so is present alongside
    // amd_fidelityfx_upscaler_vk.so, loads the pair just like Windows; otherwise opens
    // amd_fidelityfx_upscaler_vk.so directly (the convention used by our MIT FSR 3.1.6 build and
    // external Linux FSR 4 providers).
    void Load(Library& library, fsr::GraphicsApi api)
    {
        if (api != fsr::GraphicsApi::Vulkan)
            return;

        std::filesystem::path directory = ModuleDirectory();
        if (directory.empty())
            return;

        std::filesystem::path upscalerPath = directory / "amd_fidelityfx_upscaler_vk.so";
        std::filesystem::path loaderPath = directory / "amd_fidelityfx_loader_vk.so";

        void* module = nullptr;
        bool attempted = false;
        std::error_code ec;
        if (std::filesystem::exists(loaderPath, ec))
        {
            dlerror();
            attempted = true;
            if (std::filesystem::exists(upscalerPath, ec))
                dlopen(upscalerPath.c_str(), RTLD_NOW | RTLD_GLOBAL);
            dlerror();
            module = dlopen(loaderPath.c_str(), RTLD_NOW | RTLD_LOCAL);
        }
        else if (std::filesystem::exists(upscalerPath, ec))
        {
            dlerror();
            attempted = true;
            module = dlopen(upscalerPath.c_str(), RTLD_NOW | RTLD_LOCAL);
        }

        if (module == nullptr)
        {
            if (attempted)
            {
                if (const char* error = dlerror())
                    fsr::LogError(error);
            }
            return;
        }

        library.loaded = Resolve(module, "ffxCreateContext", library.CreateContext)
            && Resolve(module, "ffxDestroyContext", library.DestroyContext)
            && Resolve(module, "ffxQuery", library.Query)
            && Resolve(module, "ffxDispatch", library.Dispatch);
    }

    void AppendUtf8(std::string& out, uint32_t codepoint)
    {
        if (codepoint <= 0x7Fu)
        {
            out.push_back(static_cast<char>(codepoint));
        }
        else if (codepoint <= 0x7FFu)
        {
            out.push_back(static_cast<char>(0xC0u | (codepoint >> 6)));
            out.push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
        }
        else if (codepoint <= 0xFFFFu)
        {
            out.push_back(static_cast<char>(0xE0u | (codepoint >> 12)));
            out.push_back(static_cast<char>(0x80u | ((codepoint >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
        }
        else if (codepoint <= 0x10FFFFu)
        {
            out.push_back(static_cast<char>(0xF0u | (codepoint >> 18)));
            out.push_back(static_cast<char>(0x80u | ((codepoint >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((codepoint >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
        }
        else
        {
            out.push_back('?');
        }
    }

    void OnMessage(uint32_t type, const wchar_t* message)
    {
        fsr::LogFunction* log = logFunction;
        if (log == nullptr || message == nullptr)
            return;

        std::string text;
        for (const wchar_t* p = message; *p != L'\0'; ++p)
            AppendUtf8(text, static_cast<uint32_t>(*p));
        log(static_cast<int32_t>(type), text.c_str());
    }
#endif

    Library& LoadLibraryFor(fsr::GraphicsApi api)
    {
        Library& library = libraries[static_cast<int32_t>(api)];
        std::call_once(library.loadOnce, [&] { Load(library, api); });
        return library;
    }

}

namespace fsr
{
    void SetLog(LogFunction* log)
    {
        logFunction = log;
    }

    void LogError(const char* message)
    {
        fsr::LogFunction* log = logFunction;
        if (log != nullptr)
            log(0, message);
    }

    int32_t Create(void* device, GraphicsApi api, const Options& options, void** upscaler)
    {
        *upscaler = nullptr;
        Library& library = LoadLibraryFor(api);
        if (!library.loaded)
            return ErrorLibraryMissing;
        if (apiCrashed)
            return ErrorApiCrashed;
        current = &library;

        // Tells the upscaler DLL, or a newer one in the graphics driver, which version of the API these structures
        // come from. The backend's description goes after it in the chain.
        ffxCreateContextDescUpscaleVersion version{};
        version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
        version.version = FFX_UPSCALER_VERSION;

        ffxCreateContextDescUpscale create{};
        create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        create.header.pNext = &version.header;
        create.flags = options.flags;
        create.maxRenderSize = {options.renderWidth, options.renderHeight};
        create.maxUpscaleSize = {options.outputWidth, options.outputHeight};
        create.fpMessage = OnMessage;

        ffxContext context = nullptr;
        ffxReturnCode_t result;
        if (api == GraphicsApi::Vulkan)
        {
            const auto& vulkan = *static_cast<const VulkanDevice*>(device);
            result = backends::CreateVulkan(GuardedCreateContext, &context, &create.header, &version.header, vulkan);
        }
        else
        {
#if defined(_WIN32)
            result = backends::CreateD3D12(GuardedCreateContext, &context, &create.header, &version.header, device);
#else
            return ErrorUnsupportedGraphicsApi;
#endif
        }

        if (result == ErrorApiCrashed)
            LogError("the FSR API crashed while creating a context, so FSR is off until the game restarts");
        if (result == FFX_API_RETURN_OK)
            *upscaler = context;
        return static_cast<int32_t>(result);
    }

    Info Describe(void* upscaler)
    {
        Info info{};
        Library& library = *current;
        ffxContext context = upscaler;

        ffxQueryGetProviderVersion version{};
        version.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        bool found = library.Query(&context, &version.header) == FFX_API_RETURN_OK && version.versionName != nullptr;
        if (found)
            std::snprintf(info.version, sizeof(info.version), "%s", version.versionName);

        FfxApiEffectMemoryUsage usage{};
        ffxQueryDescUpscaleGetGPUMemoryUsage memory{};
        memory.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE;
        memory.gpuMemoryUsageUpscaler = &usage;
        if (library.Query(&context, &memory.header) == FFX_API_RETURN_OK)
            info.videoMemory = usage.totalUsageInBytes;
        return info;
    }

    std::vector<std::string> ListVersions(void* device, GraphicsApi api)
    {
        Library& library = LoadLibraryFor(api);
        if (!library.loaded || apiCrashed)
            return {};
        current = &library;

        // The query's device is an ID3D12Device, or a VkDeviceContext on Vulkan.
        auto run = [&](ffxQueryDescGetVersions& query) {
            if (api == GraphicsApi::Vulkan)
                return backends::QueryVersionsVulkan(GuardedQuery, query, *static_cast<const VulkanDevice*>(device));
#if defined(_WIN32)
            query.device = device;
            return GuardedQuery(nullptr, &query.header);
#else
            return static_cast<ffxReturnCode_t>(ErrorUnsupportedGraphicsApi);
#endif
        };

        ffxQueryDescGetVersions query{};
        query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        query.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        uint64_t count = 0;
        query.outputCount = &count;
        if (run(query) != FFX_API_RETURN_OK || count == 0)
            return {};

        std::vector<const char*> names(count, nullptr);
        query.versionNames = names.data();
        if (run(query) != FFX_API_RETURN_OK)
            return {};

        std::vector<std::string> versions;
        for (const char* name : names)
        {
            if (name != nullptr)
                versions.emplace_back(name);
        }

        return versions;
    }

    int32_t Evaluate(void* upscaler, const Frame& frame, void* commandList, const VulkanImage* images)
    {
        ffxDispatchDescUpscale dispatch{};
        dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        dispatch.commandList = commandList;
        if (images != nullptr)
        {
            dispatch.color = backends::ResourceVulkan(images[0], FFX_API_RESOURCE_STATE_COMPUTE_READ);
            dispatch.depth = backends::ResourceVulkan(images[1], FFX_API_RESOURCE_STATE_COMPUTE_READ);
            dispatch.motionVectors = backends::ResourceVulkan(images[2], FFX_API_RESOURCE_STATE_COMPUTE_READ);
            dispatch.output = backends::ResourceVulkan(images[3], FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        else
        {
#if defined(_WIN32)
            dispatch.color = backends::ResourceD3D12(frame.color, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            dispatch.depth = backends::ResourceD3D12(frame.depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            dispatch.motionVectors = backends::ResourceD3D12(frame.motion, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            dispatch.output = backends::ResourceD3D12(frame.output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
#else
            return ErrorUnsupportedGraphicsApi;
#endif
        }

        dispatch.jitterOffset = {frame.jitterX, frame.jitterY};
        // FSR wants the offset to the previous position in render pixels.
        dispatch.motionVectorScale = {
            frame.motionScaleX * static_cast<float>(frame.renderWidth),
            frame.motionScaleY * static_cast<float>(frame.renderHeight),
        };
        dispatch.renderSize = {frame.renderWidth, frame.renderHeight};
        dispatch.upscaleSize = {frame.outputWidth, frame.outputHeight};
        dispatch.enableSharpening = frame.sharpness > 0.0f;
        dispatch.sharpness = frame.sharpness;
        dispatch.frameTimeDelta = frame.frameTime;
        dispatch.preExposure = 1.0f;
        dispatch.reset = frame.reset != 0;
        dispatch.cameraNear = frame.cameraNear;
        dispatch.cameraFar = frame.cameraFar;
        dispatch.cameraFovAngleVertical = frame.cameraFovY;
        dispatch.viewSpaceToMetersFactor = 1.0f;
        dispatch.flags = frame.flags;

        ffxContext context = upscaler;
        return static_cast<int32_t>(current.load()->Dispatch(&context, &dispatch.header));
    }

    int32_t Destroy(void* upscaler)
    {
        ffxContext context = upscaler;
        return static_cast<int32_t>(current.load()->DestroyContext(&context, nullptr));
    }
}
