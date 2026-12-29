#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The driver library cannot compile a shader, and the service's plugin can.

A client process that holds the compiler maps it at every launch, runs it beside the application's own LLVM and keeps
its caches. Usage: check_no_compiler.py CLIENT_DYLIB COMPILER_DYLIB"""
import re
import subprocess
import sys

COMPILES = {
    "SPIR-V to NIR": r"^_spirv_to_nir$",
    "NIR to A830 code": r"^_ir3_compile_shader_nir$",
    "Direct's compute lowering": r"^_compile_grid_partition$|^_piano_direct_compile_masked_storage$",
    "Direct's graphics lowering": r"^_gfx_compile_native$",
    "AIR to SPIR-V, compute": r"compile_compute_pipeline",
    "AIR to SPIR-V, graphics": r"compile_render_pipeline",
}
PLUGIN = {"_MTLCompilerCreate", "_MTLCompilerDelete", "_MTLCompilerBuildRequestWithSerializedBitcode",
          "_MTLCompilerReleaseReply"}


def symbols(path, *options):
    return subprocess.check_output(["xcrun", "nm", "-j", *options, path], text=True).splitlines()


def found(names):
    return {what for what, pattern in COMPILES.items() if any(re.search(pattern, name) for name in names)}


def main(client, compiler):
    if missing := COMPILES.keys() - found(symbols(compiler)):
        raise SystemExit(f"the compiler library lacks {sorted(missing)}: this check no longer knows the names")
    if missing := PLUGIN - set(symbols(compiler, "-gU")):
        raise SystemExit(f"the compiler library does not export {sorted(missing)}")
    if held := found(symbols(client)):
        raise SystemExit(f"{client} compiles in the client process: {sorted(held)}")
    print("no compiler in the driver library")


if __name__ == "__main__":
    main(*sys.argv[1:])
