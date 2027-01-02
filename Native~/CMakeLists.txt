cmake_minimum_required(VERSION 3.24)
project(RetooledFSR LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(WIN32)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

# The plugin only uses the Vulkan headers, because Unity provides the Vulkan loader at runtime. The headers come from
# the Vulkan SDK, or from a checkout of KhronosGroup/Vulkan-Headers. For a checkout, pass its include folder as
# Vulkan_INCLUDE_DIR.
find_path(Vulkan_INCLUDE_DIR vulkan/vulkan.h HINTS "$ENV{VULKAN_SDK}/Include" "$ENV{VULKAN_SDK}/include" REQUIRED)

# The FSR libraries are loaded at runtime, so only the SDK's headers are needed here. The headers include each other by
# relative path, so the fidelityfx folder keeps the SDK's layout.
set(FSR_CORE_SOURCES src/Fsr.cpp src/FsrVulkan.cpp)
if(WIN32)
    list(APPEND FSR_CORE_SOURCES src/FsrD3D12.cpp src/Sidecar.cpp)
endif()

add_library(FsrCore STATIC ${FSR_CORE_SOURCES})
target_include_directories(FsrCore PUBLIC src ${Vulkan_INCLUDE_DIR} PRIVATE fidelityfx)
target_compile_definitions(FsrCore PUBLIC VK_NO_PROTOTYPES)
if(WIN32)
    target_compile_definitions(FsrCore PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
elseif(UNIX AND NOT APPLE)
    set_target_properties(FsrCore PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_VISIBILITY_PRESET hidden)
    target_compile_options(FsrCore PRIVATE -ffunction-sections -fdata-sections)
    target_link_libraries(FsrCore PUBLIC ${CMAKE_DL_LIBS} pthread)
endif()

add_library(RetooledFSR SHARED src/Plugin.cpp src/VulkanDevice.cpp src/VulkanSetup.cpp)
target_include_directories(RetooledFSR PRIVATE unity)
target_link_libraries(RetooledFSR PRIVATE FsrCore)
set_target_properties(RetooledFSR PROPERTIES OUTPUT_NAME Retooled.FSR.Native)
if(WIN32)
    target_compile_definitions(RetooledFSR PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
elseif(UNIX AND NOT APPLE)
    # Unity's Linux player expects no 'lib' prefix, does not load libstdc++, and requires clean symbol visibility.
    set_target_properties(RetooledFSR PROPERTIES PREFIX "" CXX_VISIBILITY_PRESET hidden)
    target_compile_options(RetooledFSR PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(RetooledFSR PRIVATE
        -static-libstdc++
        -Wl,--gc-sections
        -Wl,--exclude-libs,ALL
        -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/linux/plugin.version
        -Wl,-z,defs
    )
endif()

if(WIN32)
    # Frame generation is a plugin of its own: it has to replace Unity's swapchain, so it loads before the graphics
    # device exists, and it loads AMD's frame-generation DLLs only when the player's settings turn it on.
    add_library(RetooledFrameGeneration SHARED src/FrameGeneration.cpp src/FrameGenerationD3D12.cpp)
    target_include_directories(RetooledFrameGeneration PRIVATE src unity fidelityfx ${Vulkan_INCLUDE_DIR})
    target_link_libraries(RetooledFrameGeneration PRIVATE shell32 dxguid)
    set_target_properties(RetooledFrameGeneration PROPERTIES OUTPUT_NAME Retooled.FrameGeneration.Native)

    # Runs the same code on a separate device, without Unity. See test/Harness.cpp.
    add_executable(FsrHarness test/Harness.cpp)
    target_compile_definitions(FsrHarness PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(FsrHarness PRIVATE FsrCore d3d11 d3d12 dxgi)
elseif(UNIX AND NOT APPLE)
    # Runs the same code on a headless Vulkan device, without Unity. See test/HarnessVulkan.cpp.
    add_executable(FsrHarness test/HarnessVulkan.cpp)
    target_link_libraries(FsrHarness PRIVATE FsrCore ${CMAKE_DL_LIBS} pthread)

    # Optional MIT-licensed FSR 3.1.6 Vulkan upscaler shared library built from AMD FidelityFX SDK 2.4.0 source.
    # Pass -DFFX_SDK_DIR=<path/to/Kits/FidelityFX> and -DDXC_EXECUTABLE=<path/to/dxc> to build it alongside the plugin.
    set(FFX_SDK_DIR "" CACHE PATH "Path to AMD FidelityFX SDK v2.4.0 Kits/FidelityFX directory")
    set(DXC_EXECUTABLE "" CACHE FILEPATH "Path to Linux dxc binary for compiling FSR 3.1.6 HLSL shaders to SPIR-V")

    if(FFX_SDK_DIR)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        if(NOT DXC_EXECUTABLE)
            find_program(DXC_EXECUTABLE dxc REQUIRED)
        endif()

        set(FFX_STAGED_DIR "${CMAKE_CURRENT_BINARY_DIR}/ffx_sdk_staged")
        set(FFX_SHADERS_DIR "${CMAKE_CURRENT_BINARY_DIR}/ffx_fsr3_shaders")

        # Stage patched SDK sources at configure time so every source path exists for the build graph.
        execute_process(
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/linux/stage_sdk_sources.py"
                --sdk-dir "${FFX_SDK_DIR}"
                --out-dir "${FFX_STAGED_DIR}"
            RESULT_VARIABLE _stage_res
        )
        if(NOT _stage_res EQUAL 0)
            message(FATAL_ERROR "Failed to stage FidelityFX SDK sources from ${FFX_SDK_DIR}")
        endif()

        set(FFX_SHADER_STAMP "${FFX_SHADERS_DIR}/.stamp")
        file(GLOB FFX_FSR3_HLSL_FILES "${FFX_SDK_DIR}/upscalers/fsr3/internal/shaders/ffx_fsr3upscaler_*.hlsl")
        add_custom_command(
            OUTPUT "${FFX_SHADER_STAMP}"
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/linux/compile_fsr3_shaders.py"
                --sdk-dir "${FFX_SDK_DIR}"
                --dxc "${DXC_EXECUTABLE}"
                --out-dir "${FFX_SHADERS_DIR}"
            COMMAND "${CMAKE_COMMAND}" -E touch "${FFX_SHADER_STAMP}"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/linux/compile_fsr3_shaders.py" ${FFX_FSR3_HLSL_FILES}
            COMMENT "Compiling MIT FSR 3.1.6 HLSL shaders to Vulkan SPIR-V"
        )
        add_custom_target(Fsr3SpirvShaders DEPENDS "${FFX_SHADER_STAMP}")

        add_library(AmdFidelityFxUpscalerVk SHARED
            "${FFX_STAGED_DIR}/api/internal/ffx_api.cpp"
            "${FFX_STAGED_DIR}/api/internal/ffx_assert.cpp"
            "${FFX_STAGED_DIR}/api/internal/ffx_message.cpp"
            "${FFX_STAGED_DIR}/api/internal/ffx_object_management.cpp"
            "${FFX_STAGED_DIR}/api/internal/ffx_query_fallback.cpp"
            "${FFX_STAGED_DIR}/backend/vk/ffx_backends_vk.cpp"
            "${FFX_STAGED_DIR}/backend/vk/ffx_vk.cpp"
            "${FFX_STAGED_DIR}/upscalers/fsr3/internal/ffx_fsr3upscaler.cpp"
            "${FFX_STAGED_DIR}/upscalers/fsr3/internal/ffx_fsr3upscaler_shaderblobs.cpp"
            "${FFX_STAGED_DIR}/upscalers/fsr3/internal/ffx_provider_fsr3upscale.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/linux/ffx_upscaler_vk_entry.cpp"
        )
        add_dependencies(AmdFidelityFxUpscalerVk Fsr3SpirvShaders)
        target_include_directories(AmdFidelityFxUpscalerVk PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/linux"
            "${FFX_STAGED_DIR}"
            "${FFX_STAGED_DIR}/upscalers/fsr3/internal"
            "${FFX_STAGED_DIR}/upscalers/fsr3/include"
            "${FFX_SHADERS_DIR}"
            "${Vulkan_INCLUDE_DIR}"
        )
        target_compile_definitions(AmdFidelityFxUpscalerVk PRIVATE
            FFX_UPSCALER=1
            FFX_BACKEND_VK=1
            VK_NO_PROTOTYPES
        )
        target_compile_options(AmdFidelityFxUpscalerVk PRIVATE
            -include "${CMAKE_CURRENT_SOURCE_DIR}/linux/ffx_linux_compat.h"
            -ffunction-sections
            -fdata-sections
            -Wno-deprecated-declarations
            -Wno-switch
            -Wno-unused-variable
            -Wno-unused-function
            -Wno-missing-field-initializers
            -Wno-unknown-warning-option
        )
        set_target_properties(AmdFidelityFxUpscalerVk PROPERTIES
            PREFIX ""
            OUTPUT_NAME amd_fidelityfx_upscaler_vk
            CXX_VISIBILITY_PRESET hidden
        )
        target_link_libraries(AmdFidelityFxUpscalerVk PRIVATE ${CMAKE_DL_LIBS} m pthread)
        target_link_options(AmdFidelityFxUpscalerVk PRIVATE
            -static-libstdc++
            -Wl,--gc-sections
            -Wl,--exclude-libs,ALL
            -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/linux/upscaler.version
            -Wl,-z,defs
        )
    endif()
endif()
