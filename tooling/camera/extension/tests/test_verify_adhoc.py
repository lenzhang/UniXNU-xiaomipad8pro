#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host tests for verify-adhoc.py: exact prebuilt/package CDHashes and the live check parser with a fake ssh."""
import contextlib
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import tempfile
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[3]
spec = importlib.util.spec_from_file_location("verify_adhoc", HERE.parent / "verify-adhoc.py")
verify = importlib.util.module_from_spec(spec)
spec.loader.exec_module(verify)

FAKE_SSH = '''#!@PY@
import os, plistlib, sys
pad, command = sys.argv[1], sys.argv[2]
log = os.environ.get("FAKE_SSH_LOG")
if log:
    with open(log, "a") as stream:
        stream.write(pad + " " + command + "\\n")
mode = os.environ.get("FAKE_SSH_MODE", "ok")
cdhash = os.environ.get("FAKE_CDHASH", "0" * 40)
if "systemextensionsctl list" in command:
    state = "activated waiting for user" if mode == "waiting" else "activated enabled"
    print(f"* * - {verify_ext()} (1.1/2) Piano Camera [{state}]")
elif "plutil -convert" in command:
    hashes = [cdhash]
    if mode == "wrongdb":
        hashes = ["1" * 40]
    state = "activated_enabled" if mode != "disabled" else "activated_disabled"
    db = {"extensions": [{"identifier": verify_ext(), "state": state,
                          "stagedCdhashes": {hash: {"cputype": 16777228, "cpusubtype": 0} for hash in hashes}}]}
    sys.stdout.write(plistlib.dumps(db, fmt=plistlib.FMT_XML).decode())
elif "codesign -dvvv" in command:
    team = "TEAMID1234" if mode == "team" else "not set"
    sig = "adhoc" if mode != "team" else "adhoc"
    sys.stderr.write(f"Identifier={verify_ext()}\\nTeamIdentifier={team}\\nSignature={sig}\\nCDHash={cdhash}\\n")
    if mode == "team":
        sys.stderr.write("Authority=Apple Development: Example\\n")
elif "PianoCameraCapture" in command:
    if mode == "noframe":
        print("FRAME CLIENT FAIL")
        sys.exit(1)
    print("first-frame 640x480 stride=2560 FourCC=BGRA pts=0.000000000 sequence=1 luminance=10..200")
    print("frame end Front Camera frames=1 invalid=0 scene=1 png=0 result=PASS")
    print("FRAME CLIENT PASS")
elif "piano-camera-runtime" in command:
    runtime = "2" * 40 if mode == "runtime" else cdhash
    print(f"pid=123")
    print(f"runtime CDHash={runtime}")
    print("runtime staged-path=1")
    print("runtime hash matches registry")
else:
    sys.exit("unexpected command")
'''.replace("verify_ext()", "os.environ['FAKE_EXT']")


def make_package(root, prebuilt, cdhash, sha):
    package = root / "package"
    bundle = package / "PianoCamera.app/Contents/Library/SystemExtensions" / (verify.EXT + ".systemextension")
    shutil.copytree(prebuilt / verify.BUNDLE, bundle)
    source = bundle / "Contents/MacOS" / verify.EXT
    rows = []
    for identifier, rel in ((verify.EXT, "PianoCamera.app/Contents/Library/SystemExtensions/" + verify.EXT +
                             ".systemextension/Contents/MacOS/" + verify.EXT),
                            (verify.HOST, "PianoCamera.app/Contents/MacOS/PianoCamera"),
                            (verify.CAPTURE, "PianoCameraCapture.app/Contents/MacOS/PianoCameraCapture")):
        path = package / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        if identifier != verify.EXT:
            shutil.copyfile(source, path)
        data = path.read_bytes()
        rows.append({"identifier": identifier, "team": None, "arch": "arm64", "cdhash": cdhash,
                     "sha256": sha if identifier == verify.EXT else hashlib.sha256(data).hexdigest(), "path": rel})
    (package / "cdhashes.json").write_text(json.dumps({"source_commit": "0" * 40, "executables": rows}))
    return package


