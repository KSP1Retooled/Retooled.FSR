#pragma once

#include "Fsr.h"

struct IUnityInterfaces;

// Asks Unity to create its Vulkan instance and device through this plugin. The plugin then turns on the device
// features that FSR uses, if the GPU has them. FSR 3.1 runs without them, but FSR 4 needs cooperative matrices and
// 8-bit floats. Call it from UnityPluginLoad. It only works if Unity hasn't created the device yet, so the plugin must
// load on startup. On other graphics APIs, Unity never calls the hook.
void InterceptVulkanInitialization(IUnityInterfaces* interfaces, fsr::LogFunction* log);
