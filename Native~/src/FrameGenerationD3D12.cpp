#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <new>
#include <utility>

#include "FrameGenerationD3D12.h"
#include "FrameGenerationProvider.h"
#include "IUnityGraphicsD3D12.h"
#include "framegeneration/include/dx12/ffx_api_framegeneration_dx12.h"

namespace retooled::fg::d3d12
{
    namespace
    {
        using Microsoft::WRL::ComPtr;

        IUnityGraphicsD3D12v8* unity;
        Provider api;
        LogFn log;
        TraceFn trace;
        int64_t qpcFrequency;
        bool hookInstalled;
        std::atomic<bool> graphicsReady;
        std::atomic<bool> captureReady;
        std::atomic<Availability> availability;

        constexpr auto ShaderRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        constexpr unsigned CaptureSlots = 3;

        struct EffectResources
        {
            ffxContext context{};
            std::array<ComPtr<ID3D12Resource>, CaptureSlots> captures;
            ComPtr<ID3D12Fence> unityFence;
            uint64_t fenceValue{};
            EffectResources* next{};

            ~EffectResources()
            {
                if (context)
                    api.destroy(&context, nullptr);
            }
        };

        std::mutex retirementLock;
        EffectResources* retiredEffects;

        void ReapRetiredEffects()
        {
            std::lock_guard lock(retirementLock);
            for (auto** link = &retiredEffects; *link;)
            {
                auto* effect = *link;
                if (!effect->fenceValue || effect->unityFence->GetCompletedValue() >= effect->fenceValue)
                {
                    *link = effect->next;
                    delete effect;
                }
                else
                    link = &effect->next;
            }
        }

        void RetireEffect(std::unique_ptr<EffectResources> effect)
        {
            if (!effect)
                return;
            std::lock_guard lock(retirementLock);
            effect->next = retiredEffects;
            retiredEffects = effect.release();
        }

        class SwapChain;
        SwapChain* activeSwapChain;
        std::mutex activeLock;

        // The wrappers only change the HWND swapchain creation, presentation and resize paths. Forward the rest of DXGI.
#define FORWARD(type, name, signature, args) \
        type STDMETHODCALLTYPE name signature override { return inner->name args; }
#define FORWARD_OBJECT \
        FORWARD(HRESULT, SetPrivateData, (REFGUID name, UINT bytes, const void* data), (name, bytes, data)) \
        FORWARD(HRESULT, SetPrivateDataInterface, (REFGUID name, const IUnknown* data), (name, data)) \
        FORWARD(HRESULT, GetPrivateData, (REFGUID name, UINT* bytes, void* data), (name, bytes, data)) \
        FORWARD(HRESULT, GetParent, (REFIID iid, void** parent), (iid, parent))

        template<class... T>
        bool HasInterface(REFIID iid)
        {
            return ((iid == __uuidof(T)) || ...);
        }

        // 8-bit sRGB, 10-bit HDR10 or half-float scRGB, the backbuffers AMD's swapchain presents.
        bool IsPresentable(DXGI_FORMAT format)
        {
            return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM
                || format == DXGI_FORMAT_R10G10B10A2_UNORM || format == DXGI_FORMAT_R16G16B16A16_FLOAT;
        }

        // Whether a backbuffer of this format can be presented in this colour space: SDR in 8 or 10 bits, HDR10 in
        // 10 bits, or scRGB in half floats.
        bool Supports(DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE colorSpace)
        {
            switch (colorSpace)
            {
                case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:
                    return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM
                        || format == DXGI_FORMAT_R10G10B10A2_UNORM;
                case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
                    return format == DXGI_FORMAT_R10G10B10A2_UNORM;
                case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
                    return format == DXGI_FORMAT_R16G16B16A16_FLOAT;
                default:
                    return false;
            }
        }

        // The game encodes its 3D image for the display before it hands it over, so the image has the backbuffer's
        // encoding. AMD finds the UI by comparing the two.
        DXGI_FORMAT HudlessFormat(DXGI_FORMAT backBuffer)
        {
            return backBuffer == DXGI_FORMAT_B8G8R8A8_UNORM ? DXGI_FORMAT_R8G8B8A8_UNORM : backBuffer;
        }

        DXGI_FORMAT TypelessFormat(DXGI_FORMAT format)
        {
            switch (format)
            {
                case DXGI_FORMAT_R10G10B10A2_UNORM:
                    return DXGI_FORMAT_R10G10B10A2_TYPELESS;
                case DXGI_FORMAT_R16G16B16A16_FLOAT:
                    return DXGI_FORMAT_R16G16B16A16_TYPELESS;
                default:
                    return DXGI_FORMAT_R8G8B8A8_TYPELESS;
            }
        }

