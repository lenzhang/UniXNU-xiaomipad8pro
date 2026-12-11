#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verify the Mach-O link graph without inspecting instructions."""
import re
import subprocess
import sys


def output(*args):
    return subprocess.check_output(args, text=True)


def main(library, *runners):
    for binary in (library, *runners):
        deps = output("xcrun", "otool", "-L", binary).splitlines()[1:]
        for dep in deps:
            if re.search(r"vulkan|moltenvk|nativemetalbridge|/Metal\.framework/", dep, re.I):
                raise SystemExit(f"unexpected runtime dependency {dep.strip()}")
        symbols = set(output("xcrun", "nm", "-j", binary).splitlines())
        for symbol in symbols:
            if re.match(r"^_vk[A-Z]|^_vk_(instance|device|queue)_|^_tu_(Create|QueueSubmit)", symbol):
                raise SystemExit(f"unexpected runtime entry point {symbol}")
        print(f"{output('xcrun', 'lipo', '-archs', binary).strip()} {binary}")

    symbols = set(output("xcrun", "nm", "-j", library).splitlines())
    expected = {
        "_piano_direct_translate_air", "_spirv_to_nir", "_ir3_compile_shader_nir",
        "_IOConnectCallStructMethod",
    }
    if missing := expected - symbols:
        raise SystemExit(f"required compiler or native transport symbols missing {sorted(missing)}")


if __name__ == "__main__":
    main(*sys.argv[1:])
