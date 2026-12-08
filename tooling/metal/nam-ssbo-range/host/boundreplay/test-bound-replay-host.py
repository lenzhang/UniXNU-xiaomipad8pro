# SPDX-License-Identifier: GPL-2.0-or-later
"""Host check of the A830 bound replay default for the INSTALLED lineage of NativeAdrenoMetal.

source/bridge-inputs/patches/render-icb-a830-bound-replay-installed.patch applies to the translator tree the installed
NativeAdrenoMetal (5b611f03) was built from (tree digest 3918bba5...), not to the manifest's tree. The patch is applied
with -F 0 to the excerpt of that tree's executions.rs beside this test (host/boundreplay/installed-lineage/executions.rs);
the result must equal executions-after-the-patch.rs. The blocks the patch adds or changes are then taken from the patched
text VERBATIM (`fn bound_replay_forms`, the `mod diag` readers of M2V_REPLAY_LARGE / M2V_REPLAY_BOUND, and the `let forms
= match step ...` statement), compiled beside small stand-ins for `Device`, `DriverId` and `BufferForms`, and run for a table
of devices, environments and host-step flags, each in a process of its own (the readers cache the environment).

The `cfg!(target_os = "macos")` term is exercised by a second and a third executable in which that one expression is
replaced by a constant (`true`, and `false` for every other system): the `true` one must answer exactly as the verbatim
one does on this Mac, and the `false` one must take the large-buffer form everywhere. Ten broken variants of the blocks
(driver, device id and host-step terms dropped, M2V_REPLAY_LARGE alone deciding, bound wherever the device term holds, a
reader inverted or pointing elsewhere) must each disagree with the table at least once, compiled as another system so that
a system term replaced by `true` is seen too.

With a translator tree as the argument (`TREE=<installed-lineage translator>` or argv[1]), the excerpt's regions must be
contiguous runs of that tree's executions.rs, the patch must apply to the whole file, and the blocks taken from the patched
file must equal the ones taken from the patched excerpt. Needs a rustc; no built bridge, no tablet.

Rule checked: a host step's draws take the bound form on macOS + Turnip + Adreno 830 (device id 0x44050000 or 0x44050001);
M2V_REPLAY_LARGE=1 gives the large-buffer form on every device, before the two others; M2V_REPLAY_BOUND=1 still gives the
bound form on every device and changes nothing where it is the default; a step that is not the host step's stays bound.
"""

import json
import os
from pathlib import Path
import pwd
import shutil
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[5]
NAM = ROOT / "tooling/metal/nam-ssbo-range"
PATCH = NAM / "source/bridge-inputs/patches/render-icb-a830-bound-replay-installed.patch"
BEFORE = NAM / "host/boundreplay/installed-lineage/executions.rs"
AFTER = NAM / "host/boundreplay/installed-lineage/executions-after-the-patch.rs"
REL = Path("crates/metal2vulkan-runtime/src/render/executions.rs")
A830 = (0x44050000, 0x44050001)

HARNESS = r'''#![allow(dead_code)]
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum DriverId { MESA_TURNIP, MOLTENVK }
#[derive(Debug)]
pub enum BufferForms { Large, Bound }
pub struct DeviceDescription { pub driver_id: Option<DriverId>, pub device_id: u32 }
pub struct DeviceProperties { pub description: DeviceDescription }
pub struct Device(pub DeviceProperties);
impl Device { pub fn properties(&self) -> &DeviceProperties { &self.0 } }
fn choose(device: &Device, step: bool) -> BufferForms {
%FORMS%
    forms
}
%DIAG%
%BOUND%
pub fn main() {
    let args: Vec<String> = std::env::args().collect();
    let driver = match args[1].as_str() {
        "turnip" => Some(DriverId::MESA_TURNIP),
        "moltenvk" => Some(DriverId::MOLTENVK),
        "none" => None,
        other => panic!("unknown driver {other}"),
    };
    let description = DeviceDescription {
        driver_id: driver,
        device_id: u32::from_str_radix(&args[2], 16).unwrap(),
    };
    let step = args[3] == "1";
    println!("{:?}", choose(&Device(DeviceProperties { description }), step));
}
'''

