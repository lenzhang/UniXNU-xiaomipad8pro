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
bake_spec = importlib.util.spec_from_file_location("bake_test", SOURCE / "bake-sysext.py")
bake = importlib.util.module_from_spec(bake_spec)
bake_spec.loader.exec_module(bake)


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
        # The host is trusted, so tccd lets it ask for the camera only with this; the capture app is not and asks like any app.
        signed = subprocess.run(["codesign", "-d", "--entitlements", ":-", str(self.package / rows[cache.HOST]["path"])],
                                capture_output=True, check=True).stdout
        self.assertEqual(plistlib.loads(signed)["com.apple.private.tcc.allow-prompting"], ["kTCCServiceCamera"])
        self.assertNotIn("com.apple.private.tcc.allow-prompting", entitlements[cache.CAPTURE])
        # Only the app may ask the driver to focus, and it may not ask for the picture.
        self.assertEqual([i for i in rows if entitlements[i].get("com.unixnu.piano-camera.focus")], [cache.HOST])
        self.assertNotIn("com.unixnu.piano-camera.client", entitlements[cache.HOST])
        for identifier in (cache.HOST, cache.CAPTURE):
            binary = self.package / rows[identifier]["path"]
            self.assertEqual(rows[identifier]["cdhash"], cache.macho_cdhash(binary.read_bytes()))

        # PianoCamera.app carries a deterministic AppIcon.icns sealed into the signed bundle.
        host_info = plistlib.loads((self.package / "PianoCamera.app/Contents/Info.plist").read_bytes())
        self.assertEqual(host_info.get("CFBundleIconFile"), "AppIcon")
        icon_file = self.package / "PianoCamera.app/Contents/Resources/AppIcon.icns"
        self.assertTrue(icon_file.is_file())
        icon_bytes = icon_file.read_bytes()
        self.assertEqual(icon_bytes[:4], b"icns")
        self.assertEqual(icon_bytes, cache._ICON_MOD.build_icns())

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
        for apps_cfg in (["PianoCamera.app"], ["PianoCamera.app", "PianoCameraCapture.app"]):
            manifest = temp / "userland.toml"
            manifest.write_text('format = 1\nstaging = "/private/var/piano/userland"\n'
                                f'[camera_package]\napps = {json.dumps(apps_cfg)}\n')
            env = clean_env(PIANO_CAMERA_PACKAGE=str(package))
            with mock.patch.dict(os.environ, env, clear=True):
                plan = stage.load_manifest(manifest)
                plan = stage.add_camera_package(plan)
                built = stage.build_all(plan, temp / "build")
            record = json.loads((package / "cdhashes.json").read_text())
            by_path = {row["path"]: row for row in record["executables"]}
            unit = next(u for u in plan["units"] if u["name"] == "piano-camera-apps")
            staged_dests = {f["dest"] for f in unit["files"]}
            self.assertIn("/Applications/PianoCamera.app/Contents/Resources/AppIcon.icns", staged_dests)
            self.assertEqual("/Applications/PianoCameraCapture.app/Contents/MacOS/PianoCameraCapture" in staged_dests,
                             "PianoCameraCapture.app" in apps_cfg)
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

    def test_piano_camera_activate_seeds_and_upgrades_adhoc_sysext_db(self):
        helper = self.tmp / "piano-camera-activate"
        src = REPO / "tooling/native/piano-camera-activate/piano-camera-activate.m"
        compile_res = subprocess.run(
            ["xcrun", "clang", "-arch", "arm64", "-O2", "-Wall", "-Wextra", "-Werror", "-fobjc-arc",
             str(src), "-framework", "Foundation", "-framework", "SystemExtensions", "-o", str(helper)],
            capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(compile_res.returncode, 0, compile_res.stdout + compile_res.stderr)

        root = self.tmp / "fsroot"
        apps = root / "Applications"
        apps.mkdir(parents=True)
        shutil.copytree(self.package / "PianoCamera.app", apps / "PianoCamera.app")

        # Before activation, --check exits 1.
        chk0 = subprocess.run([str(helper), "--check", "--root", str(root)], capture_output=True, text=True, timeout=30)
        self.assertEqual(chk0.returncode, 1)

        # Kill switch skips cleanly without writing db.plist.
        kill_file = root / "private/var/db/piano-userland/camera-activate/off"
        kill_file.parent.mkdir(parents=True)
        kill_file.write_text("1\n")
        skipped = subprocess.run([str(helper), "--root", str(root), "--no-daemons"], capture_output=True, text=True, timeout=30)
        self.assertEqual(skipped.returncode, 0, skipped.stdout + skipped.stderr)
        self.assertFalse((root / "Library/SystemExtensions/db.plist").exists())
        kill_file.unlink()

        # Seed existing db.plist with an unrelated extension + stale waiting PianoCamera entry & stale UUID folder.
        stale_uid = "00000000-0000-4000-8000-000000000099"
        stale_dir = root / "Library/SystemExtensions" / stale_uid / (cache.EXT + ".systemextension/Contents")
        stale_dir.mkdir(parents=True)
        (stale_dir / "Info.plist").write_text("stale")
        other_entry = {"uniqueID": "11111111-1111-4000-8000-111111111111", "identifier": "com.example.other.ext",
                       "teamID": "EXAMPLE123", "state": "activated_enabled"}
        old_db = {
            "version": 1,
            "developerMode": False,
            "extensionPolicies": [],
            "bootUUID": "old-boot",
            "extensions": [
                other_entry,
                {"uniqueID": stale_uid, "identifier": cache.EXT, "teamID": "", "state": "activated_waiting_for_user"},
            ],
        }
        (root / "Library/SystemExtensions/db.plist").write_bytes(plistlib.dumps(old_db))

        # Run activation; verify upgrade, stale cleanup, preserved third-party extension, and parity with bake.synthesize().
        act = subprocess.run([str(helper), "--root", str(root), "--no-daemons"], capture_output=True, text=True, timeout=30)
        self.assertEqual(act.returncode, 0, act.stdout + act.stderr)
        self.assertIn("seeded activated_enabled", act.stdout)
        self.assertFalse((root / "Library/SystemExtensions" / stale_uid).exists())
        self.assertEqual((root / "Library/SystemExtensions/.staging").stat().st_mode & 0o777, 0o700)

        synth = bake.synthesize(self.package, cache.package_record(self.package, adhoc=True))
        synth_db = plistlib.loads(synth["tree"][bake.ROOT + "/db.plist"][0])
        synth_entry = synth_db["extensions"][0]

        live_db = plistlib.loads((root / "Library/SystemExtensions/db.plist").read_bytes())
        self.assertEqual(len(live_db["extensions"]), 2)
        self.assertEqual(live_db["extensions"][0], other_entry)
        live_entry = live_db["extensions"][1]
        for key in ("uniqueID", "teamID", "identifier", "bundleVersion", "categories", "originPath",
                    "container", "stagedBundleURL", "stagedCdhashes", "stagedCdhash", "state", "references"):
            self.assertEqual(live_entry[key], synth_entry[key], key)
        self.assertEqual(bake.unarchive(live_entry["additionalLaunchdPlistEntries"]),
                         bake.unarchive(synth_entry["additionalLaunchdPlistEntries"]))
        staged_exec = root / synth["record"]["staged_path"].lstrip("/") / "Contents/MacOS" / cache.EXT
        self.assertTrue(staged_exec.is_file())
        self.assertEqual(staged_exec.stat().st_mode & 0o777, 0o755)

        # --check now exits 0, and re-running activation is idempotent.
        chk1 = subprocess.run([str(helper), "--check", "--root", str(root)], capture_output=True, text=True, timeout=30)
        self.assertEqual(chk1.returncode, 0, chk1.stdout + chk1.stderr)
        idem = subprocess.run([str(helper), "--root", str(root), "--no-daemons"], capture_output=True, text=True, timeout=30)
        self.assertEqual(idem.returncode, 0, idem.stdout + idem.stderr)
        self.assertIn("already active", idem.stdout)

        # Until W-515 the seed wrote '' for no team: sysextd ran the extension but told Piano Camera that there is none. Such an entry,
        # alone or next to the one a user approved because of that, becomes the one right entry.
        db_path = root / "Library/SystemExtensions/db.plist"
        self.assertEqual([live_entry["teamID"], live_entry["references"][0]["teamID"]], ["!none", "!none"])
        old_entry = dict(live_entry, teamID="", references=[dict(live_entry["references"][0], teamID="")])
        approved = dict(live_entry, uniqueID="22222222-2222-4222-8222-222222222222")
        for ours in ([old_entry], [old_entry, approved]):
            db_path.write_bytes(plistlib.dumps(dict(live_db, extensions=[other_entry, *ours])))
            self.assertEqual(subprocess.run([str(helper), "--check", "--root", str(root)], capture_output=True, timeout=30).returncode, 1)
            repaired = subprocess.run([str(helper), "--root", str(root), "--no-daemons"], capture_output=True, text=True, timeout=30)
            self.assertIn("seeded activated_enabled", repaired.stdout)
            self.assertEqual([(e["identifier"], e["teamID"]) for e in plistlib.loads(db_path.read_bytes())["extensions"]],
                             [(other_entry["identifier"], "EXAMPLE123"), (cache.EXT, "!none")])

        # Symlink at db.plist is refused.
        (root / "Library/SystemExtensions/db.plist").unlink()
        (root / "Library/SystemExtensions/db.plist").symlink_to(self.tmp / "target.plist")
        refused = subprocess.run([str(helper), "--root", str(root), "--no-daemons"], capture_output=True, text=True, timeout=30)
        self.assertEqual(refused.returncode, 1)


if __name__ == "__main__":
    unittest.main()
