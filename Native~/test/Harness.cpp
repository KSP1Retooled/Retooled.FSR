// Runs FSR through Fsr.h on a device that this program creates, without Unity.
//
//     FsrHarness [d3d12|d3d11] [frames]
//
// It fills a color texture with a pattern, evaluates FSR at native resolution on it for a number of frames, and reads
// the output back. The exit code is zero when every step succeeded and the output is not blank. The FSR DLLs must be
// next to the executable.
//
// On d3d11 the textures are on a Direct3D 11 device, typeless as Unity makes them, and FSR runs through Sidecar.h.

#include <cfloat>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "Fsr.h"
#include "Sidecar.h"

using Microsoft::WRL::ComPtr;

namespace
{
    constexpr uint32_t Width = 1280;
    constexpr uint32_t Height = 720;

    // FfxApiCreateContextUpscaleFlags: inverted depth, an infinite far plane, debug checking and non-linear color.
    constexpr uint32_t ContextFlags = (1 << 3) | (1 << 4) | (1 << 7) | (1 << 8);

    // FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB.
    constexpr uint32_t FrameFlags = 1 << 1;

    // FSR's debug checking repeats its warnings every frame, so each message prints once. It always warns that there
    // is no exposure texture, which is right for an image whose values run from zero to one.
    void Log(int32_t type, const char* message)
    {
        static std::set<std::string> seen;
        if (seen.insert(message).second)
            std::printf("[fsr %s] %s\n", type == 0 ? "error" : "warn", message);
    }

    bool Check(const char* step, int32_t result)
    {
        std::printf("%s: %d\n", step, result);
        return result == fsr::Ok;
    }

    bool Check(const char* step, HRESULT result)
    {
        if (FAILED(result))
            std::printf("%s: HRESULT 0x%08lX\n", step, static_cast<unsigned long>(result));
        return SUCCEEDED(result);
    }

