#include "Sidecar.h"

#include <cstdio>
#include <string>

#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include "api/include/ffx_api.h"

using Microsoft::WRL::ComPtr;

namespace
{
    // Command allocators in flight. Before reusing one, the CPU waits for the GPU to finish the commands in it.
    constexpr int FramesInFlight = 3;

    const D3D12_RESOURCE_STATES Read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES Write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    // Unity creates its render textures typeless so that it can view them in
    // more than one format. FSR views each texture in the format that the
    // texture was created with, so the shared textures take the typed format
    // that a shader reads.
    DXGI_FORMAT Typed(DXGI_FORMAT format)
    {
        switch (format)
        {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
        default: return format;
        }
    }

    // A texture made on the Direct3D 11 device and opened on the Direct3D 12 device.
    struct SharedTexture
    {
        ComPtr<ID3D11Texture2D> d3d11;
        ComPtr<ID3D12Resource> d3d12;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        UINT width = 0;
        UINT height = 0;
    };

    class SidecarD3D12 final : public fsr::Sidecar
    {
    public:
        SidecarD3D12(ComPtr<ID3D11Device5> device11, ComPtr<ID3D11DeviceContext4> context11, ComPtr<ID3D12Device> device12)
            : device11(std::move(device11)), context11(std::move(context11)), device12(std::move(device12))
        {
        }

        ~SidecarD3D12() override
        {
            WaitForIdle();
            if (completion != nullptr)
                CloseHandle(completion);
        }