        class SwapChain final : public IDXGISwapChain4
        {
        public:
            SwapChain(ComPtr<IDXGISwapChain4> chain, ComPtr<ID3D12CommandQueue> queue,
                ComPtr<ID3D12Device> device, ffxContext swapchainContext)
                : inner(std::move(chain)), gameQueue(std::move(queue)), device(std::move(device)), swapchain(swapchainContext)
            {
                SetupEffect();
            }

            ~SwapChain()
            {
                Drain();
                api.destroy(&swapchain, nullptr);
            }

            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override
            {
                if (!object)
                    return E_POINTER;
                if (!HasInterface<IUnknown, IDXGIObject, IDXGIDeviceSubObject, IDXGISwapChain, IDXGISwapChain1,
                    IDXGISwapChain2, IDXGISwapChain3, IDXGISwapChain4>(iid))
                    return inner->QueryInterface(iid, object);
                *object = static_cast<IDXGISwapChain4*>(this);
                AddRef();
                return S_OK;
            }

            ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }

            ULONG STDMETHODCALLTYPE Release() override
            {
                ULONG remaining;
                {
                    std::lock_guard lock(activeLock);
                    remaining = --refs;
                    if (!remaining && activeSwapChain == this)
                    {
                        activeSwapChain = nullptr;
                        captureReady = false;
                    }
                }
                if (!remaining)
                    delete this;
                return remaining;
            }

            HRESULT STDMETHODCALLTYPE Present(UINT interval, UINT flags) override
            {
                if (flags & DXGI_PRESENT_TEST)
                    return inner->Present(interval, flags);

                ReapRetiredEffects();
                std::lock_guard lock(mutex);
                BeforePresent(flags);
                const HRESULT result = inner->Present(interval, flags);
                AfterPresent(result);
                return result;
            }

            HRESULT STDMETHODCALLTYPE Present1(UINT interval, UINT flags, const DXGI_PRESENT_PARAMETERS* params) override
            {
                if (flags & DXGI_PRESENT_TEST)
                    return inner->Present1(interval, flags, params);

                ReapRetiredEffects();
                std::lock_guard lock(mutex);
                BeforePresent(flags);
                const HRESULT result = inner->Present1(interval, flags, params);
                AfterPresent(result);
                return result;
            }

            HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT buffers, UINT width, UINT height, DXGI_FORMAT format, UINT flags) override
            {
                std::lock_guard lock(mutex);
                Drain();
                const HRESULT result = inner->ResizeBuffers(buffers, width, height, format, flags);
                SetupEffect();
                return result;
            }

            HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT buffers, UINT width, UINT height, DXGI_FORMAT format, UINT flags,
                const UINT* nodes, IUnknown* const* queues) override
            {
                std::lock_guard lock(mutex);
                Drain();
                const HRESULT result = inner->ResizeBuffers1(buffers, width, height, format, flags, nodes, queues);
                SetupEffect();
                return result;
            }

            HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE signal) override
            {
                std::lock_guard lock(mutex);
                const HRESULT result = inner->SetColorSpace1(signal);
                if (SUCCEEDED(result) && signal != colorSpace)
                {
                    Drain();
                    colorSpace = signal;
                    SetupEffect();
                }
                return result;
            }

            void Prepare(const FrameData& frame)
            {
                std::lock_guard lock(mutex);
                if (!effect || failed || frame.id <= lastPrepared || !graphicsReady || unity->GetSwapChain() != this)
                    return;

                if (pending.id)
                {
                    // The current prepare owns the dilated inputs until its present consumes them.
                    trace("prepare_previous_pending", this, frame.id, pending.id, 0);
                    return;
                }

                auto* color = static_cast<ID3D12Resource*>(frame.color);
                auto* depth = static_cast<ID3D12Resource*>(frame.depth);
                auto* motion = static_cast<ID3D12Resource*>(frame.motion);
                const auto colorDesc = color->GetDesc();
                if (colorDesc.Width != width || colorDesc.Height != height || colorDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
                    || (colorDesc.Format != hudlessFormat && colorDesc.Format != TypelessFormat(hudlessFormat))
                    || !Matches(depth, frame.renderWidth, frame.renderHeight, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_TYPELESS)
                    || !Matches(motion, frame.renderWidth, frame.renderHeight, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_TYPELESS)
                    || frame.renderWidth > width || frame.renderHeight > height)
                    return;

                UnityGraphicsD3D12RecordingState recording{};
                if (!unity->CommandRecordingState(&recording) || !recording.commandList)
                    return;

                ID3D12Fence* fence = unity->GetFrameFence();
                const uint64_t fenceValue = unity->GetNextFrameFenceValue();
                if (!fence || !fenceValue || (effect->unityFence && effect->unityFence.Get() != fence))
                    return;

                // AMD records interpolation on the same graphics queue. Copies into each slot follow its previous read.
                auto& slot = effect->captures[frame.id % effect->captures.size()];
                if (!slot && !AllocateCapture(slot, colorDesc))
                {
                    Fail("[FrameGeneration] could not allocate a private DirectX 12 HUDless image");
                    return;
                }

                // Unity signals this fence after its command list executes or the GPU is flushed.
                effect->unityFence = fence;
                effect->fenceValue = std::max(effect->fenceValue, fenceValue);
                unity->RequestResourceState(color, D3D12_RESOURCE_STATE_COPY_SOURCE);
                unity->RequestResourceState(depth, ShaderRead);
                unity->RequestResourceState(motion, ShaderRead);

                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition = { slot.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, ShaderRead, D3D12_RESOURCE_STATE_COPY_DEST };
                recording.commandList->ResourceBarrier(1, &barrier);
                recording.commandList->CopyResource(slot.Get(), color);
                std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
                recording.commandList->ResourceBarrier(1, &barrier);

                const double delta = 1000.0 * (frame.qpc - lastQpc) / qpcFrequency;
                const bool reset = frame.reset || !lastPrepared || lastPrepared + 1 != frame.id || delta <= 0.0 || delta > 100.0;
                auto prepare = PrepareFrame(frame, recording.commandList, delta, reset);
                prepare.depth = ffxApiGetResourceDX12(depth, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
                prepare.depth.description.format = FFX_API_SURFACE_FORMAT_R32_FLOAT;
                prepare.motionVectors = ffxApiGetResourceDX12(motion, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
                prepare.motionVectors.description.format = FFX_API_SURFACE_FORMAT_R16G16_FLOAT;
                const auto result = api.dispatch(&effect->context, &prepare.header);
                const unsigned image = inner->GetCurrentBackBufferIndex();
                trace(reset ? "prepare_reset" : "prepare", this, frame.id, image, result);
                if (result != FFX_API_RETURN_OK)
                {
                    Fail("[FrameGeneration] DirectX 12 AMD PrepareV2 failed; using rendered frames");
                    return;
                }

                lastPrepared = frame.id;
                lastQpc = frame.qpc;
                pending = { frame.id, image, ffxApiGetResourceDX12(slot.Get(), FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ), reset };
            }

            FORWARD_OBJECT
            FORWARD(HRESULT, GetDevice, (REFIID iid, void** object), (iid, object))
            FORWARD(HRESULT, GetBuffer, (UINT n, REFIID iid, void** surface), (n, iid, surface))
            FORWARD(HRESULT, SetFullscreenState, (BOOL fullscreen, IDXGIOutput* output), (fullscreen, output))
            FORWARD(HRESULT, GetFullscreenState, (BOOL* fullscreen, IDXGIOutput** output), (fullscreen, output))
            FORWARD(HRESULT, GetDesc, (DXGI_SWAP_CHAIN_DESC* desc), (desc))
            FORWARD(HRESULT, ResizeTarget, (const DXGI_MODE_DESC* mode), (mode))
            FORWARD(HRESULT, GetContainingOutput, (IDXGIOutput** output), (output))
            FORWARD(HRESULT, GetFrameStatistics, (DXGI_FRAME_STATISTICS* stats), (stats))
            FORWARD(HRESULT, GetLastPresentCount, (UINT* count), (count))
            FORWARD(HRESULT, GetDesc1, (DXGI_SWAP_CHAIN_DESC1* desc), (desc))
            FORWARD(HRESULT, GetFullscreenDesc, (DXGI_SWAP_CHAIN_FULLSCREEN_DESC* desc), (desc))
            FORWARD(HRESULT, GetHwnd, (HWND* hwnd), (hwnd))
            FORWARD(HRESULT, GetCoreWindow, (REFIID iid, void** window), (iid, window))
            FORWARD(BOOL, IsTemporaryMonoSupported, (), ())
            FORWARD(HRESULT, GetRestrictToOutput, (IDXGIOutput** output), (output))
            FORWARD(HRESULT, SetBackgroundColor, (const DXGI_RGBA* color), (color))
            FORWARD(HRESULT, GetBackgroundColor, (DXGI_RGBA* color), (color))
            FORWARD(HRESULT, SetRotation, (DXGI_MODE_ROTATION rotation), (rotation))
            FORWARD(HRESULT, GetRotation, (DXGI_MODE_ROTATION* rotation), (rotation))
            FORWARD(HRESULT, SetSourceSize, (UINT width, UINT height), (width, height))
            FORWARD(HRESULT, GetSourceSize, (UINT* width, UINT* height), (width, height))
            FORWARD(HRESULT, SetMaximumFrameLatency, (UINT latency), (latency))
            FORWARD(HRESULT, GetMaximumFrameLatency, (UINT* latency), (latency))
            FORWARD(HANDLE, GetFrameLatencyWaitableObject, (), ())
            FORWARD(HRESULT, SetMatrixTransform, (const DXGI_MATRIX_3X2_F* matrix), (matrix))
            FORWARD(HRESULT, GetMatrixTransform, (DXGI_MATRIX_3X2_F* matrix), (matrix))
            FORWARD(UINT, GetCurrentBackBufferIndex, (), ())
            FORWARD(HRESULT, CheckColorSpaceSupport, (DXGI_COLOR_SPACE_TYPE color, UINT* support), (color, support))
            FORWARD(HRESULT, SetHDRMetaData, (DXGI_HDR_METADATA_TYPE type, UINT bytes, void* data), (type, bytes, data))

        private:
            struct Prepared
            {
                uint64_t id;
                unsigned image;
                FfxApiResource color;
                bool reset;
            };

            std::atomic<ULONG> refs{ 1 };
            std::mutex mutex;
            ComPtr<IDXGISwapChain4> inner;
            ComPtr<ID3D12CommandQueue> gameQueue;
            ComPtr<ID3D12Device> device;
            ffxContext swapchain;
            std::unique_ptr<EffectResources> effect;
            Prepared pending{};
            Prepared presenting{};
            uint64_t lastPrepared{};
            uint64_t lastPresented{};
            int64_t lastQpc{};
            int width{};
            int height{};
            DXGI_COLOR_SPACE_TYPE colorSpace{ DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 };
            DXGI_FORMAT hudlessFormat{ DXGI_FORMAT_R8G8B8A8_UNORM };
            bool enabled{};
            bool failed{};
            bool reportedGeneration{};

            static bool Matches(ID3D12Resource* resource, unsigned width, unsigned height, DXGI_FORMAT format,
                DXGI_FORMAT typeless)
            {
                const auto desc = resource->GetDesc();
                return desc.Width == width && desc.Height == height && desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
                    && (desc.Format == format || desc.Format == typeless);
            }

            bool AllocateCapture(ComPtr<ID3D12Resource>& slot, D3D12_RESOURCE_DESC desc)
            {
                D3D12_HEAP_PROPERTIES heap{};
                heap.Type = D3D12_HEAP_TYPE_DEFAULT;
                heap.CreationNodeMask = 1;
                heap.VisibleNodeMask = 1;
                desc.Format = hudlessFormat;
                desc.Flags = D3D12_RESOURCE_FLAG_NONE;
                return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, ShaderRead,
                    nullptr, IID_PPV_ARGS(slot.GetAddressOf())));
            }

            void SetupEffect()
            {
                // Unity resizes the buffers to an HDR format before it sets their colour space, so the effect waits
                // until both agree.
                DXGI_SWAP_CHAIN_DESC1 desc{};
                if (FAILED(inner->GetDesc1(&desc)) || !desc.Width || !desc.Height || !Supports(desc.Format, colorSpace))
                {
                    availability = Availability::PresentationUnavailable;
                    return;
                }

                const uint64_t version = api.Version(device.Get(), FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, "3.1.6");
                if (!version)
                {
                    availability = Availability::EffectUnavailable;
                    log("[FrameGeneration] DirectX 12 analytical provider 3.1.6 is unavailable", true);
                    return;
                }

                ffxOverrideVersion select{ { FFX_API_DESC_TYPE_OVERRIDE_VERSION }, version };
                ffxCreateBackendDX12Desc backend{ { FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12, &select.header }, device.Get() };
                ffxCreateContextDescFrameGenerationVersion abi{
                    { FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION, &backend.header }, FFX_FRAMEGENERATION_VERSION };
                const DXGI_FORMAT hudlessBuffer = HudlessFormat(desc.Format);
                ffxCreateContextDescFrameGenerationHudless hudless{ { FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS, &abi.header },
                    ffxApiGetSurfaceFormatDX12(hudlessBuffer) };
                ffxCreateContextDescFrameGeneration create{};
                create.header = { FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, &hudless.header };
                create.flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED | FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;
                if (colorSpace != DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)
                    create.flags |= FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE;
                create.displaySize = { desc.Width, desc.Height };
                create.maxRenderSize = create.displaySize;
                create.backBufferFormat = ffxApiGetSurfaceFormatDX12(desc.Format);
                auto resources = std::unique_ptr<EffectResources>(new (std::nothrow) EffectResources());
                if (!resources)
                {
                    availability = Availability::EffectUnavailable;
                    return;
                }
                const auto result = api.create(&resources->context, &create.header, nullptr);
                trace("effect_create", this, 0, version, result);
                if (result != FFX_API_RETURN_OK)
                {
                    resources->context = nullptr;
                    availability = Availability::EffectUnavailable;
                    log("[FrameGeneration] DirectX 12 AMD effect initialization failed; using rendered frames", true);
                    return;
                }

                effect = std::move(resources);
                width = static_cast<int>(desc.Width);
                height = static_cast<int>(desc.Height);
                hudlessFormat = hudlessBuffer;
                failed = false;
                captureReady = true;
                availability = Availability::Ready;
                log(("[FrameGeneration] DirectX 12 frame generation provider " + api.ContextName(&effect->context)).c_str(), false);
            }

            void BeforePresent(UINT flags)
            {
                if (!effect)
                    return;

                if (!failed && pending.id && pending.image == inner->GetCurrentBackBufferIndex()
                    && !(flags & (DXGI_PRESENT_DO_NOT_WAIT | DXGI_PRESENT_RESTART)))
                {
                    presenting = pending;
                    presenting.reset |= !lastPresented || lastPresented + 1 != presenting.id;
                    ffxConfigureDescFrameGeneration config{};
                    config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
                    config.swapChain = inner.Get();
                    config.frameGenerationEnabled = true;
                    config.frameGenerationCallback = &Generate;
                    config.frameGenerationCallbackUserContext = this;
                    config.HUDLessColor = presenting.color;
                    config.generationRect = { 0, 0, width, height };
                    config.frameID = presenting.id;
                    const auto result = api.configure(&effect->context, &config.header);
                    if (result == FFX_API_RETURN_OK)
                    {
                        enabled = true;
                        lastPresented = presenting.id;
                        pending = {};
                        return;
                    }

                    trace("generation_configure_failed", this, presenting.id, presenting.image, result);
                    Fail("[FrameGeneration] could not configure DirectX 12 frame generation; using rendered frames");
                }

                Disable();
                pending = {};
                presenting = {};
                lastPresented = 0;
            }

            // A failed present breaks the sequence of frames, so the next prepared frame resets AMD's history.
            void AfterPresent(HRESULT result)
            {
                trace("present_proxy", this, presenting.id, 0, result);
                if (FAILED(result))
                {
                    Disable();
                    lastPresented = 0;
                }
                presenting = {};
            }

            static ffxReturnCode_t Generate(ffxDispatchDescFrameGeneration* desc, void* user)
            {
                auto& self = *static_cast<SwapChain*>(user);
                if (!self.presenting.id || desc->frameID != self.presenting.id || self.failed)
                {
                    desc->numGeneratedFrames = 0;
                    return FFX_API_RETURN_OK;
                }

                desc->reset |= self.presenting.reset;
                const auto result = api.dispatch(&self.effect->context, &desc->header);
                if (result != FFX_API_RETURN_OK)
                {
                    desc->numGeneratedFrames = 0;
                    trace("generation_failed", &self, desc->frameID, 0, result);
                    self.Fail("[FrameGeneration] DirectX 12 interpolation failed; using rendered frames");
                    return FFX_API_RETURN_OK;
                }

                trace("generation_recorded", &self, desc->frameID, desc->numGeneratedFrames, result);
                if (desc->numGeneratedFrames && !self.reportedGeneration)
                {
                    self.reportedGeneration = true;
                    log("[FrameGeneration] analytical DirectX 12 interpolation active on a flight frame", false);
                }
                return result;
            }

            void Fail(const char* message)
            {
                captureReady = false;
                availability = Availability::RuntimeFailure;
                failed = true;
                log(message, true);
            }

            void Disable()
            {
                if (!effect || !enabled)
                    return;
                ffxConfigureDescFrameGeneration config{};
                config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
                config.swapChain = inner.Get();
                config.frameID = lastPresented;
                api.configure(&effect->context, &config.header);
                enabled = false;
            }

            void Drain()
            {
                captureReady = false;
                Disable();
                ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait{
                    { FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12 } };
                api.dispatch(&swapchain, &wait.header);
                // AMD only waits for work tied to its presents. Unity may still have an unpresented prepare on its
                // render queue. Waiting here can block the same thread that has to submit it.
                RetireEffect(std::move(effect));
                ReapRetiredEffects();
                pending = {};
                presenting = {};
                lastPrepared = 0;
                lastPresented = 0;
            }
        };

        template<class Descriptor, class Interface>
        bool CreateProxy(IDXGIFactory* factory, IUnknown* source, Descriptor& desc, uint64_t createType, Interface** out)
        {
            if (!source || !out || !unity)
                return false;
            ComPtr<ID3D12CommandQueue> queue;
            ComPtr<ID3D12Device> device;
            if (FAILED(source->QueryInterface(IID_PPV_ARGS(queue.GetAddressOf())))
                || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT
                || FAILED(queue->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))))
                return false;

            std::lock_guard lock(activeLock);
            if (activeSwapChain)
                return false;
            const uint64_t version = api.Version(device.Get(), createType, "3.1.7");
            if (!version)
            {
                availability = Availability::ProviderUnavailable;
                log("[FrameGeneration] AMD DirectX 12 swapchain provider 3.1.7 is unavailable", true);
                return false;
            }

            ffxOverrideVersion select{ { FFX_API_DESC_TYPE_OVERRIDE_VERSION }, version };
            ffxCreateContextDescFrameGenerationSwapChainVersionDX12 abi{
                { FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12, &select.header },
                FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION };
            ComPtr<IDXGISwapChain4> chain;
            desc.header = { createType, &abi.header };
            desc.dxgiFactory = factory;
            desc.gameQueue = queue.Get();
            desc.swapchain = chain.GetAddressOf();
            ffxContext context{};
            const auto result = api.create(&context, &desc.header, nullptr);
            if (result != FFX_API_RETURN_OK || !chain)
            {
                if (context)
                    api.destroy(&context, nullptr);
                availability = Availability::PresentationUnavailable;
                trace("swapchain_provider_create", nullptr, 0, version, result);
                return false;
            }

            auto* wrapper = new (std::nothrow) SwapChain(std::move(chain), std::move(queue), std::move(device), context);
            if (!wrapper)
            {
                api.destroy(&context, nullptr);
                availability = Availability::PresentationUnavailable;
                return false;
            }
            activeSwapChain = wrapper;
            *out = wrapper;
            trace("swapchain_proxy", wrapper, 0, version, result);
            log(("[FrameGeneration] DirectX 12 swapchain provider " + api.ContextName(&context)).c_str(), false);
            return true;
        }

        class Factory final : public IDXGIFactory7
        {
        public:
            explicit Factory(ComPtr<IDXGIFactory7> factory) : inner(std::move(factory)) {}

            static bool Supports(REFIID iid)
            {
                return HasInterface<IUnknown, IDXGIObject, IDXGIFactory, IDXGIFactory1, IDXGIFactory2,
                    IDXGIFactory3, IDXGIFactory4, IDXGIFactory5, IDXGIFactory6, IDXGIFactory7>(iid);
            }

            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override
            {
                if (!object)
                    return E_POINTER;
                if (!Supports(iid))
                    return inner->QueryInterface(iid, object);
                *object = static_cast<IDXGIFactory7*>(this);
                AddRef();
                return S_OK;
            }

            ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
            ULONG STDMETHODCALLTYPE Release() override
            {
                const ULONG remaining = --refs;
                if (!remaining)
                    delete this;
                return remaining;
            }

            HRESULT STDMETHODCALLTYPE CreateSwapChain(IUnknown* device, DXGI_SWAP_CHAIN_DESC* input, IDXGISwapChain** out) override
            {
                if (input && IsPresentable(input->BufferDesc.Format) && SupportsWindow(input->OutputWindow, input->SwapEffect, input->SampleDesc.Count))
                {
                    DXGI_SWAP_CHAIN_DESC copy = *input;
                    ffxCreateContextDescFrameGenerationSwapChainNewDX12 desc{};
                    desc.desc = &copy;
                    if (CreateProxy(inner.Get(), device, desc, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12, out))
                        return S_OK;
                }
                return inner->CreateSwapChain(device, input, out);
            }

            HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(IUnknown* device, HWND window, const DXGI_SWAP_CHAIN_DESC1* input,
                const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* restrictOutput, IDXGISwapChain1** out) override
            {
                if (input && !restrictOutput && !input->Stereo && IsPresentable(input->Format)
                    && SupportsWindow(window, input->SwapEffect, input->SampleDesc.Count))
                {
                    DXGI_SWAP_CHAIN_DESC1 copy = *input;
                    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreenCopy{};
                    ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 desc{};
                    desc.hwnd = window;
                    desc.desc = &copy;
                    if (fullscreen)
                    {
                        fullscreenCopy = *fullscreen;
                        desc.fullscreenDesc = &fullscreenCopy;
                    }
                    if (CreateProxy(inner.Get(), device, desc, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12, out))
                        return S_OK;
                }
                return inner->CreateSwapChainForHwnd(device, window, input, fullscreen, restrictOutput, out);
            }

            FORWARD_OBJECT
            FORWARD(HRESULT, EnumAdapters, (UINT n, IDXGIAdapter** adapter), (n, adapter))
            FORWARD(HRESULT, MakeWindowAssociation, (HWND window, UINT flags), (window, flags))
            FORWARD(HRESULT, GetWindowAssociation, (HWND* window), (window))
            FORWARD(HRESULT, CreateSoftwareAdapter, (HMODULE module, IDXGIAdapter** adapter), (module, adapter))
            FORWARD(HRESULT, EnumAdapters1, (UINT n, IDXGIAdapter1** adapter), (n, adapter))
            FORWARD(BOOL, IsCurrent, (), ())
            FORWARD(BOOL, IsWindowedStereoEnabled, (), ())
            FORWARD(HRESULT, CreateSwapChainForCoreWindow, (IUnknown* device, IUnknown* window, const DXGI_SWAP_CHAIN_DESC1* desc,
                IDXGIOutput* restrictOutput, IDXGISwapChain1** out), (device, window, desc, restrictOutput, out))
            FORWARD(HRESULT, GetSharedResourceAdapterLuid, (HANDLE resource, LUID* luid), (resource, luid))
            FORWARD(HRESULT, RegisterStereoStatusWindow, (HWND window, UINT message, DWORD* cookie), (window, message, cookie))
            FORWARD(HRESULT, RegisterStereoStatusEvent, (HANDLE event, DWORD* cookie), (event, cookie))
            FORWARD(void, UnregisterStereoStatus, (DWORD cookie), (cookie))
            FORWARD(HRESULT, RegisterOcclusionStatusWindow, (HWND window, UINT message, DWORD* cookie), (window, message, cookie))
            FORWARD(HRESULT, RegisterOcclusionStatusEvent, (HANDLE event, DWORD* cookie), (event, cookie))
            FORWARD(void, UnregisterOcclusionStatus, (DWORD cookie), (cookie))
            FORWARD(HRESULT, CreateSwapChainForComposition, (IUnknown* device, const DXGI_SWAP_CHAIN_DESC1* desc,
                IDXGIOutput* restrictOutput, IDXGISwapChain1** out), (device, desc, restrictOutput, out))
            FORWARD(UINT, GetCreationFlags, (), ())
            FORWARD(HRESULT, EnumAdapterByLuid, (LUID luid, REFIID iid, void** adapter), (luid, iid, adapter))
            FORWARD(HRESULT, EnumWarpAdapter, (REFIID iid, void** adapter), (iid, adapter))
            FORWARD(HRESULT, CheckFeatureSupport, (DXGI_FEATURE feature, void* data, UINT bytes), (feature, data, bytes))
            FORWARD(HRESULT, EnumAdapterByGpuPreference, (UINT n, DXGI_GPU_PREFERENCE pref, REFIID iid, void** adapter), (n, pref, iid, adapter))
            FORWARD(HRESULT, RegisterAdaptersChangedEvent, (HANDLE event, DWORD* cookie), (event, cookie))
            FORWARD(HRESULT, UnregisterAdaptersChangedEvent, (DWORD cookie), (cookie))

        private:
            std::atomic<ULONG> refs{ 1 };
            ComPtr<IDXGIFactory7> inner;

            static bool SupportsWindow(HWND window, DXGI_SWAP_EFFECT swapEffect, UINT samples)
            {
                DWORD process{};
                GetWindowThreadProcessId(window, &process);
                return process == GetCurrentProcessId() && samples == 1
                    && (swapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD || swapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL);
            }
        };

