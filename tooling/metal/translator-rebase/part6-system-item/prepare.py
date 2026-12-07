#!/usr/bin/env python3
"""Prepare the pad1 Part 6 package inputs and replay its GPU files in a host directory."""

import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import runpy
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
from types import SimpleNamespace

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[3]
sys.path.insert(0, str(REPO / "tooling/w49-ultimate-installer"))
import pad_userland as userland
import pad_userland_gate as gate

MANIFEST = json.loads((HERE / "manifest.json").read_text())
BUNDLE = MANIFEST["bundle"]
FILES = MANIFEST["files"]
OWNER = MANIFEST["owner"]
SEAL = "Contents/_CodeSignature/CodeResources"
ADDON = gate.ADRENO_ADDON.removesuffix("MacOS/")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def digest(path, expected):
    require(userland.sum_file(path) == expected, f"SHA-256 differs: {path}")


def verify_bundle(bundle, *, before=False):
    prefix = "before_" if before else ""
    actual = {str(path.relative_to(bundle)) for path in bundle.rglob("*") if not path.is_dir()}
    expected = {name for name, pin in FILES.items() if pin[prefix + "sha256"] is not None}
    require(actual == expected, f"Unexpected bundle contents: {bundle}")
    for name in sorted(expected):
        pin, path = FILES[name], bundle / name
        require(path.is_file() and path.resolve() == path, f"Expected regular file: {path}")
        digest(path, pin[prefix + "sha256"])
        require(stat.S_IMODE(path.stat().st_mode) == int(pin["mode"], 8), f"Mode differs: {path}")
        if "arch" in pin:
            require(gate.signatures(path) == {pin["arch"]: pin[prefix + "cdhash"]}, f"CDHash differs: {path}")
            uuid = subprocess.check_output(["xcrun", "dwarfdump", "--uuid", path], text=True).split()
            require(uuid[:3] == ["UUID:", pin[prefix + "uuid"], f'({pin["arch"]})'], f"UUID differs: {path}")
    if not before:
        subprocess.run(["/usr/bin/codesign", "--verify", "--deep", "--strict", bundle], check=True)


def build_trust(record, old_cache):
    c179 = runpy.run_path(str(REPO / "tooling/persist/c179/mk-esp-c179.py"))
    builder = runpy.run_path(str(REPO / "tooling/k27/stage-soft-metal.py"))["trust_bundle"]
    modules, groups = c179["parse_trust"](old_cache, "pad1 r5u9k")
    before = {value.hex() for group in groups for value in group}
    previous = {pin["before_cdhash"] for pin in FILES.values() if "arch" in pin}
    additions = {pin["cdhash"] for pin in FILES.values() if "arch" in pin}
    require(previous <= before and additions.isdisjoint(before), "Unexpected installed trust coverage")
    print("PASS 3 installed CDHashes present and 3 Part 6 CDHashes absent")

    # Bind the split to the sealed w49 receipt. Generic stage.add_trust checks a
    # different UUID on this exact input even though the recorded entries agree.
    offsets = struct.unpack_from("<40I", old_cache, 4)
    require(len(modules) == 40 and [value.hex() for value in groups[0]] == record["trust"]["additive_cdhashes"],
            "Release trust module differs from the w49 record")
    shift = len(modules[0]) + 4
    vendor = struct.pack("<40I", 39, *(offset - shift for offset in offsets[1:])) + b"".join(modules[1:])
    digest_value = sha256(vendor).hexdigest()
    require(digest_value == record["trust"]["archive"]["sha256"], "Pinned vendor trust bytes differ")
    entries = set(groups[0]) | {bytes.fromhex(value) for value in additions}
    new_cache, new_modules, new_groups = c179["build_trust"](builder, vendor, modules[1:], entries)
    after = {value.hex() for group in new_groups for value in group}
    require(len(new_modules) == 40 and after == before | additions, "Trust delta differs")
    print(f"PASS candidate cache adds exactly 3 CDHashes ({len(before)} to {len(after)}); 39 vendor modules match")
    return before, after, new_cache


