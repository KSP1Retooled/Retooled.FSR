#!/usr/bin/env bash
# Builds Retooled.FSR.Native.so, the MIT-licensed FSR 3.1.6 amd_fidelityfx_upscaler_vk.so,
# and the headless Linux Vulkan test harness (FsrHarness).
#
# Needs CMake, Ninja, clang++ or g++, Python 3, Vulkan headers, and (to build the MIT FSR 3.1.6
# Vulkan library) AMD FidelityFX SDK v2.4.0 MIT sources plus Linux dxc. If --sdk-dir or --dxc
# are omitted, the script downloads pinned releases into Native~/build/deps/.
#
# Usage:
#   Native~/build.sh                       builds both .so files and copies them to Plugins/x86_64
#   Native~/build.sh --test                also runs FsrHarness on Vulkan (native AA, upscale, missing-lib)
#   Native~/build.sh --no-upscaler         builds Retooled.FSR.Native.so and FsrHarness only
#   Native~/build.sh --vulkan-include DIR  uses a Vulkan-Headers checkout instead of system headers
#   Native~/build.sh --sdk-dir DIR         uses an existing Kits/FidelityFX checkout
#   Native~/build.sh --dxc PATH            uses an existing Linux dxc executable
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
PLUGINS_DIR="$(cd -- "$SCRIPT_DIR/../Plugins/x86_64" && pwd)"

CONFIG="Release"
RUN_TEST=0
BUILD_UPSCALER=1
VULKAN_INCLUDE=""
SDK_DIR=""
DXC_PATH=""
COMPILER="${CXX:-}"

FFX_SDK_TAG="v2.4.0"
DXC_TAG="v1.8.2505.1"
DXC_TARBALL_URL="https://github.com/microsoft/DirectXShaderCompiler/releases/download/${DXC_TAG}/linux_dxc_2025_07_14.x86_64.tar.gz"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --config)         CONFIG="$2"; shift 2 ;;
        --test)           RUN_TEST=1; shift ;;
        --no-upscaler)    BUILD_UPSCALER=0; shift ;;
        --vulkan-include) VULKAN_INCLUDE="$2"; shift 2 ;;
        --sdk-dir)        SDK_DIR="$2"; shift 2 ;;
        --dxc)            DXC_PATH="$2"; shift 2 ;;
        -h|--help)
            sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1
            ;;
    esac
done

if [[ ! -f "$SCRIPT_DIR/fidelityfx/upscalers/include/ffx_upscale.h" ]]; then
    echo "The FSR SDK headers are missing from $SCRIPT_DIR/fidelityfx." >&2
    exit 1
fi

BUILD_DIR="$SCRIPT_DIR/build/linux-$CONFIG"
DEPS_DIR="$SCRIPT_DIR/build/deps"
mkdir -p "$DEPS_DIR"

if [[ -z "$COMPILER" ]]; then
    if command -v clang++ >/dev/null 2>&1; then
        COMPILER="clang++"
    elif command -v g++ >/dev/null 2>&1; then
        COMPILER="g++"
    else
        echo "No C++ compiler (clang++ or g++) found on PATH." >&2
        exit 1
    fi
fi

CMAKE_ARGS=(
    -S "$SCRIPT_DIR"
    -B "$BUILD_DIR"
    -G Ninja
    "-DCMAKE_BUILD_TYPE=$CONFIG"
    "-DCMAKE_CXX_COMPILER=$COMPILER"
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
)

if [[ -n "$VULKAN_INCLUDE" ]]; then
    CMAKE_ARGS+=("-DVulkan_INCLUDE_DIR=$VULKAN_INCLUDE")
fi

