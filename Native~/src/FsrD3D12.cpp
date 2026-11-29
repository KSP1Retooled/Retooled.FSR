#include "FsrBackends.h"

#include <windows.h>
#include <d3d12.h>

#include "api/include/dx12/ffx_api_dx12.h"

namespace fsr::backends
{
    ffxReturnCode_t CreateD3D12(
        PfnFfxCreateContext create, ffxContext* context, ffxApiHeader* first, ffxApiHeader* last, void* device)
    {
        ffxCreateBackendDX12Desc backend{};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        backend.device = static_cast<ID3D12Device*>(device);
        last->pNext = &backend.header;
        return create(context, first, nullptr);
    }

    FfxApiResource ResourceD3D12(void* texture, uint32_t state)
    {
        return ffxApiGetResourceDX12(static_cast<ID3D12Resource*>(texture), state);
    }
}