def gpu_rows(manifest):
    rows = gate.installed_manifest(manifest).values()
    selected = [row for row in rows if row[8].startswith((BUNDLE + "/", ADDON))]
    require(all(row[1] in ("file", "link") for row in selected), "Unexpected GPU job in host fixture")
    return selected


def dry_run(old_stage, old_layout, new_manifest, uploads, work):
    """Use the real w49 file installer with the pinned GPU rows and a fake Data root."""
    stage = work / "stage"
    root = work / "root"
    stage.mkdir()
    root.mkdir()
    bin_dir = work / "bin"
    bin_dir.mkdir()
    for name, command in (("logger", "exit 0"), ("launchctl", "exit 99")):
        stub = bin_dir / name
        stub.write_text(f"#!/bin/sh\n{command}\n")
        stub.chmod(0o755)
    env = {"PATH": f"{bin_dir}:/usr/bin:/bin:/usr/sbin:/sbin", "LC_ALL": "C",
           "PIANO_USERLAND_ROOT": str(root), "PIANO_USERLAND_STAGE": str(stage), "PIANO_USERLAND_NOCHOWN": "1"}
    installer = old_stage / "install.sh"

    def install(layout, files):
        rows = gpu_rows(layout)
        for row in rows:
            relative = row[7]
            path = stage / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            source = files[relative].source if relative in files else old_stage / relative
            shutil.copyfile(source, path)
            digest(path, row[6])
        (stage / "manifest.tsv").write_text("".join("\t".join(row) + "\n" for row in rows))
        for mode in ("--live", "--check"):
            subprocess.run(["/bin/sh", installer, mode], env=env, check=True, timeout=30)

    local_bundle = root / BUNDLE.lstrip("/")
    install(old_layout, {})
    verify_bundle(local_bundle, before=True)
    print("PASS host installed-layout control and original add-on links", flush=True)
    install(new_manifest, uploads)
    verify_bundle(local_bundle)
    print("PASS host apply read-back of the sealed bundle and add-on links", flush=True)
    install(old_layout, {})
    verify_bundle(local_bundle, before=True)
    # The release installer retires the file and leaves its empty parent directory.
    (local_bundle / SEAL).parent.rmdir()
    print("PASS host revert read-back restores original files, modes and links and retires CodeResources", flush=True)


