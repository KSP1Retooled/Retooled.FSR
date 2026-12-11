#pragma once

#include "FrameData.h"
#include "IUnityInterface.h"

namespace retooled::fg::d3d12
{
    using LogFn = void (*)(const char*, bool);
    using TraceFn = void (*)(const char*, const void*, uint64_t, uint64_t, int64_t);

    void Install(IUnityInterfaces* interfaces, bool generate, int64_t clockFrequency, LogFn log, TraceFn trace);
    void Initialize();
    void Shutdown();
    void Uninstall();
    bool CanCapture();
    Availability Status();
    void Prepare(const FrameData& frame);
}