DEVICES = [("turnip", 0x44050001), ("turnip", 0x44050000), ("turnip", 0x43050A01),
           ("moltenvk", 0x44050001), ("none", 0x44050001)]
ENVIRONMENTS = {
    "nothing": {},
    "LARGE=1": {"M2V_REPLAY_LARGE": "1"},
    "LARGE=' 1 '": {"M2V_REPLAY_LARGE": " 1 "},
    "LARGE=0": {"M2V_REPLAY_LARGE": "0"},
    "LARGE=''": {"M2V_REPLAY_LARGE": ""},
    "LARGE=true": {"M2V_REPLAY_LARGE": "true"},
    "BOUND=1": {"M2V_REPLAY_BOUND": "1"},
    "BOUND=0": {"M2V_REPLAY_BOUND": "0"},
    "BOUND=1 LARGE=1": {"M2V_REPLAY_BOUND": "1", "M2V_REPLAY_LARGE": "1"},
}
MUTATIONS = [
    ("no driver term", "bound", "        && gpu.driver_id == Some(DriverId::MESA_TURNIP)\n", ""),
    ("no device id term", "bound", "\n        && matches!(gpu.device_id, 0x4405_0000 | 0x4405_0001)", ""),
    ("system term always true", "bound", 'cfg!(target_os = "macos")', "true"),
    ("M2V_REPLAY_LARGE inverted", "forms", "&& (diag::replay_large()", "&& (!diag::replay_large()"),
    ("M2V_REPLAY_BOUND unread", "forms", "bound_replay_forms(&device) || diag::replay_bound()", "bound_replay_forms(&device)"),
    ("not only host steps", "forms", "match step\n", "match true\n"),
    ("M2V_REPLAY_LARGE alone decides", "forms", "&& (diag::replay_large()",
     "&& (!bound_replay_forms(&device) && diag::replay_large()"),
    ("bound wherever the device term holds, host step or not", "forms", "match step\n", "match !bound_replay_forms(&device)\n"),
    ("M2V_REPLAY_LARGE read elsewhere", "diag", 'var("M2V_REPLAY_LARGE")', 'var("M2V_REPLAY_LARGE_X")'),
    ("M2V_REPLAY_BOUND read elsewhere", "diag", 'var("M2V_REPLAY_BOUND")', 'var("M2V_REPLAY_BOUND_X")'),
]


def oracle(macos, driver, device_id, environment, step):
    """The rule in words (see the module docstring)."""
    forced_large = environment.get("M2V_REPLAY_LARGE", "").strip() == "1"
    bound = ((macos and driver == "turnip" and device_id in A830)
             or environment.get("M2V_REPLAY_BOUND", "").strip() == "1")
    if not step:
        return "bound"
    return "large" if forced_large or not bound else "bound"


def apply_patch(tree, patch):
    reject = tree.parent / "reject"
    result = subprocess.run(["/usr/bin/patch", "-f", "-F", "0", "-V", "never", "-r", str(reject), "-p1", "-d", str(tree)],
                            input=patch, capture_output=True)
    if result.returncode or (reject.exists() and reject.stat().st_size):
        raise RuntimeError(f"the patch did not apply to {tree}: rc={result.returncode}\n{result.stdout.decode()}{result.stderr.decode()}")


def block(lines, start, end):
    """The lines from the first one that starts with `start` to the next one that is exactly `end`, both included."""
    first = next(i for i, line in enumerate(lines) if line.startswith(start))
    last = next(i for i in range(first + 1, len(lines)) if lines[i].rstrip("\n") == end)
    return "".join(lines[first:last + 1])


