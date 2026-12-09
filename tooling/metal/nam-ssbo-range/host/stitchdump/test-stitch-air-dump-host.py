# SPDX-License-Identifier: GPL-2.0-or-later
"""Host checks of frontend 0155: a Signature refusal writes its stitched inputs, fail-closed.

The series is applied exactly as source/relink-plugin.sh applies it (piano edits, then frontend/*.patch). Every patch gets a
patch --dry-run before its real application. The production dump helper and the production render refusal block, before and
after 0155, compile into one small Metal/Foundation executable with NBFunction/NBLibrary stubs; the full patched frontend also
gets the same -fsyntax-only compile as the relink. No built bridge, lineage tree or tablet is needed.

Checked in fresh temporary directories and processes:
  * Signature writes the fragment, public linked and private linked NBFunction metallib bytes, an index with the original why,
    every function name and each written file's SHA-256; NBLOG/NSError gain only " dump <dir>/<pid>-<n>";
  * another link problem writes nothing and is byte-identical to the old refusal;
  * one process writes eight indexes, not ten; names are ASCII-safe and at most 64 bytes;
  * an unwritable directory and an exclusive index collision leave the old refusal text and nil result unchanged, without crashes.
"""
import hashlib
import os
from pathlib import Path
import platform
import re
import shutil
import stat
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[5]
NAM = ROOT / "tooling/metal/nam-ssbo-range"
HERE = NAM / "host/stitchdump"
FRONTEND = NAM / "source/build/c179-frontend-inputs/piano/tooling/metal/turnip-a830/frontend"
BASE = NAM / "source/build/c179-frontend-inputs/AdrenoMetal/NativeBridgeMetalFrontend.mm"
LAST_PATCH = "0155-frontend-stitch-signature-dump.patch"
HELPER_START = "// UniXNU-piano (0155): keep the inputs of a stitching Signature refusal."
METHOD_START = "- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:"
REFUSAL_START = " if(!handle) {\n  // The tail of the text (what a client's problem row keeps)"
REFUSAL_END = " NBRenderPipeline *state=[NBRenderPipeline new];state.handle=handle;state.label=d.label;"


def run(command, **kwargs):
    result = subprocess.run(command, capture_output=True, text=True, timeout=45, **kwargs)
    if result.returncode:
        shown = " ".join(str(part) for part in command)[:400]
        raise AssertionError(f"command failed ({result.returncode}): {shown}\nstdout:\n{result.stdout}\nstderr:\n{result.stderr}")
    return result


def apply_patch(patch, target, env):
    # Dry-run against the exact state on which the real patch is then applied, as relink's ordered series requires.
    for extra in (["--dry-run"], []):
        with patch.open("rb") as source:
            run(["/usr/bin/patch", *extra, "-f", "-s", "-F", "0", "-V", "never", "-r", "/dev/null", str(target)],
                stdin=source, env={**env, "LC_ALL": "C"})


def patched_frontend(work, after):
    patches = sorted(FRONTEND.glob("*.patch"))
    names = [patch.name for patch in patches]
    if LAST_PATCH not in names:
        raise AssertionError(f"{LAST_PATCH} is absent")
    if not after:
        patches = patches[:names.index(LAST_PATCH)]
    target = work / f"frontend-{'after' if after else 'before'}.mm"
    env = {key: value for key, value in os.environ.items() if key != "NMB_FRAME_ROWS"}
    run(["python3", "-B", str(FRONTEND / "piano-frontend-patch.py"), str(BASE), str(target)], env=env)
    for patch in patches:
        apply_patch(patch, target, env)
    return target


def refusal(source):
    begin = source.index(REFUSAL_START)
    return source[begin:source.index(REFUSAL_END, begin)]


def build_host(work, before_source, after_source):
    if HELPER_START in before_source:
        raise AssertionError("the pre-0155 frontend contains the dump helper")
    begin = after_source.index(HELPER_START)
    helper = after_source[begin:after_source.index(METHOD_START, begin)]
    for needed in ("O_WRONLY|O_CREAT|O_EXCL", "number>=8", "CC_SHA256", "NSTemporaryDirectory()",
                   'stringByAppendingPathComponent:@"nam-stitched"', 'containsString:@"problem: Signature"'):
        if needed not in helper:
            raise AssertionError(f"production helper lacks {needed}")
    fixture = (HERE / "stitch_dump_host.mm").read_text()
    fixture = fixture.replace("// @PRODUCTION_STITCH_HELPER@", helper)
    fixture = fixture.replace("// @PRODUCTION_BEFORE_REFUSAL@", refusal(before_source))
    fixture = fixture.replace("// @PRODUCTION_AFTER_REFUSAL@", refusal(after_source))
    generated = work / "stitch_dump_host.mm"
    executable = work / "stitch-dump-host"
    generated.write_text(fixture)
    arch = "arm64" if platform.machine() == "arm64" else "x86_64"
    run(["xcrun", "clang++", "-target", f"{arch}-apple-macos14.0", "-fobjc-arc", "-O1", "-std=c++17",
         "-Wall", "-Wextra", "-Werror", "-Wno-deprecated-declarations", "-x", "objective-c++", str(generated), "-o", str(executable),
         "-framework", "Foundation", "-framework", "Metal"])
    return executable