        bool Prepare()
        {
            D3D12_COMMAND_QUEUE_DESC queueDesc{};
            queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            if (FAILED(device12->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))))
                return false;
            for (Slot& slot : slots)
            {
                if (FAILED(device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator))))
                    return false;
            }
            if (FAILED(device12->CreateCommandList(
                    0, D3D12_COMMAND_LIST_TYPE_DIRECT, slots[0].allocator.Get(), nullptr, IID_PPV_ARGS(&commands))))
                return false;
            commands->Close();

            HANDLE shared = nullptr;
            if (FAILED(device12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence12)))
                || FAILED(device12->CreateSharedHandle(fence12.Get(), nullptr, GENERIC_ALL, nullptr, &shared)))
                return false;
            HRESULT opened = device11->OpenSharedFence(shared, IID_PPV_ARGS(&fence11));
            CloseHandle(shared);
            completion = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            return SUCCEEDED(opened) && completion != nullptr;
        }

        ID3D12Device* Device() const override { return device12.Get(); }

        uint64_t Submitted() const override { return submitted; }

        uint64_t Completed() const override { return fence12->GetCompletedValue(); }

        int32_t Evaluate(void* upscaler, const fsr::Frame& frame) override
        {
            auto* color = static_cast<ID3D11Texture2D*>(frame.color);
            auto* depth = static_cast<ID3D11Texture2D*>(frame.depth);
            auto* motion = static_cast<ID3D11Texture2D*>(frame.motion);
            auto* output = static_cast<ID3D11Texture2D*>(frame.output);
            if (!Match(sharedColor, color, false) || !Match(sharedDepth, depth, false)
                || !Match(sharedMotion, motion, false) || !Match(sharedOutput, output, true))
                return FFX_API_RETURN_ERROR_RUNTIME_ERROR;

            // The flush submits the copies and the signal, so the Direct3D 12 queue can start before Direct3D 11
            // submits the rest of the frame.
            context11->CopyResource(sharedColor.d3d11.Get(), color);
            context11->CopyResource(sharedDepth.d3d11.Get(), depth);
            context11->CopyResource(sharedMotion.d3d11.Get(), motion);
            uint64_t inputsReady = ++fenceValue;
            context11->Signal(fence11.Get(), inputsReady);
            context11->Flush();

            Slot& slot = slots[slotIndex];
            slotIndex = (slotIndex + 1) % FramesInFlight;
            WaitForValue(slot.done);
            slot.allocator->Reset();
            commands->Reset(slot.allocator.Get(), nullptr);

            // Shared textures start each evaluation in the common state, which is where the other device left them.
            Transition(sharedColor, D3D12_RESOURCE_STATE_COMMON, Read);
            Transition(sharedDepth, D3D12_RESOURCE_STATE_COMMON, Read);
            Transition(sharedMotion, D3D12_RESOURCE_STATE_COMMON, Read);
            Transition(sharedOutput, D3D12_RESOURCE_STATE_COMMON, Write);

            fsr::Frame shared = frame;
            shared.color = sharedColor.d3d12.Get();
            shared.depth = sharedDepth.d3d12.Get();
            shared.motion = sharedMotion.d3d12.Get();
            shared.output = sharedOutput.d3d12.Get();
            int32_t result = fsr::Evaluate(upscaler, shared, commands.Get());

            Transition(sharedColor, Read, D3D12_RESOURCE_STATE_COMMON);
            Transition(sharedDepth, Read, D3D12_RESOURCE_STATE_COMMON);
            Transition(sharedMotion, Read, D3D12_RESOURCE_STATE_COMMON);
            Transition(sharedOutput, Write, D3D12_RESOURCE_STATE_COMMON);
            commands->Close();

            queue->Wait(fence12.Get(), inputsReady);
            ID3D12CommandList* lists[] = {commands.Get()};
            queue->ExecuteCommandLists(1, lists);
            uint64_t outputReady = ++fenceValue;
            queue->Signal(fence12.Get(), outputReady);
            slot.done = outputReady;
            submitted = outputReady;

            context11->Wait(fence11.Get(), outputReady);
            context11->CopyResource(output, sharedOutput.d3d11.Get());
            return result;
        }

        void WaitForIdle() override
        {
            if (queue == nullptr || fence12 == nullptr)
                return;
            uint64_t value = ++fenceValue;
            queue->Signal(fence12.Get(), value);
            WaitForValue(value);
        }

    private:
        struct Slot
        {
            ComPtr<ID3D12CommandAllocator> allocator;
            uint64_t done = 0;
        };

        // Makes the shared texture match the source in size and format, creating it again if needed.
        bool Match(SharedTexture& shared, ID3D11Texture2D* source, bool unorderedAccess)
        {
            if (source == nullptr)
                return false;

            D3D11_TEXTURE2D_DESC desc{};
            source->GetDesc(&desc);
            DXGI_FORMAT format = Typed(desc.Format);
            if (shared.d3d11 != nullptr && shared.format == format && shared.width == desc.Width
                && shared.height == desc.Height)
                return true;

            WaitForIdle();
            shared = {};

            // Direct3D 11 refuses to open textures that Direct3D 12 shares, so the texture is made on Direct3D 11 and
            // opened on Direct3D 12. The fences order the two devices' work, so no keyed mutex is needed.
            D3D11_TEXTURE2D_DESC create{};
            create.Width = desc.Width;
            create.Height = desc.Height;
            create.MipLevels = 1;
            create.ArraySize = 1;
            create.Format = format;
            create.SampleDesc.Count = 1;
            create.Usage = D3D11_USAGE_DEFAULT;
            create.BindFlags = D3D11_BIND_SHADER_RESOURCE | (unorderedAccess ? D3D11_BIND_UNORDERED_ACCESS : 0);
            create.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
            HRESULT created = device11->CreateTexture2D(&create, nullptr, &shared.d3d11);
            if (FAILED(created))
                return Report("create a shared texture", created, format);

            ComPtr<IDXGIResource1> resource;
            HANDLE handle = nullptr;
            HRESULT handled = shared.d3d11.As(&resource);
            if (SUCCEEDED(handled))
                handled = resource->CreateSharedHandle(
                    nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle);
            if (FAILED(handled))
                return Report("share a texture", handled, format);
            HRESULT opened = device12->OpenSharedHandle(handle, IID_PPV_ARGS(&shared.d3d12));
            CloseHandle(handle);
            if (FAILED(opened))
                return Report("open a shared texture on Direct3D 12", opened, format);

            shared.format = format;
            shared.width = desc.Width;
            shared.height = desc.Height;
            return true;
        }

        // Logs the first failure only, since the evaluation is tried again every frame.
        bool Report(const char* action, HRESULT result, DXGI_FORMAT format)
        {
            if (!reported)
            {
                char text[160];
                std::snprintf(text, sizeof(text), "cannot %s of format %d: HRESULT 0x%08lX", action,
                    static_cast<int>(format), static_cast<unsigned long>(result));
                fsr::LogError(text);
                reported = true;
            }
            return false;
        }

        void Transition(const SharedTexture& texture, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
        {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = texture.d3d12.Get();
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = before;
            barrier.Transition.StateAfter = after;
            commands->ResourceBarrier(1, &barrier);
        }

        void WaitForValue(uint64_t value)
        {
            if (value == 0 || fence12->GetCompletedValue() >= value)
                return;
            fence12->SetEventOnCompletion(value, completion);
            WaitForSingleObject(completion, INFINITE);
        }

        ComPtr<ID3D11Device5> device11;
        ComPtr<ID3D11DeviceContext4> context11;
        ComPtr<ID3D12Device> device12;
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<ID3D12GraphicsCommandList> commands;
        ComPtr<ID3D12Fence> fence12;
        ComPtr<ID3D11Fence> fence11;
        HANDLE completion = nullptr;
        uint64_t fenceValue = 0;
        uint64_t submitted = 0;
        Slot slots[FramesInFlight];
        int slotIndex = 0;
        SharedTexture sharedColor;
        SharedTexture sharedDepth;
        SharedTexture sharedMotion;
        SharedTexture sharedOutput;
        bool reported = false;
    };

    // The Direct3D 12 device has to be on the Direct3D 11 device's adapter, so that the shared textures stay in that
    // GPU's memory.
    ComPtr<ID3D12Device> CreateDeviceOnAdapter(ID3D11Device* device11)
    {
        ComPtr<IDXGIDevice> dxgiDevice;
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(device11->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) || FAILED(dxgiDevice->GetAdapter(&adapter)))
            return nullptr;

        // d3d12.dll loads only here, so the module still loads where Direct3D 12 is missing.
        HMODULE d3d12 = LoadLibraryW(L"d3d12.dll");
        auto create = d3d12 != nullptr
            ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(d3d12, "D3D12CreateDevice"))
            : nullptr;
        ComPtr<ID3D12Device> device12;
        if (create == nullptr || FAILED(create(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device12))))
            return nullptr;
        return device12;
    }
}

namespace fsr
{
    std::unique_ptr<Sidecar> Sidecar::Create(ID3D11Device* device)
    {
        ComPtr<ID3D11Device5> device11;
        ComPtr<ID3D11DeviceContext> immediate;
        ComPtr<ID3D11DeviceContext4> context11;
        if (device == nullptr || FAILED(device->QueryInterface(IID_PPV_ARGS(&device11))))
            return nullptr;
        device11->GetImmediateContext(&immediate);
        if (FAILED(immediate.As(&context11)))
            return nullptr;

        ComPtr<ID3D12Device> device12 = CreateDeviceOnAdapter(device11.Get());
        if (device12 == nullptr)
            return nullptr;

        auto sidecar = std::make_unique<SidecarD3D12>(device11, context11, device12);
        if (!sidecar->Prepare())
            return nullptr;
        return sidecar;
    }

    ID3D12Device* Sidecar::CreateDevice(ID3D11Device* device)
    {
        if (device == nullptr)
            return nullptr;
        return CreateDeviceOnAdapter(device).Detach();
    }
}
