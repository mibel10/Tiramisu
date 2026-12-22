#!/usr/bin/env python3
"""Precompile the 11 TFX frame-generation kernels to DXBC and embed them.

Why: on Xbox the UWP runtime D3DCompile of tfx_fg.hlsl fails for the
frame-generation compute kernels (generated frames stay zero), while FSR1's
simpler pixel shaders compile fine. Shipping precompiled cs_5_0 DXBC removes
the console compiler from the path: swapchain.cpp creates each compute
shader from the embedded bytecode first and only falls back to runtime HLSL
compile if CreateComputeShader rejects a blob.

How: tools/tfx_fg_fxc.c (mingw + Wine) calls D3DCompileFromFile from
d3dcompiler_47.dll. Compiler provenance, best first:
  1. $TFX_D3DCOMPILER_DLL pointing at a native Microsoft d3dcompiler_47.dll
     (e.g. from the Windows SDK bin dir) — output identical to fxc.exe.
  2. Wine's builtin d3dcompiler_47 (vkd3d-shader) — valid DXBC, but not
     byte-identical to Microsoft's compiler; the header records which was
     used, and the runtime HLSL fallback covers a console-side rejection.
Regenerate with (1) whenever an SDK is available.

Usage:
  python3 tools/gen_tfx_fg_dxbc.py           # compile + regenerate header
  python3 tools/gen_tfx_fg_dxbc.py --check   # no compiler needed: verify the
                                             # header's source fingerprint is
                                             # current and every blob parses
                                             # as a cs_5_0 DXBC container
"""
import argparse
import hashlib
import importlib.util
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FG_DIR = os.path.join(ROOT, "src", "trt", "fsr3_fg")
DEFAULT_OUT = os.path.join(FG_DIR, "tfx_fg_dxbc_embedded.h")
HARNESS_SRC = os.path.join(ROOT, "tools", "tfx_fg_fxc.c")

# Pass macros in swapchain.cpp ensure_d3d11_tfx_fg_pipe() order.
KERNELS = [
    "TFX_FG_PASS_PREPARE_LUMA",
    "TFX_FG_PASS_LUMA_PYRAMID",
    "TFX_FG_PASS_GENERATE_SCD_HISTOGRAM",
    "TFX_FG_PASS_COMPUTE_SCD_DIVERGENCE",
    "TFX_FG_PASS_COMPUTE_OF",
    "TFX_FG_PASS_FILTER_OF",
    "TFX_FG_PASS_SCALE_OF",
    "TFX_FG_PASS_OF_VECTOR_FIELD",
    "TFX_FG_PASS_FRAME_INTERPOLATION",
    "TFX_FG_PASS_INPAINTING_PYRAMID",
    "TFX_FG_PASS_INPAINTING",
]

CS_5_0_VERSION_TOKEN = 0x00050050