def syntax_check(source):
    sdk = run(["xcrun", "--sdk", "macosx", "--show-sdk-path"]).stdout.strip()
    run(["xcrun", "clang++", "-target", "arm64e-apple-macos14.0", "-isysroot", sdk, "-fobjc-arc", "-O2",
         "-std=c++17", "-Wno-deprecated-declarations", "-Wno-unguarded-availability-new",
         "-fno-objc-msgsend-selector-stubs", "-fsyntax-only", "-x", "objective-c++",
         "-I", str(BASE.parent), "-I", str(FRONTEND), str(source)])


def invoke(executable, variant, scenario, root, sandbox=False):
    root.mkdir(parents=True, exist_ok=True)
    command = [str(executable), variant, scenario]
    if sandbox:
        tool = shutil.which("sandbox-exec")
        if not tool:
            raise AssertionError("sandbox-exec is required for the unwritable-directory check")
        import json
        profile = f'(version 1)(allow default)(deny file-write* (subpath {json.dumps(str(root))}))'
        command = [tool, "-p", profile, *command]
    env = {**os.environ, "TMPDIR": str(root) + os.sep}
    return run(command, env=env).stdout


def fields(output):
    answer = {}
    for line in output.splitlines():
        key, value = line.split("=", 1)
        if key in answer:
            raise AssertionError(f"repeated output field {key}: {output}")
        answer[key] = value
    return answer


def check_same_refusal(before, after):
    if before != after:
        raise AssertionError(f"refusal changed without a completed index\nbefore:\n{before}\nafter:\n{after}")


def check_dump_suffix(before, after):
    for key in ("domain", "code"):
        if before[key] != after[key]:
            raise AssertionError(f"NSError {key} changed")
    suffix = after["error"][len(before["error"]):] if after["error"].startswith(before["error"]) else ""
    if not re.fullmatch(r" dump .*/nam-stitched/[0-9]+-1", suffix):
        raise AssertionError(f"bad or missing dump suffix: {after['error']}")
    if after["log"] != before["log"] + suffix:
        raise AssertionError("NBLOG and NSError did not receive the same sole suffix")
    directory, stem = suffix[len(" dump "):].rsplit("/", 1)
    return Path(directory), stem


