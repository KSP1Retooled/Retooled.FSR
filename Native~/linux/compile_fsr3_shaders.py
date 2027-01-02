#!/usr/bin/env python3
"""Compiles MIT-licensed AMD FidelityFX FSR 3.1.6 HLSL passes to Vulkan SPIR-V permutation headers.

Generates the *_permutations.h, *_wave64_permutations.h, *_16bit_permutations.h and
*_wave64_16bit_permutations.h headers expected by FidelityFX SDK 2.4.0's
Kits/FidelityFX/upscalers/fsr3/internal/ffx_fsr3upscaler_shaderblobs.cpp, using Microsoft's
DirectXShaderCompiler (dxc) on Linux and direct SPIR-V binary reflection.
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile


OPTIONS = (
    "FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE",
    "FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT",
    "FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS",
    "FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS",
    "FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH",
    "FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING",
)

# Each pass: (base_name, has_16bit, relevant_option_indices)
# Every option bit referenced in the pass's transitive #include tree is included; unused bits
# produce identical SPIR-V and are skipped to keep compilation fast.
PASSES = (
    ("ffx_fsr3upscaler_autogen_reactive_pass", True, (1, 4)),
    ("ffx_fsr3upscaler_accumulate_pass", True, (0, 1, 2, 3, 4, 5)),
    ("ffx_fsr3upscaler_luma_pyramid_pass", False, (1, 4)),
    ("ffx_fsr3upscaler_prepare_reactivity_pass", True, (1, 2, 3, 4)),
    ("ffx_fsr3upscaler_prepare_inputs_pass", False, (1, 2, 3, 4)),
    ("ffx_fsr3upscaler_shading_change_pass", True, (1, 4)),
    ("ffx_fsr3upscaler_rcas_pass", True, (1,)),
    ("ffx_fsr3upscaler_shading_change_pyramid_pass", False, (1, 4)),
    ("ffx_fsr3upscaler_luma_instability_pass", False, (1, 4)),
    ("ffx_fsr3upscaler_debug_view_pass", False, (1, 2, 3, 4)),
)


def decode_spirv_string(words: tuple[int, ...]) -> str:
    raw = struct.pack(f"<{len(words)}I", *words)
    return raw.split(b"\x00", 1)[0].decode("utf-8")


def reflect_spirv(spv_bytes: bytes) -> dict:
    """Extracts entry point and descriptor binding metadata from a SPIR-V module."""
    if len(spv_bytes) < 20 or len(spv_bytes) % 4 != 0:
        raise ValueError("invalid SPIR-V binary size")
    words = struct.unpack(f"<{len(spv_bytes) // 4}I", spv_bytes)
    if words[0] != 0x07230203:
        raise ValueError(f"invalid SPIR-V magic: 0x{words[0]:08x}")

    names: dict[int, str] = {}
    decorations: dict[int, dict[int, int]] = {}
    types: dict[int, tuple] = {}
    constants: dict[int, int] = {}
    variables: list[tuple[int, int, int]] = []  # (result_id, type_id, storage_class)
    entry_name = "CS"

    i = 5
    n = len(words)
    while i < n:
        wc = words[i] >> 16
        op = words[i] & 0xFFFF
        ops = words[i + 1 : i + wc]
        i += wc

        if op == 15:  # OpEntryPoint
            entry_name = decode_spirv_string(ops[2:])
        elif op == 5:  # OpName
            names[ops[0]] = decode_spirv_string(ops[1:])
        elif op == 71:  # OpDecorate
            target = ops[0]
            dec = ops[1]
            val = ops[2] if len(ops) > 2 else 1
            decorations.setdefault(target, {})[dec] = val
        elif op == 43:  # OpConstant
            if len(ops) >= 3:
                constants[ops[1]] = ops[2]
        elif op == 25:  # OpTypeImage: result, sampled_type, dim, depth, arrayed, ms, sampled, format
            types[ops[0]] = ("image", ops[6])
        elif op == 26:  # OpTypeSampler
            types[ops[0]] = ("sampler",)
        elif op == 27:  # OpTypeSampledImage
            types[ops[0]] = ("sampled_image",)
        elif op == 28:  # OpTypeArray: result, elem_type, length_id
            types[ops[0]] = ("array", ops[1], constants.get(ops[2], 1))
        elif op == 29:  # OpTypeRuntimeArray: result, elem_type
            types[ops[0]] = ("runtime_array", ops[1])
        elif op == 30:  # OpTypeStruct
            types[ops[0]] = ("struct", ops[0])
        elif op == 32:  # OpTypePointer: result, storage_class, pointee_type
            types[ops[0]] = ("ptr", ops[1], ops[2])
        elif op == 59:  # OpVariable: type_id, result_id, storage_class
            variables.append((ops[1], ops[0], ops[2]))

    cbvs = []
    srv_textures = []
    uav_textures = []
    srv_buffers = []
    uav_buffers = []
    samplers = []

    for var_id, ptr_type_id, storage_class in variables:
        decs = decorations.get(var_id)
        if not decs or 33 not in decs:  # Decoration Binding == 33
            continue
        binding = decs[33]
        space = decs.get(34, 0)  # Decoration DescriptorSet == 34
        name = names.get(var_id, "")

        ptr_info = types.get(ptr_type_id)
        if not ptr_info or ptr_info[0] != "ptr":
            continue
        elem_type_id = ptr_info[2]
        count = 1
        elem_info = types.get(elem_type_id)
        while elem_info and elem_info[0] in ("array", "runtime_array"):
            if elem_info[0] == "array":
                count *= elem_info[2]
            elem_type_id = elem_info[1]
            elem_info = types.get(elem_type_id)

        if not elem_info:
            continue

        entry = (name, binding, count, space)
        kind = elem_info[0]
        if kind == "sampler":
            samplers.append(entry)
        elif kind == "image":
            sampled = elem_info[1]
            if sampled == 2:
                uav_textures.append(entry)
            else:
                srv_textures.append(entry)
        elif kind == "struct":
            sdecs = decorations.get(elem_info[1], {})
            is_buffer_block = 3 in sdecs  # Decoration BufferBlock == 3
            if storage_class == 12 or is_buffer_block:  # StorageClass StorageBuffer == 12
                if 24 in decs:  # NonWritable == 24
                    srv_buffers.append(entry)
                else:
                    uav_buffers.append(entry)
            else:
                cbvs.append(entry)

    for group in (cbvs, srv_textures, uav_textures, srv_buffers, uav_buffers, samplers):
        group.sort(key=lambda item: (item[3], item[1]))

    return {
        "entry": entry_name,
        "cbvs": cbvs,
        "srv_textures": srv_textures,
        "uav_textures": uav_textures,
        "srv_buffers": srv_buffers,
        "uav_buffers": uav_buffers,
        "samplers": samplers,
    }


def compile_one(
    dxc: Path,
    spirv_opt: Path | None,
    shader_path: Path,
    include_dirs: list[Path],
    option_values: tuple[int, ...],
    is_16bit: bool,
    tmp_dir: Path,
) -> tuple[bytes, dict]:
    key_str = "".join(str(v) for v in option_values) + ("_16" if is_16bit else "_32")
    out_spv = tmp_dir / f"{shader_path.stem}_{key_str}.spv"

    cmd = [
        str(dxc),
        "-spirv",
        "-fspv-target-env=vulkan1.1",
        "-T",
        "cs_6_2",
        "-E",
        "CS",
        "-HV",
        "2021",
        "-Wno-effects-syntax",
        "-DFFX_GPU=1",
        "-DFFX_HLSL=1",
        "-DFFX_HLSL_SM=62",
        f"-DFFX_HALF={1 if is_16bit else 0}",
        "-fvk-b-shift",
        "0",
        "0",
        "-fvk-t-shift",
        "64",
        "0",
        "-fvk-u-shift",
        "192",
        "0",
        "-fvk-s-shift",
        "320",
        "0",
    ]
    if is_16bit:
        cmd.append("-enable-16bit-types")
    for inc in include_dirs:
        cmd.extend(["-I", str(inc)])
    for opt_name, val in zip(OPTIONS, option_values):
        cmd.append(f"-D{opt_name}={val}")
    cmd.extend(["-Fo", str(out_spv), str(shader_path)])

    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"dxc failed for {shader_path.name} ({key_str}):\n{res.stderr}\n{res.stdout}")

    raw_data = out_spv.read_bytes()
    refl = reflect_spirv(raw_data)

    data = raw_data
    if spirv_opt is not None:
        opt_spv = tmp_dir / f"{shader_path.stem}_{key_str}.opt.spv"
        opt_res = subprocess.run(
            [str(spirv_opt), "-Os", "--strip-debug", str(out_spv), "-o", str(opt_spv)],
            capture_output=True,
            text=True,
        )
        if opt_res.returncode == 0 and opt_spv.is_file():
            data = opt_spv.read_bytes()
        opt_spv.unlink(missing_ok=True)

    out_spv.unlink(missing_ok=True)
    return data, refl


def format_bytes_array(data: bytes) -> str:
    lines = []
    for offset in range(0, len(data), 16):
        chunk = data[offset : offset + 16]
        lines.append("    " + ", ".join(f"0x{b:02x}" for b in chunk) + ",")
    return "\n".join(lines)


def emit_binding_arrays(prefix: str, suffix: str, entries: list[tuple[str, int, int, int]]) -> tuple[list[str], str, str, str, str]:
    if not entries:
        return [], "nullptr", "nullptr", "nullptr", "nullptr"
    names_sym = f"{prefix}_{suffix}_Names"
    bindings_sym = f"{prefix}_{suffix}_Bindings"
    counts_sym = f"{prefix}_{suffix}_Counts"
    spaces_sym = f"{prefix}_{suffix}_Spaces"
    names_list = ", ".join(f'"{e[0]}"' for e in entries)
    bindings_list = ", ".join(str(e[1]) for e in entries)
    counts_list = ", ".join(str(e[2]) for e in entries)
    spaces_list = ", ".join(str(e[3]) for e in entries)
    decls = [
        f"static const char* {names_sym}[] = {{ {names_list} }};",
        f"static const uint32_t {bindings_sym}[] = {{ {bindings_list} }};",
        f"static const uint32_t {counts_sym}[] = {{ {counts_list} }};",
        f"static const uint32_t {spaces_sym}[] = {{ {spaces_list} }};",
    ]
    return decls, names_sym, bindings_sym, counts_sym, spaces_sym


def emit_key_union(base_name: str) -> str:
    return f"""#ifndef {base_name}_PermutationKey_DEFINED
