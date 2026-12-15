# Builds Retooled.FSR.Native.dll, Retooled.FrameGeneration.Native.dll and the test harness. Needs CMake, Ninja, LLVM's
# clang-cl, the Windows SDK and the Vulkan headers, from the Vulkan SDK or from a Vulkan-Headers checkout passed as
# -VulkanInclude.
#
#   build.ps1            builds the plugins and copies them into Plugins/x86_64
#   build.ps1 -Test      also runs the harness on Direct3D 12 and on Direct3D 11, which needs a GPU with Direct3D 12
#
# A Unity editor that has loaded a plugin keeps its DLL open, so close it before building.
param(
    [ValidateSet('Release', 'Debug')]
    [string]$Configuration = 'Release',
    [switch]$Test,
    [string]$VulkanInclude
)

$ErrorActionPreference = 'Stop'
$native = $PSScriptRoot
$build = Join-Path $native "build/$Configuration"
$plugins = Join-Path $native '../Plugins/x86_64'

if (-not (Test-Path (Join-Path $native 'fidelityfx/upscalers/include/ffx_upscale.h'))) {
    throw "The FSR SDK headers are missing from $native/fidelityfx. See the README for the files to copy there."
}

# CMake also needs LLVM's resource compiler and manifest tool, so the whole folder goes on PATH.
if (-not (Get-Command clang-cl -ErrorAction SilentlyContinue)) {
    $llvm = 'C:\Program Files\LLVM\bin'
    if (-not (Test-Path (Join-Path $llvm 'clang-cl.exe'))) { throw "clang-cl was not found on PATH or in $llvm" }
    $env:PATH = "$llvm;$env:PATH"
}

$vulkan = @()
if ($VulkanInclude) { $vulkan = @("-DVulkan_INCLUDE_DIR=$VulkanInclude") }
cmake -S $native -B $build -G Ninja `
    "-DCMAKE_BUILD_TYPE=$Configuration" `
    -DCMAKE_CXX_COMPILER=clang-cl `
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON `
    @vulkan
if ($LASTEXITCODE -ne 0) { throw 'CMake configure failed' }

cmake --build $build
if ($LASTEXITCODE -ne 0) { throw 'Build failed' }

if ($Test) {
    # The harness loads FSR from the folder that holds the harness, so it runs
    # from a folder that also holds the SDK's DLLs.
    $run = Join-Path $build 'harness'
    New-Item -ItemType Directory -Force $run | Out-Null
    Copy-Item (Join-Path $build 'FsrHarness.exe') $run -Force
    foreach ($name in 'amd_fidelityfx_loader_dx12.dll', 'amd_fidelityfx_upscaler_dx12.dll') {
        Copy-Item (Join-Path $plugins $name) $run -Force
    }
    foreach ($api in 'd3d12', 'd3d11') {
        & (Join-Path $run 'FsrHarness.exe') $api
        if ($LASTEXITCODE -ne 0) { throw "The harness failed on $api" }
    }
}

foreach ($name in 'Retooled.FSR.Native.dll', 'Retooled.FrameGeneration.Native.dll') {
    Copy-Item (Join-Path $build $name) $plugins -Force
    Write-Host "Copied $name to $(Resolve-Path $plugins)"
}