if [[ "$BUILD_UPSCALER" -eq 1 ]]; then
    if [[ -z "$SDK_DIR" ]]; then
        SDK_REPO="$DEPS_DIR/FidelityFX-SDK-$FFX_SDK_TAG"
        if [[ ! -d "$SDK_REPO/Kits/FidelityFX/upscalers/fsr3" ]]; then
            echo "Fetching AMD FidelityFX SDK $FFX_SDK_TAG MIT sources..."
            rm -rf "$SDK_REPO"
            git clone --quiet --depth 1 --branch "$FFX_SDK_TAG" --filter=blob:none --sparse \
                https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK.git "$SDK_REPO"
            git -C "$SDK_REPO" sparse-checkout set \
                Kits/FidelityFX/api \
                Kits/FidelityFX/backend/vk \
                Kits/FidelityFX/upscalers/include \
                Kits/FidelityFX/upscalers/fsr3 \
                Kits/FidelityFX/framegeneration/fsr3/include
        fi
        SDK_DIR="$SDK_REPO/Kits/FidelityFX"
    fi

    if [[ -z "$DXC_PATH" ]]; then
        if command -v dxc >/dev/null 2>&1; then
            DXC_PATH="$(command -v dxc)"
        else
            DXC_DIR="$DEPS_DIR/dxc-$DXC_TAG"
            if [[ ! -x "$DXC_DIR/bin/dxc" ]]; then
                echo "Downloading Linux DXC ($DXC_TAG)..."
                mkdir -p "$DXC_DIR"
                curl -fsSL --retry 3 "$DXC_TARBALL_URL" | tar -xz -C "$DXC_DIR"
            fi
            DXC_PATH="$DXC_DIR/bin/dxc"
        fi
    fi

    CMAKE_ARGS+=("-DFFX_SDK_DIR=$SDK_DIR" "-DDXC_EXECUTABLE=$DXC_PATH")
fi

cmake "${CMAKE_ARGS[@]}"
cmake --build "$BUILD_DIR"

if [[ "$CONFIG" == "Release" ]] && command -v strip >/dev/null 2>&1; then
    strip --strip-unneeded "$BUILD_DIR/Retooled.FSR.Native.so"
    if [[ -f "$BUILD_DIR/amd_fidelityfx_upscaler_vk.so" ]]; then
        strip --strip-unneeded "$BUILD_DIR/amd_fidelityfx_upscaler_vk.so"
    fi
fi

if [[ "$RUN_TEST" -eq 1 ]]; then
    RUN_DIR="$BUILD_DIR/harness"
    MISSING_DIR="$BUILD_DIR/harness-missing"
    rm -rf "$RUN_DIR" "$MISSING_DIR"
    mkdir -p "$RUN_DIR" "$MISSING_DIR"
    cp "$BUILD_DIR/FsrHarness" "$RUN_DIR/"
    cp "$BUILD_DIR/FsrHarness" "$MISSING_DIR/"

    UPSCALER_SO="$BUILD_DIR/amd_fidelityfx_upscaler_vk.so"
    if [[ ! -f "$UPSCALER_SO" ]]; then
        UPSCALER_SO="$PLUGINS_DIR/amd_fidelityfx_upscaler_vk.so"
    fi
    if [[ ! -f "$UPSCALER_SO" ]]; then
        echo "Cannot run --test: amd_fidelityfx_upscaler_vk.so not found." >&2
        exit 1
    fi
    cp "$UPSCALER_SO" "$RUN_DIR/"

    "$RUN_DIR/FsrHarness" all
    "$MISSING_DIR/FsrHarness" missing
fi

cp "$BUILD_DIR/Retooled.FSR.Native.so" "$PLUGINS_DIR/"
echo "Copied Retooled.FSR.Native.so to $PLUGINS_DIR"
if [[ -f "$BUILD_DIR/amd_fidelityfx_upscaler_vk.so" ]]; then
    cp "$BUILD_DIR/amd_fidelityfx_upscaler_vk.so" "$PLUGINS_DIR/"
    echo "Copied amd_fidelityfx_upscaler_vk.so to $PLUGINS_DIR"
fi
