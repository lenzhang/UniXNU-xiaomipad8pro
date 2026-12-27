#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
import os
import pwd
import shutil
import subprocess
import sys
from pathlib import Path
from tempfile import TemporaryDirectory

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}


def _candidate_builds():
    repo = Path(__file__).resolve().parents[4]
    roots = [repo]
    git_common = subprocess.run(
        ["git", "-C", str(repo), "rev-parse", "--git-common-dir"], env=GIT_ENV,
        capture_output=True, text=True, check=False,
    )
    if git_common.returncode == 0:
        common_dir = Path(git_common.stdout.strip())
        if not common_dir.is_absolute():
            common_dir = (repo / common_dir).resolve()
        common_root = common_dir.parent
        if common_root not in roots:
            roots.append(common_root)
    user_home = Path(pwd.getpwuid(os.getuid()).pw_dir)
    for worktree in ("wt-land-check", "wt-nam-s37"):
        wt = user_home / "scratch" / worktree
        if wt not in roots:
            roots.append(wt)
    for root in roots:
        for arch in ("arm64", "arm64e"):
            yield root / "out/direct-a830" / arch


def _resolve_defaults():
    validator = shutil.which("spirv-val")
    if not validator and Path("/opt/homebrew/bin/spirv-val").is_file():
        validator = "/opt/homebrew/bin/spirv-val"
    if not validator:
        return None, "spirv-val not found in PATH or /opt/homebrew/bin"

    explicit = os.environ.get("DIRECT_A830_BUILD")
    candidates = [Path(explicit)] if explicit else list(_candidate_builds())
    for build in candidates:
        base = build / "src/piano-direct-a830"
        runner = base / "piano-direct-metal-compute"
        library = base / "intersector.metallib"
        if runner.is_file() and library.is_file():
            return (str(runner), validator, str(library)), None
    if explicit:
        raise SystemExit(f"FAIL: DIRECT_A830_BUILD lacks runner/intersector.metallib: {explicit}")
    return None, "direct-a830 build with piano-direct-metal-compute and intersector.metallib not found"


def main(runner, validator, library):
    with TemporaryDirectory(prefix="direct-rt-spirv-") as work:
        for entry in ("trace_primitive", "trace_instanced", "trace_paths", "trace_to_texture"):
            spirv = Path(work) / f"{entry}.spv"
            subprocess.run(
                [runner, "--compile", library, entry, "64", "1", "1", "--emit-spirv", spirv],
                check=True,
            )
            subprocess.run([validator, "--target-env", "vulkan1.2", spirv], check=True)


if __name__ == "__main__":
    if len(sys.argv) == 1:
        resolved, reason = _resolve_defaults()
        if resolved is None:
            print(f"SKIP: {reason}")
            sys.exit(0)
        main(*resolved)
    elif len(sys.argv) == 4:
        main(*sys.argv[1:])
    else:
        raise SystemExit(f"usage: {sys.argv[0]} [RUNNER VALIDATOR LIBRARY]")