def blocks(text):
    lines = text.splitlines(keepends=True)
    found = {
        "bound": block(lines, "fn bound_replay_forms(device: &Device) -> bool {", "}"),
        "diag": block(lines, "mod diag {", "}"),
        "forms": block(lines, "        let forms = match step", "        };"),
    }
    for needle in ('cfg!(target_os = "macos")', "0x4405_0000 | 0x4405_0001", "DriverId::MESA_TURNIP"):
        assert found["bound"].count(needle) == 1, needle
    assert found["forms"].count("&& (diag::replay_large()") == 1
    assert found["forms"].count("|| !(bound_replay_forms(&device) || diag::replay_bound())") == 1
    for name in ("M2V_REPLAY_LARGE", "M2V_REPLAY_BOUND"):
        assert found["diag"].count(f'var("{name}")') == 1, name
    return found


def source(found, macos):
    parts = dict(found)
    if macos is not None:
        parts["bound"] = parts["bound"].replace('cfg!(target_os = "macos")', "MACOS")
    return HARNESS.replace("%FORMS%", parts["forms"]).replace("%DIAG%", parts["diag"]) \
        .replace("%BOUND%", (f"const MACOS: bool = {str(macos).lower()};\n" if macos is not None else "") + parts["bound"])


def compile(compiler, work, name, found, macos=None, mutation=None):
    parts = {key: value for key, value in found.items()}
    if mutation:
        label, where, old, new = mutation
        assert parts[where].count(old) == 1, (label, old)
        parts[where] = parts[where].replace(old, new)
    path = work / f"{name}.rs"
    path.write_text(source(parts, macos))
    executable = work / name
    subprocess.run([str(compiler), "--edition", "2021", "-o", str(executable), str(path)], check=True, capture_output=True)
    return executable


def answer(executable, driver, device_id, environment, step):
    result = subprocess.run([str(executable), driver, f"{device_id:x}", "1" if step else "0"],
                            env=dict({k: v for k, v in os.environ.items() if not k.startswith("M2V_REPLAY")}, **environment),
                            capture_output=True, text=True, timeout=60)
    if result.returncode:
        raise RuntimeError(f"{executable.name} {driver} {device_id:x} {environment}: {result.stderr}")
    return result.stdout.strip().lower()


def cases(macos=True):
    for driver, device_id in DEVICES:
        for label, environment in ENVIRONMENTS.items():
            for step in (True, False):
                yield (driver, device_id, environment, step), oracle(macos, driver, device_id, environment, step), label


def check(executable, macos, name):
    """Every case answers as the rule says; for a broken variant the list of the cases where it does not is returned."""
    mismatches = []
    table = list(cases(macos))
    for (driver, device_id, environment, step), expected, label in table:
        got = answer(executable, driver, device_id, environment, step)
        if got != expected:
            mismatches.append(f"{driver} {device_id:x} [{label}] step={int(step)}: {got}, the rule says {expected}")
    print(f"{'PASS' if not mismatches else '    '} {name}: {len(table)} cases, {len(mismatches)} differ from the rule")
    return mismatches


def regions(text):
    """The excerpt's regions: its lines without the leading comment and the [...] separators, split at those separators."""
    body, split = [], []
    for line in text.splitlines(keepends=True):
        if line.startswith("// [...]"):
            split.append(body)
            body = []
        elif not (line.startswith("// ") and not body):
            body.append(line)
    split.append(body)
    return ["".join(region) for region in split]


def rustc():
    """The bridge's own toolchain (the manifest names it), where rustup keeps it: the self-test runner empties HOME, so the
    directory is taken from RUSTUP_HOME, the passwd entry, or PATH, in that order."""
    toolchain = json.loads((NAM / "source/bridge-inputs/bridge-manifest.json").read_text())["rust_toolchain"]
    homes = [os.environ.get("RUSTUP_HOME"), Path.home() / ".rustup", Path(pwd.getpwuid(os.getuid()).pw_dir) / ".rustup"]
    for home in homes:
        found = sorted(Path(home).glob(f"toolchains/{toolchain}*/bin/rustc")) if home and Path(home).is_dir() else []
        if found:
            return found[0]
    found = shutil.which("rustc")
    if not found:
        raise RuntimeError(f"no rustc: the check compiles the patch's Rust blocks (no rustup toolchain {toolchain}, none on PATH)")
    return found


