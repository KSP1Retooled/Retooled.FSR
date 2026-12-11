#pragma once

#include <array>
#include <cfloat>
#include <cstring>
#include <string>
#include <windows.h>

#include "FrameData.h"
#include "framegeneration/include/ffx_framegeneration.h"

namespace retooled::fg
{
    struct Provider
    {
        HMODULE module{};
        PfnFfxCreateContext create{};
        PfnFfxDestroyContext destroy{};
        PfnFfxConfigure configure{};
        PfnFfxQuery query{};
        PfnFfxDispatch dispatch{};

        bool Load(const wchar_t* effectName, const wchar_t* loaderName)
        {
            // Both DLLs come from the Player's plugin directory, independently of its working directory.
            static int moduleAnchor;
            HMODULE owner{};
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&moduleAnchor), &owner))
                return false;

            std::wstring folder(32768, L'\0');
            const auto length = GetModuleFileNameW(owner, folder.data(), static_cast<DWORD>(folder.size()));
            if (!length || length >= folder.size())
                return false;
            folder.resize(length);
            folder.resize(folder.find_last_of(L"\\/") + 1);
            if (GetFileAttributesW((folder + effectName).c_str()) == INVALID_FILE_ATTRIBUTES)
                return false;

            module = LoadLibraryExW((folder + loaderName).c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!module)
                return false;

            create = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(module, "ffxCreateContext"));
            destroy = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(module, "ffxDestroyContext"));
            configure = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(module, "ffxConfigure"));
            query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(module, "ffxQuery"));
            dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(module, "ffxDispatch"));
            return create && destroy && configure && query && dispatch;
        }

        uint64_t Version(void* device, uint64_t createType, const char* wanted) const
        {
            std::array<uint64_t, 16> ids{};
            std::array<const char*, 16> names{};
            uint64_t count = ids.size();
            ffxQueryDescGetVersions versions{};
            versions.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
            versions.createDescType = createType;
            versions.device = device;
            versions.outputCount = &count;
            versions.versionIds = ids.data();
            versions.versionNames = names.data();
            if (query(nullptr, &versions.header) != FFX_API_RETURN_OK || count > ids.size())
                return 0;

            for (uint64_t i = 0; i < count; ++i)
            {
                if (names[i] && std::strstr(names[i], wanted))
                    return ids[i];
            }
            return 0;
        }

        std::string ContextName(ffxContext* context) const
        {
            ffxQueryGetProviderVersion version{};
            version.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
            return query(context, &version.header) == FFX_API_RETURN_OK && version.versionName
                ? version.versionName : "";
        }
    };

    inline ffxDispatchDescFrameGenerationPrepareV2 PrepareFrame(const FrameData& frame, void* commands,
        double delta, bool reset)
    {
        ffxDispatchDescFrameGenerationPrepareV2 prepare{};
        prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
        prepare.frameID = frame.id;
        prepare.commandList = commands;
        prepare.renderSize = { static_cast<uint32_t>(frame.renderWidth), static_cast<uint32_t>(frame.renderHeight) };
        prepare.jitterOffset = { frame.jitterX, frame.jitterY };
        prepare.motionVectorScale = { -static_cast<float>(frame.renderWidth), -static_cast<float>(frame.renderHeight) };
        prepare.frameTimeDelta = reset ? 16.6667f : static_cast<float>(delta);
        prepare.reset = reset;
        prepare.cameraNear = frame.nearPlane;
        prepare.cameraFar = FLT_MAX;
        prepare.cameraFovAngleVertical = frame.fovY;
        prepare.viewSpaceToMetersFactor = 1.0f;
        std::memcpy(prepare.cameraPosition, &frame.position, sizeof(Vec3));
        std::memcpy(prepare.cameraUp, &frame.up, sizeof(Vec3));
        std::memcpy(prepare.cameraRight, &frame.right, sizeof(Vec3));
        std::memcpy(prepare.cameraForward, &frame.forward, sizeof(Vec3));
        return prepare;
    }
}
