#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check the unified ABI's exports and unresolved symbols without disassembly."""
import runpy
import subprocess
import sys
from pathlib import Path

library = sys.argv[1]
runpy.run_path(str(Path(__file__).resolve().parent.parent / "check_linkage.py"), run_name="__main__")
undefined = subprocess.check_output(["xcrun", "nm", "-u", "-j", library], text=True).splitlines()
vulkan = [symbol for symbol in undefined if symbol.startswith(("_vk", "_tu_"))]
if vulkan:
    raise SystemExit(f"unexpected Vulkan/Turnip undefined symbols: {vulkan}")

exports = set(subprocess.check_output(["xcrun", "nm", "-gU", "-j", library], text=True).splitlines())
required = {
    "_piano_render_enabled", "_piano_render_engine_create", "_piano_render_engine_create_with_transport",
    "_piano_render_pipeline_create", "_piano_render_buffer_import", "_piano_render_begin",
    "_piano_render_draw", "_piano_render_end", "_piano_render_submit", "_piano_render_set_texel_buffer",
    "_piano_render_fbf_sync_stats", "_piano_render_state_blocks_built",
}
if missing := required - exports:
    raise SystemExit(f"missing direct render ABI exports: {sorted(missing)}")
print(f"{len(vulkan)} undefined vk*/tu_* symbols; {len(required)} render entrypoints verified")