    void PrintVersions(void* device)
    {
        std::printf("versions offered:");
        for (const std::string& version : fsr::ListVersions(device, fsr::GraphicsApi::Direct3D12))
            std::printf(" %s", version.c_str());
        std::printf("\n");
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

    // Diagonal stripes, so that the image has edges for FSR to work on.
    std::vector<uint32_t> Pattern()
    {
        std::vector<uint32_t> pixels(Width * Height);
        for (uint32_t y = 0; y < Height; y++)
        {
            for (uint32_t x = 0; x < Width; x++)
                pixels[y * Width + x] = ((x + 2 * y) / 48) % 2 == 0 ? 0xFF2060E0u : 0xFFE0E0E0u;
        }
        return pixels;
    }

    fsr::Frame NewFrame(uint32_t index)
    {
        fsr::Frame frame{};
        frame.renderWidth = Width;
        frame.renderHeight = Height;
        frame.outputWidth = Width;
        frame.outputHeight = Height;
        frame.jitterX = Halton(index % 8 + 1, 2) - 0.5f;
        frame.jitterY = Halton(index % 8 + 1, 3) - 0.5f;
        frame.motionScaleX = 1.0f;
        frame.motionScaleY = 1.0f;
        frame.cameraNear = 0.1f;
        frame.cameraFar = FLT_MAX;
        frame.cameraFovY = 1.0f;
        frame.frameTime = 16.6f;
        frame.flags = FrameFlags;
        frame.reset = index == 0 ? 1 : 0;
        return frame;
    }

    bool CheckOutput(const uint8_t* data, size_t rowPitch)
    {
        uint64_t sum = 0;
        for (uint32_t y = 0; y < Height; y++)
        {
            const uint8_t* row = data + y * rowPitch;
            for (uint32_t x = 0; x < Width; x++)
                sum += row[x * 4] + row[x * 4 + 1] + row[x * 4 + 2];
        }
        double mean = static_cast<double>(sum) / (3.0 * Width * Height);
        std::printf("output mean: %.2f (the pattern's mean is about 171)\n", mean);
        return mean > 160.0 && mean < 180.0;
    }

    struct Queue
    {
        ComPtr<ID3D12Device> device;
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12Fence> fence;
        HANDLE fenceEvent = nullptr;
        uint64_t fenceValue = 0;

        bool Create()
        {
            D3D12_COMMAND_QUEUE_DESC description{};
            description.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            return Check("D3D12CreateDevice", D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))
                && Check("queue", device->CreateCommandQueue(&description, IID_PPV_ARGS(&queue)))
                && Check("allocator", device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
                && Check("list", device->CreateCommandList(
                    0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))
                && Check("fence", device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
        }

        // Runs the recorded commands, waits for the GPU, and opens the list again.
        bool Submit()
        {
            if (!Check("close", list->Close()))
                return false;
            ID3D12CommandList* lists[] = {list.Get()};
            queue->ExecuteCommandLists(1, lists);
            fenceValue++;
            queue->Signal(fence.Get(), fenceValue);
            fence->SetEventOnCompletion(fenceValue, fenceEvent);
            WaitForSingleObject(fenceEvent, INFINITE);
            return Check("device", device->GetDeviceRemovedReason())
                && Check("allocator reset", allocator->Reset())
                && Check("list reset", list->Reset(allocator.Get(), nullptr));
        }
    };

    bool Run(uint32_t frames)
    {
        Queue gpu;
        if (!gpu.Create())
            return false;

        D3D12_HEAP_PROPERTIES defaultHeap{D3D12_HEAP_TYPE_DEFAULT};
        auto create = [&](DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES resourceState,
                          ComPtr<ID3D12Resource>& texture)
        {
            D3D12_RESOURCE_DESC description{};
            description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            description.Width = Width;
            description.Height = Height;
            description.DepthOrArraySize = 1;
            description.MipLevels = 1;
            description.Format = format;
            description.SampleDesc.Count = 1;
            description.Flags = flags;
            return gpu.device->CreateCommittedResource(
                &defaultHeap, D3D12_HEAP_FLAG_NONE, &description, resourceState, nullptr, IID_PPV_ARGS(&texture));
        };

        // Depth and motion stay zero, which is a still image at the far plane.
        const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const D3D12_RESOURCE_STATES write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        ComPtr<ID3D12Resource> color, depth, motion, output;
        if (!Check("color", create(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, color))
            || !Check("depth", create(DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, read, depth))
            || !Check("motion", create(DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE, read, motion))
            || !Check("output", create(
                DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, write, output)))
            return false;

        // One buffer layout serves the upload of the pattern and, later, the readback of the output.
        D3D12_RESOURCE_DESC colorDescription = color->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT64 bufferSize = 0;
        gpu.device->GetCopyableFootprints(&colorDescription, 0, 1, 0, &footprint, nullptr, nullptr, &bufferSize);
        D3D12_RESOURCE_DESC bufferDescription{};
        bufferDescription.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bufferDescription.Width = bufferSize;
        bufferDescription.Height = 1;
        bufferDescription.DepthOrArraySize = 1;
        bufferDescription.MipLevels = 1;
        bufferDescription.SampleDesc.Count = 1;
        bufferDescription.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES uploadHeap{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_HEAP_PROPERTIES readbackHeap{D3D12_HEAP_TYPE_READBACK};
        ComPtr<ID3D12Resource> upload, readback;
        if (!Check("upload buffer", gpu.device->CreateCommittedResource(
                &uploadHeap, D3D12_HEAP_FLAG_NONE, &bufferDescription, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                IID_PPV_ARGS(&upload)))
            || !Check("readback buffer", gpu.device->CreateCommittedResource(
                &readbackHeap, D3D12_HEAP_FLAG_NONE, &bufferDescription, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                IID_PPV_ARGS(&readback))))
            return false;

        std::vector<uint32_t> pattern = Pattern();
        uint8_t* mapped = nullptr;
        if (!Check("map upload", upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped))))
            return false;
        for (uint32_t y = 0; y < Height; y++)
            std::memcpy(mapped + footprint.Offset + y * footprint.Footprint.RowPitch, &pattern[y * Width], Width * 4);
        upload->Unmap(0, nullptr);

        auto transition = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
        {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = resource;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = before;
            barrier.Transition.StateAfter = after;
            gpu.list->ResourceBarrier(1, &barrier);
        };

        D3D12_TEXTURE_COPY_LOCATION texture{};
        texture.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION buffer{};
        buffer.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        buffer.PlacedFootprint = footprint;

        texture.pResource = color.Get();
        buffer.pResource = upload.Get();
        gpu.list->CopyTextureRegion(&texture, 0, 0, 0, &buffer, nullptr);
        transition(color.Get(), D3D12_RESOURCE_STATE_COPY_DEST, read);
        if (!gpu.Submit())
            return false;

        fsr::SetLog(Log);
        fsr::Options options{Width, Height, Width, Height, ContextFlags};
        void* upscaler = nullptr;
        int32_t created = fsr::Create(gpu.device.Get(), fsr::GraphicsApi::Direct3D12, options, &upscaler);
        PrintVersions(gpu.device.Get());
        if (!Check("create", created))
            return false;

        fsr::Info info = fsr::Describe(upscaler);
        std::printf("version: %s\n", info.version);
        std::printf("video memory: %.1f MB\n", static_cast<double>(info.videoMemory) / (1024.0 * 1024.0));

        for (uint32_t i = 0; i < frames; i++)
        {
            fsr::Frame frame = NewFrame(i);
            frame.color = color.Get();
            frame.depth = depth.Get();
            frame.motion = motion.Get();
            frame.output = output.Get();
            int32_t evaluated = fsr::Evaluate(upscaler, frame, gpu.list.Get());
            bool submitted = gpu.Submit();
            if (i == 0 || evaluated != fsr::Ok)
                std::printf("frame %u: evaluate %d\n", i, evaluated);
            if (evaluated != fsr::Ok || !submitted)
                return false;
        }

        // The readback also proves that FSR returned the output in the state it was given in.
        transition(output.Get(), write, D3D12_RESOURCE_STATE_COPY_SOURCE);
        texture.pResource = output.Get();
        buffer.pResource = readback.Get();
        gpu.list->CopyTextureRegion(&buffer, 0, 0, 0, &texture, nullptr);
        if (!gpu.Submit() || !Check("map readback", readback->Map(0, nullptr, reinterpret_cast<void**>(&mapped))))
            return false;
        bool written = CheckOutput(mapped + footprint.Offset, footprint.Footprint.RowPitch);
        readback->Unmap(0, nullptr);

        // Every submit waited for the GPU, so nothing still uses the upscaler's textures.
        return Check("destroy", fsr::Destroy(upscaler)) && written;
    }

    bool RunD3D11(uint32_t frames)
    {
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        if (!Check("D3D11CreateDevice", D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels,
                2, D3D11_SDK_VERSION, &device, nullptr, &context)))
            return false;

        // Depth and motion stay zero, which is a still image at the far plane.
        std::vector<uint32_t> pattern = Pattern();
        std::vector<uint32_t> zeros(Width * Height);
        auto create = [&](DXGI_FORMAT format, UINT bind, const void* pixels, ComPtr<ID3D11Texture2D>& texture)
        {
            D3D11_TEXTURE2D_DESC description{};
            description.Width = Width;
            description.Height = Height;
            description.MipLevels = 1;
            description.ArraySize = 1;
            description.Format = format;
            description.SampleDesc.Count = 1;
            description.Usage = D3D11_USAGE_DEFAULT;
            description.BindFlags = bind;
            D3D11_SUBRESOURCE_DATA data{pixels, Width * 4, 0};
            return device->CreateTexture2D(&description, &data, &texture);
        };

        const UINT read = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> color, depth, motion, output;
        if (!Check("color", create(DXGI_FORMAT_R8G8B8A8_TYPELESS, read, pattern.data(), color))
            || !Check("depth", create(DXGI_FORMAT_R32_TYPELESS, read, zeros.data(), depth))
            || !Check("motion", create(DXGI_FORMAT_R16G16_TYPELESS, read, zeros.data(), motion))
            || !Check("output", create(
                DXGI_FORMAT_R8G8B8A8_TYPELESS, read | D3D11_BIND_UNORDERED_ACCESS, zeros.data(), output)))
            return false;

        // The plugin queries the versions on a separate device, before any
        // upscaler or sidecar exists. The harness does the same here.
        ID3D12Device* bare = fsr::Sidecar::CreateDevice(device.Get());
        if (bare == nullptr)
        {
            std::printf("bare device: failed\n");
            return false;
        }
        std::printf("before any upscaler, ");
        PrintVersions(bare);
        bool offered = !fsr::ListVersions(bare, fsr::GraphicsApi::Direct3D12).empty();
        bare->Release();
        if (!offered)
            return false;

        std::unique_ptr<fsr::Sidecar> sidecar = fsr::Sidecar::Create(device.Get());
        std::printf("sidecar: %s\n", sidecar != nullptr ? "created" : "failed");
        if (sidecar == nullptr)
            return false;

        fsr::SetLog(Log);
        fsr::Options options{Width, Height, Width, Height, ContextFlags};
        void* upscaler = nullptr;
        int32_t created = fsr::Create(sidecar->Device(), fsr::GraphicsApi::Direct3D12, options, &upscaler);
        PrintVersions(sidecar->Device());
        if (!Check("create", created))
            return false;

        fsr::Info info = fsr::Describe(upscaler);
        std::printf("version: %s\n", info.version);
        std::printf("video memory: %.1f MB\n", static_cast<double>(info.videoMemory) / (1024.0 * 1024.0));

        // The sidecar doesn't wait for the GPU, so the frames overlap as they would in a game.
        for (uint32_t i = 0; i < frames; i++)
        {
            fsr::Frame frame = NewFrame(i);
            frame.color = color.Get();
            frame.depth = depth.Get();
            frame.motion = motion.Get();
            frame.output = output.Get();
            int32_t evaluated = sidecar->Evaluate(upscaler, frame);
            if (i == 0 || evaluated != fsr::Ok)
                std::printf("frame %u: evaluate %d\n", i, evaluated);
            if (evaluated != fsr::Ok)
                return false;
        }

        D3D11_TEXTURE2D_DESC stagingDescription{};
        output->GetDesc(&stagingDescription);
        stagingDescription.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        stagingDescription.Usage = D3D11_USAGE_STAGING;
        stagingDescription.BindFlags = 0;
        stagingDescription.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        if (!Check("staging", device->CreateTexture2D(&stagingDescription, nullptr, &staging)))
            return false;

        // The copy waits on the GPU for the last evaluation, and the map waits on the CPU for the copy.
        context->CopyResource(staging.Get(), output.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (!Check("map readback", context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))
            || !Check("device", device->GetDeviceRemovedReason()))
            return false;
        bool written = CheckOutput(static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch);
        context->Unmap(staging.Get(), 0);

        sidecar->WaitForIdle();
        return Check("destroy", fsr::Destroy(upscaler)) && written;
    }
}

int main(int argc, char** argv)
{
    bool d3d11 = argc > 1 && std::strcmp(argv[1], "d3d11") == 0;
    uint32_t frames = argc > 2 ? static_cast<uint32_t>(std::atoi(argv[2])) : 16;
    bool passed = d3d11 ? RunD3D11(frames) : Run(frames);
    std::printf(passed ? "PASSED\n" : "FAILED\n");
    return passed ? 0 : 1;
}