def main():
    with tempfile.TemporaryDirectory(prefix="nam-stitch-dump-") as temporary:
        work = Path(temporary).resolve()
        before_path = patched_frontend(work, False)
        after_path = patched_frontend(work, True)
        before_source = before_path.read_text()
        after_source = after_path.read_text()
        executable = build_host(work, before_source, after_source)
        syntax_check(after_path)
        print("PASS 0001-0155 dry-run/apply, production-block host build and full frontend syntax")

        cases = work / "cases"
        before_out = invoke(executable, "before", "signature", cases / "signature-before")
        after_out = invoke(executable, "after", "signature", cases / "signature-after")
        before = fields(before_out)
        after = fields(after_out)
        directory, stem = check_dump_suffix(before, after)
        if directory != cases / "signature-after/nam-stitched":
            raise AssertionError(f"dump is outside TMPDIR/nam-stitched: {directory}")
        expected = {
            f"{stem}-frag-custom_effect_fragment.metallib": b"MTLB fragment bytes",
            f"{stem}-linked-public_fn.metallib": b"MTLB public linked bytes",
            f"{stem}-linked-custom_fn.metallib": b"MTLB stitched private bytes",
        }
        for name, contents in expected.items():
            path = directory / name
            if path.read_bytes() != contents:
                raise AssertionError(f"wrong bytes in {name}")
            if stat.S_IMODE(path.stat().st_mode) != 0o600:
                raise AssertionError(f"wrong mode on {name}")
        if stat.S_IMODE(directory.stat().st_mode) != 0o700:
            raise AssertionError("dump directory is not 0700")
        files = sorted(path.name for path in directory.iterdir())
        if files != sorted([*expected, f"{stem}.txt"]):
            raise AssertionError(f"unexpected dump files: {files}")
        report = (directory / f"{stem}.txt").read_text().splitlines()
        original_why = before["error"].removeprefix("render pipeline: ")
        if report[0] != original_why:
            raise AssertionError("index does not start with the original, suffix-free why")
        for name in ("fragment custom_effect_fragment", "linked public_fn", "linked foreign/name", "private custom_fn"):
            if name not in report:
                raise AssertionError(f"index lacks function row {name}")
        for name, contents in expected.items():
            row = f"sha256 {name} {hashlib.sha256(contents).hexdigest()}"
            if row not in report:
                raise AssertionError(f"index lacks {row}")
        if any("foreign" in name for name in files):
            raise AssertionError("a foreign function was dumped as NBFunction")
        if list((cases / "signature-before").iterdir()):
            raise AssertionError("pre-0155 refusal wrote files")
        print("PASS Signature dumps fragment/public/private bytes, names, hashes and original why; only one suffix")

        other_before = invoke(executable, "before", "other", cases / "other-before")
        other_root = cases / "other-after"
        other_after = invoke(executable, "after", "other", other_root)
        check_same_refusal(other_before, other_after)
        if list(other_root.iterdir()):
            raise AssertionError("a non-Signature refusal wrote files")
        print("PASS non-Signature refusal is byte-identical and writes nothing")

        cap_root = cases / "cap"
        cap_output = invoke(executable, "after", "cap", cap_root)
        errors = [line.split("=", 1)[1] for line in cap_output.splitlines()]
        if len(errors) != 10:
            raise AssertionError("cap mode did not return ten nil/NSError refusals")
        if any(" dump " not in error for error in errors[:8]) or any(" dump " in error for error in errors[8:]):
            raise AssertionError(f"the eight-dump cap is wrong: {errors}")
        for number, error in enumerate(errors[:8], 1):
            if not error.endswith(f"-{number}"):
                raise AssertionError(f"dump {number} has the wrong stem: {error}")
        indexes = list((cap_root / "nam-stitched").glob("*.txt"))
        libraries = list((cap_root / "nam-stitched").glob("*.metallib"))
        if len(indexes) != 8 or len(libraries) != 24:
            raise AssertionError(f"cap left {len(indexes)} indexes and {len(libraries)} libraries")
        print("PASS per-process atomic cap: eight complete dumps, ninth and tenth unchanged")

        names_root = cases / "names"
        named = fields(invoke(executable, "after", "names", names_root))
        match = re.search(r" dump .*/nam-stitched/([0-9]+-1)$", named["error"])
        if not match:
            raise AssertionError("unusual-name case wrote no index")
        safe = ("bad__" + "x" * 70 + "_")[:64]
        safe_file = names_root / "nam-stitched" / f"{match.group(1)}-linked-{safe}.metallib"
        if not safe_file.is_file() or len(safe) != 64 or not re.fullmatch(r"[A-Za-z0-9_.-]+", safe):
            raise AssertionError(f"sanitised linked filename is absent or wrong: {safe_file}")
        print("PASS linked names are restricted to [A-Za-z0-9_.-] and 64 bytes")

        unwritable_before = invoke(executable, "before", "signature", cases / "unwritable-before")
        unwritable_root = cases / "unwritable-after"
        unwritable_dir = unwritable_root / "nam-stitched"
        unwritable_dir.mkdir(parents=True)
        unwritable_dir.chmod(0o500)
        unwritable_after = invoke(executable, "after", "signature", unwritable_root, sandbox=True)
        check_same_refusal(unwritable_before, unwritable_after)
        if list(unwritable_dir.iterdir()):
            raise AssertionError("unwritable directory acquired dump files")
        print("PASS unwritable directory: same domain/code/NBLOG/NSError, nil result, no crash")

        collision_before = invoke(executable, "before", "signature", cases / "collision-before")
        collision_root = cases / "collision-after"
        collision_after = invoke(executable, "after", "index-collision", collision_root)
        check_same_refusal(collision_before, collision_after)
        collisions = list((collision_root / "nam-stitched").glob("*.txt"))
        if len(collisions) != 1 or collisions[0].read_bytes() != b"keep":
            raise AssertionError("O_EXCL index collision overwrote a file or added a suffix")
        print("PASS existing index is exclusive and unchanged; no dump suffix without a written index")

    print("RESULT PASS")


if __name__ == "__main__":
    main()
