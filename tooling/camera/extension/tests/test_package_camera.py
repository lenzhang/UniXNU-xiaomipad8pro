#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host tests of the ad-hoc (zero Team ID) camera package and its staging on a Mac.

Builds the package from the checked-in prebuilt/mac extension with the real clang and codesign, verifies it with no
PIANO_CAMERA_TEAM, then stages it through stage.py's camera unit and checks the exact CDHashes it puts in the trust cache.
"""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parent
SOURCE = HERE.parent
REPO = HERE.parents[3]
spec = importlib.util.spec_from_file_location("package_camera_test", SOURCE / "package-camera.py")
cache = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cache)
stage_spec = importlib.util.spec_from_file_location("stage_test", REPO / "tooling/userland/stage.py")
stage = importlib.util.module_from_spec(stage_spec)
stage_spec.loader.exec_module(stage)


def clean_env(**values):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PIANO_CAMERA_", "PIANO_RECOGNIZEME_"))}
    env.update(values)
    return env


class AdhocPackage(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="camera-adhoc-test-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.package = self.tmp / "camera-adhoc"
        cache.build_adhoc_package(self.package, "1.1", "2")
        (self.package / "cdhashes.json").write_text(json.dumps(cache.package_record(self.package, adhoc=True), indent=2) + "\n")

    def test_package_has_no_team_and_exact_prebuilt_cdhash(self):
        record = cache.package_record(self.package, adhoc=True)
        self.assertEqual(len(record["executables"]), 3)
        rows = {row["identifier"]: row for row in record["executables"]}
        self.assertEqual(set(rows), {cache.EXT, cache.HOST, cache.CAPTURE})
        self.assertTrue(all(row["team"] is None for row in rows.values()))
        prebuilt_bundle, files = cache.prebuilt_extension()
        prebuilt_binary = files["Contents/MacOS/" + cache.EXT]
        prebuilt_cdhash = cache.macho_cdhash(prebuilt_binary.read_bytes())
        self.assertEqual(rows[cache.EXT]["cdhash"], prebuilt_cdhash)
        self.assertEqual(rows[cache.EXT]["sha256"], hashlib.sha256(prebuilt_binary.read_bytes()).hexdigest())
        package_ext = self.package / rows[cache.EXT]["path"]
        self.assertEqual(package_ext.read_bytes(), prebuilt_binary.read_bytes())

        binary = self.package / rows[cache.EXT]["path"]
        info = plistlib.loads(binary.parents[1].joinpath("Info.plist").read_bytes())
        self.assertEqual(info["CMIOExtension"]["CMIOExtensionMachServiceName"], cache.EXT + ".service")
        self.assertNotIn(".com.unixnu.PianoCamera.", info["CMIOExtension"]["CMIOExtensionMachServiceName"])
        entitlements = cache.entitlements(None)
        self.assertEqual(entitlements[cache.EXT]["com.apple.security.application-groups"], [cache.HOST])
        self.assertEqual(entitlements[cache.HOST]["com.apple.security.application-groups"], [cache.HOST])
        for identifier in (cache.HOST, cache.CAPTURE):
            binary = self.package / rows[identifier]["path"]
            self.assertEqual(rows[identifier]["cdhash"], cache.macho_cdhash(binary.read_bytes()))

        # --verify and --verify-adhoc accept the package with no Team ID in the environment.
        env = clean_env(PIANO_CAMERA_TEAM_FILE=str(self.tmp / "no-team-file"))
        verified = subprocess.run([sys.executable, "-I", str(SOURCE / "package-camera.py"), str(self.package), "--verify"],
                                  capture_output=True, text=True, env=env, timeout=60)
        self.assertEqual(verified.returncode, 0, verified.stdout + verified.stderr)
        self.assertIn("Verified 3 final arm64 CDHashes", verified.stdout)
        adhoc = subprocess.run([sys.executable, "-I", str(SOURCE / "package-camera.py"), str(self.package), "--verify-adhoc"],
                               capture_output=True, text=True, env=env, timeout=60)
        self.assertEqual(adhoc.returncode, 0, adhoc.stdout + adhoc.stderr)
        self.assertIn(f"CDHASH {cache.EXT} {prebuilt_cdhash}", adhoc.stdout)
        self.assertIn(f"CDHASH {cache.HOST} {rows[cache.HOST]['cdhash']}", adhoc.stdout)

    def test_stage_stages_adhoc_package_with_exact_trust_cdhashes(self):
        out = REPO / "out"
        created = not out.exists()
        out.mkdir(exist_ok=True)
        temp = Path(tempfile.mkdtemp(prefix="camera-adhoc-stage-", dir=out))
        def cleanup():
            shutil.rmtree(temp, ignore_errors=True)
            if created and out.exists() and not any(out.iterdir()):
                out.rmdir()
        self.addCleanup(cleanup)
        package = temp / "package"
        cache.build_adhoc_package(package, "1.1", "2")
        (package / "cdhashes.json").write_text(json.dumps(cache.package_record(package, adhoc=True), indent=2) + "\n")
        manifest = temp / "userland.toml"
        manifest.write_text('format = 1\nstaging = "/private/var/piano/userland"\n'
                            '[camera_package]\napps = ["PianoCamera.app", "PianoCameraCapture.app"]\n')
        env = clean_env(PIANO_CAMERA_PACKAGE=str(package))
        with mock.patch.dict(os.environ, env, clear=True):
            plan = stage.load_manifest(manifest)
            plan = stage.add_camera_package(plan)
            built = stage.build_all(plan, temp / "build")
        record = json.loads((package / "cdhashes.json").read_text())
        by_path = {row["path"]: row for row in record["executables"]}
        unit = next(u for u in plan["units"] if u["name"] == "piano-camera-apps")
        self.assertGreaterEqual(len(unit["files"]), len(by_path))
        trust = []
        for f, _ in built:
            if f["unit"] != "piano-camera-apps":
                continue
            rel = f["dest"].removeprefix("/Applications/")
            expected = by_path.get(rel)
            self.assertEqual(f["verified_cdhash"], expected["cdhash"] if expected else None)
            if f["trust"] and expected:
                self.assertEqual(f["cdhash"], expected["cdhash"])
                trust.append(f["cdhash"])
            else:
                self.assertIsNone(f["cdhash"])
        self.assertEqual(sorted(trust), sorted([by_path["PianoCamera.app/Contents/MacOS/PianoCamera"]["cdhash"],
                                                by_path["PianoCamera.app/Contents/Library/SystemExtensions/" + cache.EXT +
                                                        ".systemextension/Contents/MacOS/" + cache.EXT]["cdhash"]]))
        self.assertNotIn(by_path["PianoCameraCapture.app/Contents/MacOS/PianoCameraCapture"]["cdhash"], trust)


if __name__ == "__main__":
    unittest.main()