def _embedded_inputs():
    """Reuse gen_tfx_fg_embedded.INPUTS so both headers fingerprint the
    exact same source set."""
    spec = importlib.util.spec_from_file_location(
        "gen_tfx_fg_embedded", os.path.join(ROOT, "tools", "gen_tfx_fg_embedded.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.INPUTS


def source_fingerprint() -> str:
    h = hashlib.sha256()
    for _symbol, rel_path in _embedded_inputs():
        with open(os.path.join(FG_DIR, rel_path), "rb") as f:
            data = f.read()
        h.update(rel_path.encode())
        h.update(b"\0")
        h.update(data)
        h.update(b"\0")
    return h.hexdigest()


def validate_dxbc(macro: str, data: bytes) -> None:
    """Structural DXBC validation: container header, chunk table bounds,
    and a cs_5_0 shader chunk. Raises ValueError with the reason."""
    if len(data) < 32 or data[:4] != b"DXBC":
        raise ValueError(f"{macro}: missing DXBC magic ({len(data)} bytes)")
    total = struct.unpack_from("<I", data, 24)[0]
    if total != len(data):
        raise ValueError(f"{macro}: size field {total} != blob size {len(data)}")
    chunk_count = struct.unpack_from("<I", data, 28)[0]
    if chunk_count == 0 or 32 + 4 * chunk_count > len(data):
        raise ValueError(f"{macro}: bogus chunk count {chunk_count}")
    shader_version = None
    for i in range(chunk_count):
        off = struct.unpack_from("<I", data, 32 + 4 * i)[0]
        if off + 8 > len(data):
            raise ValueError(f"{macro}: chunk {i} offset {off} out of bounds")
        tag = data[off:off + 4]
        size = struct.unpack_from("<I", data, off + 4)[0]
        if off + 8 + size > len(data):
            raise ValueError(f"{macro}: chunk {tag!r} overruns blob")
        if tag in (b"SHEX", b"SHDR"):
            if size < 4:
                raise ValueError(f"{macro}: shader chunk too small")
            shader_version = struct.unpack_from("<I", data, off + 8)[0]
    if shader_version is None:
        raise ValueError(f"{macro}: no SHEX/SHDR shader chunk")
    if shader_version != CS_5_0_VERSION_TOKEN:
        raise ValueError(
            f"{macro}: shader version token 0x{shader_version:08x} != cs_5_0 "
            f"0x{CS_5_0_VERSION_TOKEN:08x}")


def compile_kernels() -> tuple:
    """Returns ({macro: dxbc_bytes}, provenance_string)."""
    mingw = os.environ.get("MINGW_CC", "x86_64-w64-mingw32-gcc")
    wine = os.environ.get("WINE", "wine")
    native_dll = os.environ.get("TFX_D3DCOMPILER_DLL", "")
    if native_dll and not os.path.isfile(native_dll):
        raise SystemExit(f"ERROR: TFX_D3DCOMPILER_DLL={native_dll} not found")
    provenance = (
        "native Microsoft d3dcompiler_47.dll (TFX_D3DCOMPILER_DLL)"
        if native_dll else
        "Wine builtin d3dcompiler_47 (vkd3d-shader); regenerate with "
        "TFX_D3DCOMPILER_DLL=<SDK d3dcompiler_47.dll> when available")
    blobs = {}
    with tempfile.TemporaryDirectory(prefix="tfx-fg-dxbc-") as tmp:
        exe = os.path.join(tmp, "tfx_fg_fxc.exe")
        subprocess.run([mingw, "-O2", "-Wall", "-o", exe, HARNESS_SRC],
                       check=True)
        env = dict(os.environ, WINEDEBUG="-all")
        if native_dll:
            shutil.copyfile(native_dll, os.path.join(tmp, "d3dcompiler_47.dll"))
            env["WINEDLLOVERRIDES"] = "d3dcompiler_47=n"
        for macro in KERNELS:
            out_cso = os.path.join(tmp, macro + ".cso")
            # cwd = shader dir: the standard include resolver is CWD-relative
            # under Wine and the FidelityFX includes are relative to it.
            proc = subprocess.run(
                [wine, exe, "tfx_fg.hlsl", macro, out_cso],
                cwd=FG_DIR, env=env, capture_output=True, text=True,
                timeout=300)
            if proc.returncode != 0:
                raise SystemExit(
                    f"ERROR: compiling {macro} failed:\n"
                    f"{proc.stdout}{proc.stderr}")
            print(proc.stdout.strip())
            with open(out_cso, "rb") as f:
                blobs[macro] = f.read()
            validate_dxbc(macro, blobs[macro])
    return blobs, provenance


def render_header(blobs: dict, provenance: str, fingerprint: str) -> bytes:
    lines = [
        "// GENERATED by tools/gen_tfx_fg_dxbc.py — do not edit by hand.",
        "// Precompiled cs_5_0 DXBC for the 11 TFX frame-generation kernels",
        "// in tfx_fg.hlsl (entry CS, one TFX_FG_PASS_* macro each). The host",
        "// creates compute shaders from these blobs first; runtime HLSL",
        "// D3DCompile is only a fallback (see swapchain.cpp).",
        f"// Compiler: {provenance}",
        f'// Source fingerprint (sha256 of embedded HLSL inputs): {fingerprint}',
        "// Regenerate: python3 tools/gen_tfx_fg_dxbc.py",
        "#ifndef TIRAMISU_TFX_FG_DXBC_EMBEDDED_H",
        "#define TIRAMISU_TFX_FG_DXBC_EMBEDDED_H",
        "",
        "#include <stddef.h>",
        "",
        f'static const char k_tfx_fg_dxbc_source_fingerprint[] = "{fingerprint}";',
        f'static const char k_tfx_fg_dxbc_compiler[] = "{provenance}";',
        "",
    ]
    for macro in KERNELS:
        data = blobs[macro]
        symbol = "k_tfx_fg_dxbc_" + macro.removeprefix("TFX_FG_PASS_").lower()
        lines.append(f"// {macro}: {len(data)} bytes")
        lines.append(f"static const unsigned char {symbol}[] = {{")
        for off in range(0, len(data), 16):
            chunk = data[off:off + 16]
            lines.append("  " + ",".join(f"0x{b:02x}" for b in chunk) + ",")
        lines.append("};")
        lines.append(f"static const size_t {symbol}_len = {len(data)}u;")
        lines.append("")
    lines.extend([
        "struct tfx_fg_dxbc_entry {",
        "  const char* macro;",
        "  const unsigned char* data;",
        "  size_t len;",
        "};",
        "",
        "static const tfx_fg_dxbc_entry k_tfx_fg_dxbc_kernels[] = {",
    ])
    for macro in KERNELS:
        symbol = "k_tfx_fg_dxbc_" + macro.removeprefix("TFX_FG_PASS_").lower()
        lines.append(f'  {{"{macro}", {symbol}, {symbol}_len}},')
    lines.extend([
        "};",
        "static const size_t k_tfx_fg_dxbc_kernel_count =",
        "    sizeof(k_tfx_fg_dxbc_kernels) / sizeof(k_tfx_fg_dxbc_kernels[0]);",
        "",
        "#endif // TIRAMISU_TFX_FG_DXBC_EMBEDDED_H",
        "",
    ])
    return "\n".join(lines).encode("utf-8")


def check_header(path: str) -> int:
    if not os.path.isfile(path):
        print(f"ERROR: {path} does not exist; run tools/gen_tfx_fg_dxbc.py",
              file=sys.stderr)
        return 1
    text = open(path, "r", encoding="utf-8").read()
    m = re.search(r'k_tfx_fg_dxbc_source_fingerprint\[\] = "([0-9a-f]{64})"',
                  text)
    if not m:
        print("ERROR: header has no source fingerprint", file=sys.stderr)
        return 1
    current = source_fingerprint()
    if m.group(1) != current:
        print("ERROR: tfx_fg_dxbc_embedded.h is stale (HLSL inputs changed); "
              "run: python3 tools/gen_tfx_fg_dxbc.py", file=sys.stderr)
        return 1
    for macro in KERNELS:
        symbol = "k_tfx_fg_dxbc_" + macro.removeprefix("TFX_FG_PASS_").lower()
        arr = re.search(re.escape(symbol) + r"\[\] = \{([^}]*)\}", text)
        if not arr:
            print(f"ERROR: {macro} blob missing from header", file=sys.stderr)
            return 1
        data = bytes(int(b, 16) for b in re.findall(r"0x([0-9a-f]{2})",
                                                    arr.group(1)))
        try:
            validate_dxbc(macro, data)
        except ValueError as e:
            print(f"ERROR: {e}", file=sys.stderr)
            return 1
    print(f"OK: {path} fingerprint current, {len(KERNELS)} cs_5_0 DXBC "
          "blobs valid")
    return 0


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(
        description="Generate or verify src/trt/fsr3_fg/tfx_fg_dxbc_embedded.h")
    parser.add_argument("--out", default=DEFAULT_OUT)
    parser.add_argument("--check", action="store_true",
                        help="Verify fingerprint + blob structure, no compiler")
    args = parser.parse_args(argv)
    if args.check:
        return check_header(args.out)
    blobs, provenance = compile_kernels()
    rendered = render_header(blobs, provenance, source_fingerprint())
    with open(args.out, "wb") as f:
        f.write(rendered)
    total = sum(len(b) for b in blobs.values())
    print(f"Wrote {args.out} ({len(rendered)} bytes, {total} bytes of DXBC "
          f"across {len(blobs)} kernels; compiler: {provenance})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
