# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/build (container_image, build_jobs).
# Changed: the container is this project's, tooling/linux-build/Dockerfile.
"""What build-environment and ui/build are built from and in: pinned files (inputs.py), Debian packages and the build container."""
import os
from pathlib import Path
import subprocess
import sys
import tomllib

REPO = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(REPO / 'tooling/build/support'), str(Path(__file__).resolve().parent)]
from deb_extract import extract  # noqa: E402,F401
from inputs import checkout, stage_file  # noqa: E402,F401


def container():
    """The build container's tag; the image is built from its recipe the first time."""
    tag = tomllib.loads((REPO / 'pins/linux-build.lock.toml').read_text())['container']['image']
    if subprocess.run(['docker', 'image', 'inspect', tag], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode:
        with (REPO / 'tooling/linux-build/Dockerfile').open('rb') as recipe:
            subprocess.run(['docker', 'build', '--platform', 'linux/amd64', '-t', tag, '-'], stdin=recipe, check=True)
    return tag


def jobs():
    count = os.cpu_count() or 1
    return str(max(1, min(int(os.environ.get('PIANO_BUILD_JOBS') or 8), count)))
