#pragma once

#include <cstddef>
#include <cstdint>

namespace retooled::fg
{
    constexpr int AbiVersion = 4;
    constexpr int PrepareEvent = 0x52544647;

    enum class Availability
    {
        Initializing, Ready, ProviderUnavailable, DeviceUnsupported, QueuesUnavailable,
        PresentationUnavailable, EffectUnavailable, RuntimeFailure,
    };

    // Windows x64 C ABI. Vec3 matches UnityEngine.Vector3 without padding.
    struct Vec3
    {
        float x, y, z;
    };

    struct FrameData
    {
        uint64_t id;
        int64_t qpc;
        void* color;
        void* depth;
        void* motion;
        int32_t renderWidth;
        int32_t renderHeight;
        float jitterX;
        float jitterY;
        float nearPlane;
        float fovY;
        Vec3 position;
        Vec3 up;
        Vec3 right;
        Vec3 forward;
        int32_t reset;
    };

    static_assert(sizeof(void*) == 8);
    static_assert(sizeof(Vec3) == 12);
    static_assert(sizeof(FrameData) == 120);
    static_assert(offsetof(FrameData, color) == 16);
    static_assert(offsetof(FrameData, renderWidth) == 40);
    static_assert(offsetof(FrameData, position) == 64);
    static_assert(offsetof(FrameData, reset) == 112);
}