def main():
    named = os.environ.get("TREE") or (sys.argv[1] if len(sys.argv) > 1 else "")
    tree = Path(named) if named else None
    compiler = rustc()
    print(f"rustc: {compiler}")
    with tempfile.TemporaryDirectory(prefix="bound-replay-") as temp:
        work = Path(temp)
        excerpt = work / "excerpt" / REL
        excerpt.parent.mkdir(parents=True)
        excerpt.write_bytes(BEFORE.read_bytes())
        apply_patch(excerpt.parents[len(REL.parts) - 1], PATCH.read_bytes())
        patched = excerpt.read_text()
        if patched != AFTER.read_text():
            raise RuntimeError("the patch on the installed-lineage excerpt is not executions-after-the-patch.rs")
        found = blocks(patched)
        if tree:
            real = (tree / REL).read_text()
            for number, region in enumerate(regions(BEFORE.read_text()), 1):
                if region not in real:
                    raise RuntimeError(f"excerpt region {number} is not in {tree / REL}: not the installed lineage")
            whole = work / "whole" / REL
            whole.parent.mkdir(parents=True)
            whole.write_text(real)
            apply_patch(whole.parents[len(REL.parts) - 1], PATCH.read_bytes())
            after = whole.read_text()
            for number, region in enumerate(regions(patched), 1):
                if region not in after:
                    raise RuntimeError(f"patched excerpt region {number} is not in the patched {tree / REL}")
            if blocks(after) != found:
                raise RuntimeError("the blocks of the patched file differ from the patched excerpt's")
            print(f"PASS the patch applies to the whole of {tree / REL} and gives the excerpt's blocks")
        print(f"PASS the patch applies to the installed-lineage excerpt with -F 0 and reproduces executions-after-the-patch.rs "
              f"({len(patched.splitlines())} lines)")
        verbatim = compile(compiler, work, "verbatim", found)
        macos = compile(compiler, work, "macos", found, macos=True)
        other = compile(compiler, work, "other-system", found, macos=False)
        for executable, name in ((verbatim, "the verbatim blocks on this Mac"), (macos, "the blocks with cfg! replaced by true")):
            if check(executable, True, name):
                raise RuntimeError(f"{name} disagrees with the rule")
        if check(other, False, "the blocks with cfg! replaced by false"):
            raise RuntimeError("another system must take the large-buffer form everywhere")
        for label, device, environment, step in (("turnip", 0x44050001, {}, True), ("turnip", 0x44050001, ENVIRONMENTS["LARGE=1"], True),
                                                 ("moltenvk", 0x44050001, {}, True), ("moltenvk", 0x44050001, ENVIRONMENTS["BOUND=1"], True)):
            print(f"  {label} {device:x} {environment or 'no environment'} host step -> "
                  f"{answer(verbatim, label, device, environment, step)}")
        for mutation in MUTATIONS:
            # The system term is seen only where it can be false: that variant is compiled as another system.
            elsewhere = mutation[0].startswith("system term")
            variant = compile(compiler, work, f"mutant-{MUTATIONS.index(mutation)}", found, macos=elsewhere, mutation=mutation)
            if not check(variant, not elsewhere, f"broken variant{'' if not elsewhere else ' (as another system)'}: {mutation[0]}"):
                raise RuntimeError(f"the broken variant '{mutation[0]}' answers as the rule on every case: the table cannot see it")
    print("RESULT PASS")


if __name__ == "__main__":
    main()