def prepare(build, archive, output):
    pin = MANIFEST["predecessor"]
    pad = build / "pad1"
    esp = pad / "esp-w49-ultimate-r5u9k-daily"
    old = pad / "userland-w49-ultimate-r5u9k"
    old_stage = old / "stage"
    digest(esp / "esp.json", pin["esp_record_sha256"])
    record = json.loads((esp / "esp.json").read_text())
    require(record["sha256"] == pin["esp_sha256"], "Unexpected installed ESP")
    cache = esp / "kernel.macho.trustcache"
    digest(cache, pin["trust_sha256"])
    for name, key in (("manifest.tsv", "manifest_sha256"), ("SHA256SUMS", "sums_sha256"),
                      ("install.sh", "install_sh_sha256")):
        digest(old_stage / name, record["deployment_stage"][key])
    digest(old_stage / "manifest.tsv", pin["stage_manifest_sha256"])
    digest(archive, MANIFEST["candidate_tar_sha256"])
    original = userland.deployment(old, expected_sha=pin["deployment_sha256"])
    records = json.loads((pad / "bindings-r5u9k/userland-records.json").read_text())
    released, = [entry for entry in records["releases"] if pin["esp_sha256"] in entry["esp_sha256"]]
    require(released["deployment_sha256"] == pin["deployment_sha256"], "Unexpected release deployment record")
    print("PASS sealed ESP, trust, stage and deployment inputs")
    before, after, updated_cache = build_trust(record, cache.read_bytes())

    with tempfile.TemporaryDirectory(prefix=".nam2-part6-", dir=output.parent) as directory:
        work = Path(directory)
        item = work / "item"
        shutil.copytree(old / "root", item / "root")
        bundle = item / "root" / BUNDLE.lstrip("/")
        verify_bundle(bundle, before=True)
        # Only the byte-pinned release tar reaches here. Extract it over the old bundle
        # so the package and codesign check see the real installed destination.
        with tarfile.open(archive) as payload:
            payload.extractall(bundle.parent, filter="data")
        verify_bundle(bundle)
        print("PASS original file identities and five sealed Part 6 files")

        changes = {}
        for name, entry in FILES.items():
            if entry["sha256"] != entry["before_sha256"]:
                dest = f"{BUNDLE}/{name}"
                changes[dest.casefold()] = userland.File(dest, entry["sha256"], entry["mode"], OWNER, bundle / name)
        combined = {**original, **changes}
        deployment = userland.HEADER + "\n" + "".join(
            f"{file.dest}\t{file.sha}\t{file.mode}\t{file.owner}\n" for file in combined.values())
        (item / "deployment.tsv").write_text(deployment)
        candidate = userland.deployment(item)

        def expected(changed, trust):
            return gate.expected_paths(SimpleNamespace(cdhashes=trust),
                                       *gate.deployment_input(changed, records["links"], released["typed_rows"]), pad="pad1")

        gate.validate_deployment(expected(original, before), original)
        gate.validate_deployment(expected(candidate, after), candidate)
        try:
            expected(candidate, before)
        except ValueError as error:
            require("absent from the ESP trust cache" in str(error), str(error))
            print("PASS w49 verifier accepts both matching packages and rejects Part 6 on old trust")
        else:
            raise ValueError("w49 verifier accepted the candidate on old trust")

        layout = (old_stage / "manifest.tsv").read_text()
        sums = (old_stage / "SHA256SUMS").read_text()
        merged, merged_sums, uploads = userland.merge_stage(layout, sums, candidate)
        seal = changes[f"{BUNDLE}/{SEAL}".casefold()]
        undo = {**original, seal.dest.casefold(): userland.Removal(seal.dest, seal.sha)}
        reverted, reverted_sums, _ = userland.merge_stage(merged, merged_sums, undo)
        require(reverted == layout and userland.parse_checksums(reverted_sums)[0] == userland.parse_checksums(sums)[0],
                "Reverse stage delta differs from the installed stage")
        print("PASS w49 forward and reverse stage metadata", flush=True)
        dry = work / "dry-run"
        dry.mkdir()
        dry_run(old_stage, layout, merged, uploads, dry)

        (item / "kernel.macho.trustcache").write_bytes(updated_cache)
        (item / "target-installed-manifest.tsv").write_text(merged)
        (item / "target-installed-SHA256SUMS").write_text(merged_sums)
        rollback = {pin["esp_sha256"]: {"remove": [seal.dest]}}
        (item / "rollback-userland.json").write_text(json.dumps(rollback, indent=2) + "\n")
        for name in ("manifest.json", "README.md", "verify-mapped.py"):
            shutil.copyfile(HERE / name, item / name)
        names = [f"root{BUNDLE}/{name}" for name in FILES]
        names += ["manifest.json", "deployment.tsv", "kernel.macho.trustcache", "rollback-userland.json",
                  "target-installed-manifest.tsv", "target-installed-SHA256SUMS", "README.md", "verify-mapped.py"]
        (item / "SHA256SUMS").write_text(userland.checksum_text({name: userland.sum_file(item / name) for name in names}))
        item.rename(output)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("r5u9k", type=Path)
    parser.add_argument("part6_tar", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    os.umask(0o022)
    try:
        output = args.output.resolve()
        require(not output.exists(), f"Output already exists: {output}")
        prepare(args.r5u9k.resolve(), args.part6_tar.resolve(), output)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        sys.exit(f"prepare: {error}")
