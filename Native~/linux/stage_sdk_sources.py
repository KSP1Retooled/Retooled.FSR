#!/usr/bin/env python3
"""Stages a Linux-buildable view of AMD FidelityFX SDK 2.4.0 MIT sources in the build directory.

Symlinks untouched directories from the upstream Kits/FidelityFX tree and writes minimal,
Linux-specific patched copies for the three upstream MSVC/libstdc++ issues:
  1. api/internal/ffx_provider.h: provides a no-op ffxProviderExternal subclass (Linux has no
     Windows Adrenalin driver-override hook).
  2. upscalers/fsr3/internal/ffx_fsr3upscaler.cpp: fixes lanczos2() calling unqualified abs(float)
     under libstdc++ (upstream FidelityFX-SDK#205).
  3. upscalers/fsr3/internal/ffx_provider_fsr3upscale.cpp: replaces MSVC ui64 literal suffix with ULL.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import shutil
import sys


EXTERNAL_PROVIDER_STUB = """
class ffxProviderExternal : public ffxProvider
{
public:
    ffxProviderExternal(void*, ffxStructType_t) noexcept : ffxProvider(0, 0, "") {}
    bool Valid() const noexcept { return false; }
    bool CanProvide(uint64_t) const override { return false; }
    bool IsSupported(void*) const override { return false; }
    ffxReturnCode_t CreateContext(ffxContext*, ffxCreateContextDescHeader*, Allocator&) override { return FFX_API_RETURN_NO_PROVIDER; }
    ffxReturnCode_t DestroyContext(ffxContext*, Allocator&) override { return FFX_API_RETURN_NO_PROVIDER; }
    ffxReturnCode_t Configure(ffxContext*, const ffxConfigureDescHeader*) const override { return FFX_API_RETURN_NO_PROVIDER; }
    ffxReturnCode_t Query(ffxContext*, ffxQueryDescHeader*) const override { return FFX_API_RETURN_NO_PROVIDER; }
    ffxReturnCode_t Dispatch(ffxContext*, const ffxDispatchDescHeader*) const override { return FFX_API_RETURN_NO_PROVIDER; }
};
"""


def stage_tree(src_root: Path, dst_root: Path) -> None:
    dst_root.mkdir(parents=True, exist_ok=True)
    subdirs = (
        "api",
        "backend/vk",
        "upscalers/include",
        "upscalers/fsr3",
        "framegeneration/fsr3/include",
    )
    for rel in subdirs:
        src_dir = src_root / rel
        if not src_dir.is_dir():
            continue
        for path in src_dir.rglob("*"):
            dst_path = dst_root / path.relative_to(src_root)
            if path.is_dir():
                dst_path.mkdir(parents=True, exist_ok=True)
            else:
                dst_path.parent.mkdir(parents=True, exist_ok=True)
                if not dst_path.exists() or dst_path.read_bytes() != path.read_bytes():
                    shutil.copy2(path, dst_path)


def write_if_changed(dst: Path, content: str) -> None:
    encoded = content.encode("utf-8")
    if dst.exists() and dst.read_bytes() == encoded:
        return
    dst.write_bytes(encoded)


def patch_provider_header(src: Path, dst: Path) -> None:
    text = src.read_text(encoding="utf-8")
    anchor = "struct InternalContextHeader"
    if anchor not in text:
        raise RuntimeError(f"Expected anchor {anchor!r} in {src}")
    write_if_changed(dst, text.replace(anchor, EXTERNAL_PROVIDER_STUB + "\n" + anchor, 1))


def patch_fsr3_upscaler(src: Path, dst: Path) -> None:
    text = src.read_text(encoding="utf-8")
    old = "return abs(value) < FFX_EPSILON ?"
    new = "return fabsf(value) < FFX_EPSILON ?"
    if old not in text:
        raise RuntimeError(f"Expected lanczos2 abs(value) in {src}")
    write_if_changed(dst, text.replace(old, new, 1))


def patch_fsr3_provider(src: Path, dst: Path) -> None:
    text = src.read_text(encoding="utf-8")
    write_if_changed(dst, text.replace("ui64", "ULL"))


def patch_internal_types(src: Path, dst: Path) -> None:
    text = src.read_text(encoding="utf-8")
    old = "#define FFX_SDK_DEFAULT_CONTEXT_SIZE (1024 * 128)"
    new = "#define FFX_SDK_DEFAULT_CONTEXT_SIZE (1024 * 256)"
    if old not in text:
        raise RuntimeError(f"Expected FFX_SDK_DEFAULT_CONTEXT_SIZE in {src}")
    write_if_changed(dst, text.replace(old, new, 1))


def patch_vk_backend(src: Path, dst: Path) -> None:
    """Allow DEVICE_LOCAL|HOST_VISIBLE fallback when no non-host-visible DEVICE_LOCAL heap exists
    (unified-memory iGPUs such as AMD Renoir Vega, ReBAR GPUs, and Mesa Lavapipe)."""
    text = src.read_text(encoding="utf-8")
    old = (
        "    for (uint32_t i = 0; i < memProperties.memoryTypeCount; i++) {\n"
        "        if ((memRequirements.memoryTypeBits & (1 << i)) && (memProperties.memoryTypes[i].propertyFlags & requestedProperties)) {\n"
        "\n"
        "            // if just device-local memory is requested, make sure this is the invisible heap to prevent over-subscribing the local heap\n"
        "            if (requestedProperties == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT && (memProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))\n"
        "                continue;\n"
        "\n"
        "            bestCandidate = i;\n"
        "            outProperties = memProperties.memoryTypes[i].propertyFlags;\n"
        "\n"
        "            // if host-visible memory is requested, check for host coherency as well and if available, return immediately\n"
        "            if ((requestedProperties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && (memProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))\n"
        "                return bestCandidate;\n"
        "        }\n"
        "    }\n"
        "\n"
        "    return bestCandidate;"
    )
    new = (
        "    uint32_t fallbackCandidate = UINT32_MAX;\n"
        "    VkMemoryPropertyFlags fallbackProps = 0;\n"
        "    for (uint32_t i = 0; i < memProperties.memoryTypeCount; i++) {\n"
        "        if ((memRequirements.memoryTypeBits & (1u << i)) && ((memProperties.memoryTypes[i].propertyFlags & requestedProperties) == requestedProperties)) {\n"
        "\n"
        "            // Prefer non-host-visible device-local heap when available, but keep a host-visible\n"
        "            // fallback for unified-memory iGPUs, ReBAR GPUs, and software Vulkan.\n"
        "            if (requestedProperties == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT && (memProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {\n"
        "                if (fallbackCandidate == UINT32_MAX) {\n"
        "                    fallbackCandidate = i;\n"
        "                    fallbackProps = memProperties.memoryTypes[i].propertyFlags;\n"
        "                }\n"
        "                continue;\n"
        "            }\n"
        "\n"
        "            bestCandidate = i;\n"
        "            outProperties = memProperties.memoryTypes[i].propertyFlags;\n"
        "\n"
        "            // if host-visible memory is requested, check for host coherency as well and if available, return immediately\n"
        "            if ((requestedProperties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && (memProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))\n"
        "                return bestCandidate;\n"
        "        }\n"
        "    }\n"
        "\n"
        "    if (bestCandidate == UINT32_MAX && fallbackCandidate != UINT32_MAX) {\n"
        "        outProperties = fallbackProps;\n"
        "        return fallbackCandidate;\n"
        "    }\n"
        "\n"
        "    return bestCandidate;"
    )
    if old not in text:
        raise RuntimeError(f"Expected findMemoryTypeIndex loop in {src}")
    write_if_changed(dst, text.replace(old, new, 1))


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--sdk-dir", required=True, type=Path, help="Path to Kits/FidelityFX directory")
    parser.add_argument("--out-dir", required=True, type=Path, help="Output staged SDK directory")
    args = parser.parse_args()

    sdk_dir = args.sdk_dir.resolve()
    out_dir = args.out_dir.resolve()

    stage_tree(sdk_dir, out_dir)

    patch_internal_types(
        sdk_dir / "api/internal/ffx_internal_types.h",
        out_dir / "api/internal/ffx_internal_types.h",
    )
    patch_provider_header(sdk_dir / "api/internal/ffx_provider.h", out_dir / "api/internal/ffx_provider.h")
    patch_vk_backend(sdk_dir / "backend/vk/ffx_vk.cpp", out_dir / "backend/vk/ffx_vk.cpp")
    patch_fsr3_upscaler(
        sdk_dir / "upscalers/fsr3/internal/ffx_fsr3upscaler.cpp",
        out_dir / "upscalers/fsr3/internal/ffx_fsr3upscaler.cpp",
    )
    patch_fsr3_provider(
        sdk_dir / "upscalers/fsr3/internal/ffx_provider_fsr3upscale.cpp",
        out_dir / "upscalers/fsr3/internal/ffx_provider_fsr3upscale.cpp",
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