#define {base_name}_PermutationKey_DEFINED
typedef union {base_name}_PermutationKey {{
    struct {{
        uint32_t FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING : 1;
    }};
    uint32_t index;
}} {base_name}_PermutationKey;
#endif
"""


def emit_info_struct(info_type: str) -> str:
    return f"""typedef struct {info_type} {{
    const uint32_t       blobSize;
    const unsigned char* blobData;
    const char*          entryName;
    const uint32_t       numConstantBuffers;
    const char**         constantBufferNames;
    const uint32_t*      constantBufferBindings;
    const uint32_t*      constantBufferCounts;
    const uint32_t*      constantBufferSpaces;
    const uint32_t       numSRVTextures;
    const char**         srvTextureNames;
    const uint32_t*      srvTextureBindings;
    const uint32_t*      srvTextureCounts;
    const uint32_t*      srvTextureSpaces;
    const uint32_t       numUAVTextures;
    const char**         uavTextureNames;
    const uint32_t*      uavTextureBindings;
    const uint32_t*      uavTextureCounts;
    const uint32_t*      uavTextureSpaces;
    const uint32_t       numSRVBuffers;
    const char**         srvBufferNames;
    const uint32_t*      srvBufferBindings;
    const uint32_t*      srvBufferCounts;
    const uint32_t*      srvBufferSpaces;
    const uint32_t       numUAVBuffers;
    const char**         uavBufferNames;
    const uint32_t*      uavBufferBindings;
    const uint32_t*      uavBufferCounts;
    const uint32_t*      uavBufferSpaces;
    const uint32_t       numSamplers;
    const char**         samplerNames;
    const uint32_t*      samplerBindings;
    const uint32_t*      samplerCounts;
    const uint32_t*      samplerSpaces;
    const uint32_t       numRTAccelerationStructures;
    const char**         rtAccelerationStructureNames;
    const uint32_t*      rtAccelerationStructureBindings;
    const uint32_t*      rtAccelerationStructureCounts;
    const uint32_t*      rtAccelerationStructureSpaces;
}} {info_type};
"""


def write_primary_header(
    out_dir: Path,
    base_name: str,
    variant_suffix: str,
    unique_blobs: list[tuple[bytes, dict]],
    indirection: list[int],
) -> None:
    sym_name = f"{base_name}{variant_suffix}"
    info_type = f"{sym_name}_PermutationInfo"
    out_path = out_dir / f"{sym_name}_permutations.h"

    parts = [
        "#pragma once",
        "#include <stdint.h>",
        "",
        emit_key_union(base_name),
        emit_info_struct(info_type),
    ]

    table_rows = []
    for idx, (blob, refl) in enumerate(unique_blobs):
        prefix = f"g_{sym_name}_{idx}"
        parts.append(f"static const unsigned char {prefix}_data[] = {{")
        parts.append(format_bytes_array(blob))
        parts.append("};")

        c_decls, c_n, c_b, c_c, c_s = emit_binding_arrays(prefix, "CBV", refl["cbvs"])
        st_decls, st_n, st_b, st_c, st_s = emit_binding_arrays(prefix, "SRVTex", refl["srv_textures"])
        ut_decls, ut_n, ut_b, ut_c, ut_s = emit_binding_arrays(prefix, "UAVTex", refl["uav_textures"])
        sb_decls, sb_n, sb_b, sb_c, sb_s = emit_binding_arrays(prefix, "SRVBuf", refl["srv_buffers"])
        ub_decls, ub_n, ub_b, ub_c, ub_s = emit_binding_arrays(prefix, "UAVBuf", refl["uav_buffers"])
        sm_decls, sm_n, sm_b, sm_c, sm_s = emit_binding_arrays(prefix, "Sampler", refl["samplers"])
        for d in (c_decls, st_decls, ut_decls, sb_decls, ub_decls, sm_decls):
            parts.extend(d)
        parts.append("")

        row = (
            f'    {{ {len(blob)}u, {prefix}_data, "{refl["entry"]}", '
            f"{len(refl['cbvs'])}u, {c_n}, {c_b}, {c_c}, {c_s}, "
            f"{len(refl['srv_textures'])}u, {st_n}, {st_b}, {st_c}, {st_s}, "
            f"{len(refl['uav_textures'])}u, {ut_n}, {ut_b}, {ut_c}, {ut_s}, "
            f"{len(refl['srv_buffers'])}u, {sb_n}, {sb_b}, {sb_c}, {sb_s}, "
            f"{len(refl['uav_buffers'])}u, {ub_n}, {ub_b}, {ub_c}, {ub_s}, "
            f"{len(refl['samplers'])}u, {sm_n}, {sm_b}, {sm_c}, {sm_s}, "
            "0u, nullptr, nullptr, nullptr, nullptr },"
        )
        table_rows.append(row)

    parts.append(f"static const uint32_t g_{sym_name}_IndirectionTable[] = {{")
    for offset in range(0, len(indirection), 16):
        chunk = indirection[offset : offset + 16]
        parts.append("    " + ", ".join(str(x) for x in chunk) + ",")
    parts.append("};")
    parts.append("")
    parts.append(f"static const {info_type} g_{sym_name}_PermutationInfo[] = {{")
    parts.extend(table_rows)
    parts.append("};")
    parts.append("")

    out_path.write_text("\n".join(parts), encoding="utf-8")


def write_alias_header(out_dir: Path, base_name: str, alias_suffix: str, target_suffix: str) -> None:
    """Aliases a permutation header to another (e.g. wave64 -> wave32 on Vulkan SPIR-V)."""
    alias_sym = f"{base_name}{alias_suffix}"
    target_sym = f"{base_name}{target_suffix}"
    out_path = out_dir / f"{alias_sym}_permutations.h"
    content = (
        "#pragma once\n"
        f'#include "{target_sym}_permutations.h"\n'
        f"#define g_{alias_sym}_IndirectionTable g_{target_sym}_IndirectionTable\n"
        f"#define g_{alias_sym}_PermutationInfo g_{target_sym}_PermutationInfo\n"
    )
    out_path.write_text(content, encoding="utf-8")


def build_variant(
    dxc: Path,
    spirv_opt: Path | None,
    shader_path: Path,
    include_dirs: list[Path],
    relevant_bits: tuple[int, ...],
    is_16bit: bool,
    executor: ThreadPoolExecutor,
    tmp_dir: Path,
) -> tuple[list[tuple[bytes, dict]], list[int]]:
    # Compile only combinations of relevant option bits, then map all 64 keys into the table.
    combos = 1 << len(relevant_bits)
    futures = {}
    for mask in range(combos):
        values = [0] * len(OPTIONS)
        for bit_pos, opt_idx in enumerate(relevant_bits):
            values[opt_idx] = (mask >> bit_pos) & 1
        futures[mask] = executor.submit(
            compile_one, dxc, spirv_opt, shader_path, include_dirs, tuple(values), is_16bit, tmp_dir
        )

    unique_blobs: list[tuple[bytes, dict]] = []
    hash_to_index: dict[bytes, int] = {}
    mask_to_index: dict[int, int] = {}

    for mask in range(combos):
        data, refl = futures[mask].result()
        digest = hashlib.sha256(data).digest()
        idx = hash_to_index.get(digest)
        if idx is None:
            idx = len(unique_blobs)
            hash_to_index[digest] = idx
            unique_blobs.append((data, refl))
        mask_to_index[mask] = idx

    indirection = []
    for key in range(1 << len(OPTIONS)):
        mask = 0
        for bit_pos, opt_idx in enumerate(relevant_bits):
            if (key >> opt_idx) & 1:
                mask |= 1 << bit_pos
        indirection.append(mask_to_index[mask])

    return unique_blobs, indirection


def main() -> int:
    parser = argparse.ArgumentParser(description="Compile MIT FSR 3.1.6 HLSL shaders to SPIR-V headers")
    parser.add_argument("--sdk-dir", required=True, type=Path, help="Path to Kits/FidelityFX directory")
    parser.add_argument("--dxc", required=True, type=Path, help="Path to Linux dxc binary")
    parser.add_argument("--spirv-opt", type=Path, default=None, help="Optional path to spirv-opt for -Os --strip-debug")
    parser.add_argument("--out-dir", required=True, type=Path, help="Output directory for generated headers")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 4, help="Parallel dxc jobs")
    args = parser.parse_args()

    spirv_opt = args.spirv_opt
    if spirv_opt is None:
        found = shutil.which("spirv-opt")
        if found:
            spirv_opt = Path(found)

    sdk_dir = args.sdk_dir.resolve()
    shaders_dir = sdk_dir / "upscalers" / "fsr3" / "internal" / "shaders"
    include_dirs = [
        sdk_dir / "upscalers" / "fsr3" / "include" / "gpu",
        sdk_dir / "api" / "internal" / "gpu",
    ]
    args.out_dir.mkdir(parents=True, exist_ok=True)

    total_unique = 0
    total_bytes = 0

    with tempfile.TemporaryDirectory(prefix="fsr3_spv_") as tmp_name:
        tmp_dir = Path(tmp_name)
        with ThreadPoolExecutor(max_workers=args.jobs) as executor:
            for base_name, has_16bit, relevant_bits in PASSES:
                shader_path = shaders_dir / f"{base_name}.hlsl"
                if not shader_path.is_file():
                    raise FileNotFoundError(f"Missing FSR 3.1.6 shader: {shader_path}")

                blobs32, indir32 = build_variant(
                    args.dxc, spirv_opt, shader_path, include_dirs, relevant_bits, False, executor, tmp_dir
                )
                write_primary_header(args.out_dir, base_name, "", blobs32, indir32)
                write_alias_header(args.out_dir, base_name, "_wave64", "")
                total_unique += len(blobs32)
                total_bytes += sum(len(b[0]) for b in blobs32)

                if has_16bit:
                    blobs16, indir16 = build_variant(
                        args.dxc, spirv_opt, shader_path, include_dirs, relevant_bits, True, executor, tmp_dir
                    )
                    write_primary_header(args.out_dir, base_name, "_16bit", blobs16, indir16)
                    write_alias_header(args.out_dir, base_name, "_wave64_16bit", "_16bit")
                    total_unique += len(blobs16)
                    total_bytes += sum(len(b[0]) for b in blobs16)
                else:
                    write_alias_header(args.out_dir, base_name, "_16bit", "")
                    write_alias_header(args.out_dir, base_name, "_wave64_16bit", "")

    opt_note = f" (optimized with {spirv_opt.name})" if spirv_opt else ""
    print(
        f"Generated FSR 3.1.6 SPIR-V headers in {args.out_dir}: "
        f"{total_unique} unique blobs, {total_bytes / 1024.0:.1f} KiB total{opt_note}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
