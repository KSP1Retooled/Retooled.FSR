cmake_minimum_required(VERSION 3.24)
project(RetooledFSR LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

# The plugin only uses the Vulkan headers, because Unity provides the Vulkan loader at runtime. The headers come from
# the Vulkan SDK, or from a checkout of KhronosGroup/Vulkan-Headers. For a checkout, pass its include folder as
# Vulkan_INCLUDE_DIR.
find_path(Vulkan_INCLUDE_DIR vulkan/vulkan.h HINTS "$ENV{VULKAN_SDK}/Include" REQUIRED)

# The FSR DLLs are loaded at runtime, so only the SDK's headers are needed here. The headers include each other by
# relative path, so the fidelityfx folder keeps the SDK's layout.
add_library(FsrCore STATIC src/Fsr.cpp src/FsrD3D12.cpp src/FsrVulkan.cpp src/Sidecar.cpp)
target_include_directories(FsrCore PUBLIC src ${Vulkan_INCLUDE_DIR} PRIVATE fidelityfx)
target_compile_definitions(FsrCore PUBLIC VK_NO_PROTOTYPES PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)

add_library(RetooledFSR SHARED src/Plugin.cpp src/VulkanDevice.cpp src/VulkanSetup.cpp)
target_include_directories(RetooledFSR PRIVATE unity)
target_compile_definitions(RetooledFSR PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(RetooledFSR PRIVATE FsrCore)
set_target_properties(RetooledFSR PROPERTIES OUTPUT_NAME Retooled.FSR.Native)

# Frame generation is a plugin of its own: it has to replace Unity's swapchain, so it loads before the graphics device
# exists, and it loads AMD's frame-generation DLLs only when the player's settings turn it on.
add_library(RetooledFrameGeneration SHARED src/FrameGeneration.cpp src/FrameGenerationD3D12.cpp)
target_include_directories(RetooledFrameGeneration PRIVATE src unity fidelityfx ${Vulkan_INCLUDE_DIR})
target_link_libraries(RetooledFrameGeneration PRIVATE shell32 dxguid)
set_target_properties(RetooledFrameGeneration PROPERTIES OUTPUT_NAME Retooled.FrameGeneration.Native)

# Runs the same code on a separate device, without Unity. See test/Harness.cpp.
add_executable(FsrHarness test/Harness.cpp)
target_compile_definitions(FsrHarness PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(FsrHarness PRIVATE FsrCore d3d11 d3d12 dxgi)