class PrebuiltAndPackage(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="verify-adhoc-test-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.prebuilt = REPO / "prebuilt/mac"
        self.cdhash, self.sha = verify.prebuilt_extension_info(self.prebuilt)
        self.assertRegex(self.cdhash, r"^[0-9a-f]{40}$")

    def test_package_matches_prebuilt_and_rejects_team_or_bytes(self):
        package = make_package(self.tmp, self.prebuilt, self.cdhash, self.sha)
        entries = verify.package_info(package, self.prebuilt)
        self.assertEqual(entries[verify.EXT]["cdhash"], self.cdhash)
        record = json.loads((package / "cdhashes.json").read_text())
        record["executables"][0]["team"] = "TEAMID1234"
        (package / "cdhashes.json").write_text(json.dumps(record))
        with self.assertRaisesRegex(verify.VerifyError, "Team ID"):
            verify.package_info(package, self.prebuilt)

    def test_package_extension_bytes_must_match_prebuilt(self):
        package = make_package(self.tmp, self.prebuilt, self.cdhash, self.sha)
        ext = package / "PianoCamera.app/Contents/Library/SystemExtensions" / (verify.EXT + ".systemextension")
        binary = ext / "Contents/MacOS" / verify.EXT
        binary.write_bytes(binary.read_bytes() + b" ")
        with self.assertRaisesRegex(verify.VerifyError, "bytes differ from the package manifest"):
            verify.package_info(package, self.prebuilt)

    def test_tampered_prebuilt_is_refused(self):
        folder = self.tmp / "prebuilt"
        shutil.copytree(self.prebuilt, folder)
        target = folder / verify.BUNDLE / "Contents/Info.plist"
        target.write_bytes(target.read_bytes() + b" ")
        with self.assertRaisesRegex(verify.VerifyError, "bytes differ from manifest"):
            verify.prebuilt_extension_info(folder)

    def test_staged_hash_shapes(self):
        self.assertEqual(verify.staged_hashes({"stagedCdhashes": {"a" * 40: {}}}), {"a" * 40})
        self.assertEqual(verify.staged_hashes({"stagedCdhashes": [bytes([0xab]) * 20, "junk", "b" * 40]}),
                         {"ab" * 20, "b" * 40})
        self.assertEqual(verify.staged_hashes({"stagedCdhash": "c" * 40}), {"c" * 40})
        self.assertEqual(verify.staged_hashes({"stagedCdhashes": [], "stagedCdhash": "d" * 40}), set())


class Live(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="verify-adhoc-live-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.prebuilt = REPO / "prebuilt/mac"
        self.cdhash, _ = verify.prebuilt_extension_info(self.prebuilt)
        self.ssh = self.tmp / "ssh"
        text = FAKE_SSH.replace("@PY@", __import__("sys").executable)
        self.ssh.write_text(text)
        self.ssh.chmod(0o755)
        self.log = self.tmp / "ssh.log"

    def run_helper(self, mode="ok", extra=()):
        out, err = io.StringIO(), io.StringIO()
        env = {"FAKE_SSH_MODE": mode, "FAKE_CDHASH": self.cdhash, "FAKE_EXT": verify.EXT,
               "FAKE_SSH_LOG": str(self.log)}
        with mock.patch.dict(os.environ, env, clear=False), contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = verify.main(["--ssh", str(self.ssh), "--pad", "pad1", "--prebuilt", str(self.prebuilt), *extra])
        return rc, out.getvalue(), err.getvalue()

    def test_ok_checks_all_six_steps_and_capture_command(self):
        rc, out, err = self.run_helper()
        self.assertEqual(rc, 0, out + err)
        for label in ("PASS sysextd:", "PASS db.plist:", "PASS installed extension:", "PASS frame:", "PASS runtime:"):
            self.assertIn(label, out)
        text = self.log.read_text()
        self.assertIn("pad1 /usr/bin/systemextensionsctl list", text)
        self.assertIn("pad1 /usr/bin/plutil -convert xml1 -o - /Library/SystemExtensions/db.plist", text)
        self.assertIn("pad1 /usr/bin/codesign -dvvv --arch arm64 " + verify.DEPLOYED_APP, text)
        self.assertIn("pad1 " + verify.DEPLOYED_CAPTURE + " --frame", text)
        self.assertIn(verify.RUNTIME, text)

    def test_frame_file_is_quoted_and_passed(self):
        rc, out, err = self.run_helper(extra=("--frame-file", "/private/tmp/a b.png"))
        self.assertEqual(rc, 0, out + err)
        self.assertIn("pad1 " + verify.DEPLOYED_CAPTURE + " --frame '/private/tmp/a b.png'", self.log.read_text())

    def test_failures_are_reported(self):
        for mode, needle in (("waiting", "not activated enabled"), ("wrongdb", "staged CDHash"),
                             ("disabled", "state"), ("team", "not an ad-hoc signature"),
                             ("noframe", "FRAME CLIENT FAIL"), ("runtime", "running extension: CDHash")):
            with self.subTest(mode=mode):
                rc, out, err = self.run_helper(mode)
                self.assertEqual(rc, 1, out + err)
                self.assertIn(needle, err)


if __name__ == "__main__":
    unittest.main()
