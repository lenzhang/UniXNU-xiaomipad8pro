#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
import subprocess
import sys
from pathlib import Path
from tempfile import TemporaryDirectory


def main(runner, validator, library):
    with TemporaryDirectory(dir=".") as work:
        for entry in ("trace_primitive", "trace_instanced", "trace_paths", "trace_to_texture"):
            spirv = Path(work) / f"{entry}.spv"
            subprocess.run(
                [runner, "--compile", library, entry, "64", "1", "1", "--emit-spirv", spirv],
                check=True,
            )
            subprocess.run([validator, "--target-env", "vulkan1.2", spirv], check=True)


if __name__ == "__main__":
    main(*sys.argv[1:])
