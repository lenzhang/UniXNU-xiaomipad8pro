# SPDX-License-Identifier: GPL-2.0-or-later
"""Guard truthful device selectors and clean creation failure for every waived row.

Run against a real NAM and the A830 hostsim with NAM_TRUTH_PLUGIN, NAM_TRUTH_TURNIP
and NAM_TRUTH_SHIM, or the equivalent command-line options. --phase before records
which guards fail on claude/next; the default after phase requires every guard.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[5]
FIXTURE = ROOT / "tooling/metal/nam-ssbo-range/host/capability/capability_truth_host.mm"
SELECTORS = {
    "supportsAtomicFloat": 1,
    "supportsFP8": 0,
    "supportsMXU": 0,
    "supportsPackUnpackSmallInteger": 0,
    "supportsSIMDGroupParallelForwardProgress": 0,
    "supportsTextureMultifetch": 0,
    "supportsAtomicWaitNotify": 0,
    "maxFramebufferStorageBits": 1024,
}
ROWS = {
    "fragment-imageblock": ("imageblock",),
    "raster-order-groups": ("rasterordergroups", "raster order"),
    "mesh": ("mesh",),
    "ray-tracing": ("raytracing", "ray tracing"),
    "tile": ("tile",),
}


def run(command, **kwargs):
    return subprocess.run(command, capture_output=True, text=True, timeout=300, **kwargs)


def named(text, message, tokens):
    compact = message.lower().replace("_", "")
    return any(token in compact for token in tokens)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--plugin", default=os.environ.get("NAM_TRUTH_PLUGIN"))
    parser.add_argument("--turnip", default=os.environ.get("NAM_TRUTH_TURNIP"))
    parser.add_argument("--shim", default=os.environ.get("NAM_TRUTH_SHIM"))
    parser.add_argument("--phase", choices=("before", "after"), default="after")
    args = parser.parse_args()
    if not all((args.plugin, args.turnip, args.shim)):
        print("SKIP: set NAM_TRUTH_PLUGIN, NAM_TRUTH_TURNIP and NAM_TRUTH_SHIM to run the real NAM guard")
        return 0

    with tempfile.TemporaryDirectory(prefix="nam-capability-truth-") as temporary:
        work = Path(temporary)
        probe = work / "capability-truth"
        build = run(["xcrun", "clang++", "-target", "arm64e-apple-macos14.0", "-fobjc-arc", "-O1",
                     "-std=c++17", str(FIXTURE), "-o", str(probe), "-framework", "Foundation", "-framework", "Metal"])
        if build.returncode:
            print(build.stdout + build.stderr)
            return 1
        env = {key: value for key, value in os.environ.items() if key != "NMB_FRAME_ROWS"}
        env.update(DYLD_INSERT_LIBRARIES=str(Path(args.shim).resolve()), HOSTSIM_GPU="a830", HOSTSIM_PAGE_SIZE="4096",
                   HOSTSIM_VA="16", MESA_LOG="", NMB_LOG_STDERR="1")

        def probe_run(mode):
            cache = work / ("cache-" + mode)
            cache.mkdir()
            result = run([str(probe), str(Path(args.plugin).resolve()), str(Path(args.turnip).resolve()), str(cache), mode], env=env)
            if os.environ.get("NAM_TRUTH_VERBOSE"):
                print(f"--- {mode} stdout ---\n{result.stdout}--- {mode} stderr ---\n{result.stderr}", end="")
            return result

        failures = 0
        result = probe_run("selectors")
        lines = result.stdout.splitlines()
        for selector, expected in SELECTORS.items():
            match = next((line for line in lines if line.startswith(f"SELECTOR {selector} ")), "")
            values = dict(re.findall(r"(answered|value|missing)=(\d+)", match))
            good = (result.returncode == 0 and values.get("answered") == "1" and values.get("missing") == "0"
                    and values.get("value") == str(expected))
            if not good:
                failures += 1
            label = "PASS-AFTER" if args.phase == "after" and good else "PINNED" if good else "FAIL-BEFORE"
            if args.phase == "after" and not good:
                label = "FAIL-AFTER"
            print(f"{label} selector {selector}: want {expected}; {match or 'no result'}")

        for row_name, tokens in ROWS.items():
            result = probe_run(row_name)
            output = result.stdout + result.stderr
            line = next((line for line in result.stdout.splitlines() if line.startswith(f"ROW {row_name} ")), "")
            domain = re.search(r" domain=([^ ]+)", line)
            message = re.search(r" error=(.*)", line)
            refusals = [entry for entry in output.splitlines()
                        if "native-metal:" in entry and "refused" in entry.lower()
                        and named(output, entry, tokens)]
            good = (result.returncode == 0 and " pipeline=nil " in f" {line} " and domain and domain.group(1)
                    and message and named(output, message.group(1), tokens) and len(refusals) == 1)
            if not good:
                failures += 1
            label = "PASS-AFTER" if args.phase == "after" and good else "PINNED" if good else "FAIL-BEFORE"
            if args.phase == "after" and not good:
                label = "FAIL-AFTER"
            print(f"{label} row {row_name}: {line or 'no result'}; matching-refusals={len(refusals)}")
        print(f"RESULT {'FAIL' if failures else 'PASS'} phase={args.phase} failures={failures}")
        return bool(failures)


if __name__ == "__main__":
    raise SystemExit(main())