#undef FORWARD_OBJECT
#undef FORWARD

        using CreateFactory = HRESULT (WINAPI*)(REFIID, void**);
        using CreateFactory2 = HRESULT (WINAPI*)(UINT, REFIID, void**);
        CreateFactory originalFactory;
        CreateFactory originalFactory1;
        CreateFactory2 originalFactory2;

        HRESULT WrapFactory(HRESULT result, REFIID iid, void** object)
        {
            if (FAILED(result) || !object || !*object || !Factory::Supports(iid))
                return result;

            auto* original = static_cast<IUnknown*>(*object);
            ComPtr<IDXGIFactory7> factory;
            if (FAILED(original->QueryInterface(IID_PPV_ARGS(factory.GetAddressOf()))))
                return result;

            auto* wrapper = new (std::nothrow) Factory(std::move(factory));
            if (wrapper)
            {
                *object = static_cast<IDXGIFactory7*>(wrapper);
                original->Release();
            }
            return result;
        }

        HRESULT WINAPI HookCreateFactory(REFIID iid, void** object)
        {
            return WrapFactory(originalFactory(iid, object), iid, object);
        }

        HRESULT WINAPI HookCreateFactory1(REFIID iid, void** object)
        {
            return WrapFactory(originalFactory1(iid, object), iid, object);
        }

        HRESULT WINAPI HookCreateFactory2(UINT flags, REFIID iid, void** object)
        {
            return WrapFactory(originalFactory2(flags, iid, object), iid, object);
        }

        struct ImportHook
        {
            void** slot{};
            void* original{};
            void* replacement{};
        };

        std::array<ImportHook, 3> hooks;

        bool ExchangeImport(void** slot, void* expected, void* replacement)
        {
            DWORD protection{};
            if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection))
                return false;
            const bool exchanged = InterlockedCompareExchangePointer(slot, replacement, expected) == expected;
            DWORD unused{};
            VirtualProtect(slot, sizeof(*slot), protection, &unused);
            return exchanged;
        }

        bool InstallFactoryHooks()
        {
            // Unity publishes its DirectX 12 swapchain after creation. Substitute it at UnityPlayer's DXGI factory
            // imports so the engine owns the AMD-backed swapchain from the start.
            const auto base = reinterpret_cast<std::byte*>(GetModuleHandleW(L"UnityPlayer.dll"));
            if (!base)
                return false;
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
            if (dos->e_magic != IMAGE_DOS_SIGNATURE)
                return false;
            const auto* pe = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
            if (pe->Signature != IMAGE_NT_SIGNATURE || pe->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
                return false;
            const auto& imports = pe->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
            if (!imports.VirtualAddress)
                return false;

            const auto* module = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + imports.VirtualAddress);
            for (; module->Name; ++module)
            {
                if (_stricmp(reinterpret_cast<const char*>(base + module->Name), "dxgi.dll") != 0 || !module->OriginalFirstThunk)
                    continue;

                const HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
                if (!dxgi)
                    return false;
                auto* names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + module->OriginalFirstThunk);
                auto** slots = reinterpret_cast<void**>(base + module->FirstThunk);
                for (; names->u1.AddressOfData; ++names, ++slots)
                {
                    if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal))
                        continue;
                    const auto* name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData)->Name;
                    if (std::strcmp(name, "CreateDXGIFactory") == 0)
                    {
                        originalFactory = reinterpret_cast<CreateFactory>(GetProcAddress(dxgi, name));
                        hooks[0] = { slots, reinterpret_cast<void*>(originalFactory), reinterpret_cast<void*>(&HookCreateFactory) };
                    }
                    else if (std::strcmp(name, "CreateDXGIFactory1") == 0)
                    {
                        originalFactory1 = reinterpret_cast<CreateFactory>(GetProcAddress(dxgi, name));
                        hooks[1] = { slots, reinterpret_cast<void*>(originalFactory1), reinterpret_cast<void*>(&HookCreateFactory1) };
                    }
                    else if (std::strcmp(name, "CreateDXGIFactory2") == 0)
                    {
                        originalFactory2 = reinterpret_cast<CreateFactory2>(GetProcAddress(dxgi, name));
                        hooks[2] = { slots, reinterpret_cast<void*>(originalFactory2), reinterpret_cast<void*>(&HookCreateFactory2) };
                    }
                }
                break;
            }

            bool installed = false;
            for (auto& hook : hooks)
            {
                if (hook.slot && hook.original && ExchangeImport(hook.slot, hook.original, hook.replacement))
                    installed = true;
                else
                    hook = {};
            }
            return installed;
        }
    }

    void Install(IUnityInterfaces* interfaces, bool generate, int64_t frequency, LogFn logger, TraceFn diagnostics)
    {
        log = logger;
        trace = diagnostics;
        qpcFrequency = frequency;
        if (!generate)
            return;

        unity = UNITY_GET_INTERFACE(interfaces, IUnityGraphicsD3D12v8);
        if (!unity)
        {
            availability = Availability::DeviceUnsupported;
            return;
        }
        if (!api.Load(L"amd_fidelityfx_framegeneration_dx12.dll", L"amd_fidelityfx_loader_dx12.dll"))
        {
            availability = Availability::ProviderUnavailable;
            return;
        }

        hookInstalled = InstallFactoryHooks();
        if (!hookInstalled)
            availability = Availability::PresentationUnavailable;
    }

    void Initialize()
    {
        if (!hookInstalled)
            return;

        UnityD3D12PluginEventConfig config{};
        config.graphicsQueueAccess = kUnityD3D12GraphicsQueueAccess_DontCare;
        config.flags = kUnityD3D12EventConfigFlag_FlushCommandBuffers | kUnityD3D12EventConfigFlag_SyncWorkerThreads
            | kUnityD3D12EventConfigFlag_ModifiesCommandBuffersState;
        unity->ConfigureEvent(PrepareEvent, &config);
        graphicsReady = true;
    }

    void Shutdown() { graphicsReady = false; }

    void Uninstall()
    {
        Shutdown();
        for (const auto& hook : hooks)
        {
            if (hook.slot)
                ExchangeImport(hook.slot, hook.replacement, hook.original);
        }
        ReapRetiredEffects();
        std::scoped_lock lock(activeLock, retirementLock);
        // If Unity shut down before signaling its last fence, leave those resources to process teardown.
        if (api.module && !activeSwapChain && !retiredEffects)
            FreeLibrary(api.module);
    }

    bool CanCapture() { return graphicsReady && captureReady; }

    Availability Status()
    {
        const auto status = availability.load();
        if (status == Availability::Initializing && graphicsReady)
            return Availability::PresentationUnavailable;
        return status;
    }

    void Prepare(const FrameData& frame)
    {
        ReapRetiredEffects();
        std::lock_guard lock(activeLock);
        if (activeSwapChain)
            activeSwapChain->Prepare(frame);
    }
}
