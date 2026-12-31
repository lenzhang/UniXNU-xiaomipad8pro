"""Run the live shell against host files and inject incomplete SSH evidence."""

import hashlib
import plistlib
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from pad_userland import safe_path
from pad_userland_gate import (
    Expected, RECOGNIZEME_APP, RECOGNIZEME_CLIENT, expected_userland, signatures, verify_live,
)
from packaged_desktop import AGENT_DIR, DESKTOP_BUNDLES, MONITOR, MONITOR_APP, SEAL, verify_bundles


ADDON = "/private/var/ngpu/addons/NativeAdrenoMetal.bundle/Contents/MacOS/"
APP_LIBRARY = "/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal.bundle/Contents/MacOS/"
CRYPTEX = "/System/Volumes/Preboot/Cryptexes/App/System/Library/Frameworks/NativeAdrenoMetal.bundle/Contents/MacOS/"
# Paths and digests from the Pad1 22:35 boot check.
ADRENO = (
    ("NativeAdrenoMetal",
     "b6df1a49ec342c5c9980be110fc00a63a3f6ce1acfc3510306c632f17c3df9e2",
     "d1bbf66be9e0e457351524c64bd2c2d67b5b5a13",
     "0492f620c333e3b19c8d228347259f7dd1039faede1d950f20967e179b69916c",
     "d1083181e74aad8abd1ef8a74053d230b856ccda3f654b9e38665bc5f402acea"),
    ("libvulkan_freedreno.dylib",
     "121f738113a056ac2c75b2fba8c4cc964fbb922e98b06eec7ea32e9c8e754637",
     "f0ac83f95c3cdffb155548a2f84ff256fd5670dc",
     "75d637379be337901f476ae95b3f1022490b5292f4665389f5e459fca6448005",
     "b411cc6b2fa2fbde2b15d620ce0631f7072188b2b4c19a8e0fcd9b7045f5037b"),
)


class PathTests(unittest.TestCase):
    def test_the_only_path_with_a_space_is_the_keyboards(self):
        app = "/Library/Input Methods/PianoTouchKeyboard.app/Contents/"
        for path in (app + "Info.plist", "files/pad-install" + app + "MacOS/PianoTouchKeyboard", "/usr/local/libexec/piano-osk"):
            self.assertTrue(safe_path(path), path)
        for path in ("/Library/Input Methods/Other.app/Contents/Info.plist", "/usr/local/a b", app + "../x", app + "a b", app, "/x" + app + "y"):
            self.assertFalse(safe_path(path), path)


class DesktopBundleTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.agent = AGENT_DIR + "com.unixnu.piano-fixture.plist"
        self.entries = {}
        for bundle, exe in DESKTOP_BUNDLES.items():
            app = self.root / bundle[1:]
            binary = self.root / exe[1:]
            binary.parent.mkdir(parents=True)
            shutil.copyfile("/bin/echo", binary)
            binary.chmod(0o755)
            (app / "Contents/Info.plist").write_bytes(plistlib.dumps({
                "CFBundleExecutable": binary.name, "CFBundleIdentifier": "com.unixnu." + binary.name.lower()
            }))
            if bundle == MONITOR_APP:
                agent = self.root / self.agent[1:]
                agent.parent.mkdir(parents=True)
                agent.write_bytes(plistlib.dumps({"Label": "com.unixnu.piano-fixture"}))
            subprocess.run(["/usr/bin/codesign", "--force", "--sign", "-", app], check=True, capture_output=True)
            for file in app.rglob("*"):
                if file.is_file():
                    dest = "/" + str(file.relative_to(self.root))
                    self.entries[dest] = ("0755" if file == binary else "0644", file.read_bytes())
        self.trusted = {h for exe in DESKTOP_BUNDLES.values() for h in signatures(self.root / exe[1:]).values()}

    def verify(self, *, reseal=False):
        return verify_bundles(((dest, *value) for dest, value in self.entries.items()), required=True,
                              trusted=None if reseal else self.trusted, reseal_monitor=reseal)

    def test_daily_installer_checks_the_release_manifest(self):
        staging = self.root / "staging"
        manifest = staging / "manifest.tsv"
        rows = []
        for dest, (mode, data) in self.entries.items():
            rel = "files/desktop" + dest
            path = staging / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
            digest = hashlib.sha256(data).hexdigest()
            rows.append("\t".join(("desktop", "file", "1", mode, "root", "wheel", digest, rel, dest, "-")))
        esp = SimpleNamespace(directory=self.root, cdhashes=self.trusted, record={
            "profile": "daily", "userland": {"directory": "staging"}
        })
        for keep_monitor in (True, False):
            payload = [line for line in rows if keep_monitor or MONITOR_APP + "/" not in line]
            manifest.write_text("\n".join(payload) + "\n")
            esp.record["userland"]["manifest_sha256"] = hashlib.sha256(manifest.read_bytes()).hexdigest()
            if keep_monitor:
                self.assertIn(MONITOR.casefold(), expected_userland(esp))
            else:
                with self.assertRaisesRegex(ValueError, "Desktop userland is missing"):
                    expected_userland(esp)

    def test_desktop_preflight_rejects_missing_required_rows(self):
        self.verify()
        for dest in (MONITOR, MONITOR_APP + "/Contents/Info.plist", MONITOR_APP + "/" + SEAL):
            with self.subTest(dest=dest):
                row = self.entries.pop(dest)
                with self.assertRaisesRegex(ValueError, "Desktop userland is missing"):
                    self.verify()
                self.entries[dest] = row

    def test_retired_pane_is_optional_but_an_old_kit_still_verifies_it(self):
        bundle = "/Library/PreferencePanes/PianoTablet.prefPane"
        exe = DESKTOP_BUNDLES[bundle]
        legacy = {dest: self.entries.pop(dest) for dest in list(self.entries) if dest.startswith(bundle + "/")}
        self.verify()
        self.entries.update((dest, row) for dest, row in legacy.items() if dest != exe)
        with self.assertRaisesRegex(ValueError, "Desktop userland is missing"):
            self.verify()

    def test_desktop_preflight_rejects_missing_signed_resource_or_cdhash(self):
        row = self.entries.pop(self.agent)
        with self.assertRaisesRegex(ValueError, "strict bundle verification failed"):
            self.verify()
        self.entries[self.agent] = row
        self.trusted -= set(signatures(self.root / MONITOR[1:]).values())
        with self.assertRaisesRegex(ValueError, "absent from kernel.macho.trustcache"):
            self.verify()

    def test_explicit_carry_reseals_resource_and_requires_new_trust(self):
        self.entries[self.agent] = ("0644", plistlib.dumps({"Label": "com.unixnu.piano-fixture", "Nice": 1}))
        with self.assertRaisesRegex(ValueError, "strict bundle verification failed"):
            self.verify()
        cdhashes, changes = self.verify(reseal=True)
        self.assertEqual(set(changes), {MONITOR, MONITOR_APP + "/" + SEAL})
        for dest, data in changes.items():
            self.entries[dest] = self.entries[dest][0], data
        with self.assertRaisesRegex(ValueError, "absent from kernel.macho.trustcache"):
            self.verify()
        self.trusted.update(cdhashes[MONITOR].values())
        self.assertEqual(self.verify()[0], cdhashes)
        self.assertEqual(self.verify(reseal=True)[1], {})


class LiveScanTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(dir=Path(__file__).resolve().parent)
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.log_messages = []

    def log(self, message):
        self.log_messages.append(message)

    def remote(self, shell, log, timeout):
        return subprocess.run(shlex.split(shell), capture_output=True, text=True, timeout=timeout)

    def test_hashes_and_codesigns_signed_file_and_link_target(self):
        binary = self.root / "real path"
        shutil.copyfile("/bin/echo", binary)
        link = self.root / "Cryptex link"
        link.symlink_to(binary)
        digest = hashlib.sha256(binary.read_bytes()).hexdigest()
        target = str(binary)
        target_digest = hashlib.sha256(target.encode()).hexdigest()
        hashes = signatures(binary)
        self.assertTrue(hashes)
        rows = {
            "regular": Expected(target, digest, "0755", "root:wheel", hashes),
            "link": Expected(str(link), target_digest, "0755", "root:wheel", hashes, target, digest),
        }
        self.assertTrue(verify_live(self, rows, set(hashes.values()), self.root / "ssh.log"), self.log_messages)
        self.assertFalse(verify_live(self, rows, set(), self.root / "ssh.log"))
        self.assertTrue(any("Absent from ESP trust cache" in line for line in self.log_messages))
        binary.unlink()
        self.assertFalse(verify_live(self, rows, set(hashes.values()), self.root / "ssh.log"))
        self.assertTrue(any("live unavailable" in line and str(link) in line for line in self.log_messages))

    def test_missing_or_duplicate_scan_rows_fail_closed(self):
        dest, digest = "/usr/local/bin/probe", "a" * 64
        rows = {"probe": Expected(dest, digest, "0755", "root:wheel", {})}
        good = f"PIANO_LIVE\t{dest}\t-\t{digest}\t-\n"
        for evidence in ("", good + good):
            with self.subTest(evidence=evidence):
                self.remote = lambda *args, **kwargs: subprocess.CompletedProcess([], 0, evidence)
                self.assertFalse(verify_live(self, rows, set(), self.root / "ssh.log"))


class AdrenoLinkTests(unittest.TestCase):
    def setUp(self):
        self.cache = {cd for _, _, cd, _, _ in ADRENO}

    def expected(self, prefix=APP_LIBRARY, *, pad="pad1"):
        files = {}
        links = {}
        cdhashes = {}
        for name, sha, cd, _, _ in ADRENO:
            target = prefix + name
            files[target.casefold()] = (target, sha, name)
            links[ADDON + name] = target
            cdhashes[name] = {"arm64e": cd}
        with patch("pad_userland_gate.build_input", return_value=({}, files, {}, links)), \
                patch("pad_userland_gate.signatures", side_effect=cdhashes.__getitem__):
            return expected_userland(SimpleNamespace(cdhashes=self.cache), pad=pad)

    def verify(self, expected, evidence, *, cache=None, exit_code=0):
        output = "".join(f"PIANO_LIVE\t{dest}\t{link}\t{sha}\t{hashes}\n"
                         for dest, link, sha, hashes in evidence)
        self.log_messages = []
        remote = Mock(return_value=subprocess.CompletedProcess([], exit_code, output))
        run = SimpleNamespace(remote=remote, log=self.log_messages.append)
        result = verify_live(run, expected, self.cache if cache is None else cache, Path("ssh.log"))
        if any(item.alternate_link_sha for item in expected.values()):
            self.assertIs(remote.call_args.kwargs["sudo"], True)
        return result

    def test_accepts_both_link_text_hashes(self):
        for pad in ("pad1", "pad2"):
            for prefix in (APP_LIBRARY, CRYPTEX):
                expected = self.expected(prefix, pad=pad)
                for name, sha, cd, app_link_sha, cryptex_link_sha in ADRENO:
                    dest = ADDON + name
                    item = expected[dest.casefold()]
                    with self.subTest(pad=pad, path=dest, expected_target=item.target):
                        self.assertEqual(item.target, prefix + name)
                        primary, alternate = (app_link_sha, cryptex_link_sha)
                        if prefix == CRYPTEX:
                            primary, alternate = alternate, primary
                        self.assertEqual((item.digest, item.alternate_link_sha), (primary, alternate))
                        for link_sha in (primary, alternate):
                            self.assertTrue(self.verify({dest: item}, [(dest, link_sha, sha, f"arm64e={cd},")]),
                                            self.log_messages)

    def test_replays_pad1_cryptex_links_with_unavailable_cdhashes(self):
        evidence = [(ADDON + name, cryptex_sha, sha, "arm64e=unavailable,")
                    for name, sha, _, _, cryptex_sha in ADRENO]
        self.assertTrue(self.verify(self.expected(), evidence), self.log_messages)

    def test_pad2_cryptex_links_use_verified_payload_cdhashes(self):
        evidence = [(ADDON + name, cryptex_sha, sha, "arm64e=unavailable,")
                    for name, sha, _, _, cryptex_sha in ADRENO]
        self.assertTrue(self.verify(self.expected(pad="pad2"), evidence), self.log_messages)

    def test_fallback_rejects_unverified_evidence(self):
        name, sha, cd, app_link_sha, cryptex_link_sha = ADRENO[0]
        dest = ADDON + name
        unavailable = "arm64e=unavailable,"
        evidence = (dest, cryptex_link_sha, sha, unavailable)
        cases = (
            ("wrong link text", (dest, "0" * 64, sha, unavailable), self.cache, 0),
            ("payload digest as link digest", (dest, sha, sha, unavailable), self.cache, 0),
            ("wrong payload digest", (dest, cryptex_link_sha, ADRENO[1][1], unavailable), self.cache, 0),
            ("changed during scan", (dest, cryptex_link_sha, "changed-during-scan", unavailable), self.cache, 0),
            ("wrong reported CDHash", (dest, cryptex_link_sha, sha, f"arm64e={ADRENO[1][2]},"), self.cache, 0),
            ("missing architecture evidence", (dest, cryptex_link_sha, sha, "-"), self.cache, 0),
            ("CDHash absent from cache", evidence, self.cache - {cd}, 0),
            ("failed scan", evidence, self.cache, 1),
        )
        for pad in ("pad1", "pad2"):
            item = self.expected(pad=pad)[dest.casefold()]
            for reason, row, cache, exit_code in cases:
                with self.subTest(pad=pad, reason=reason):
                    self.assertFalse(self.verify({dest: item}, [row], cache=cache, exit_code=exit_code))

        unspecified = self.expected(pad=None)[dest.casefold()]
        self.assertFalse(self.verify({dest: unspecified}, [(dest, app_link_sha, sha, unavailable)]))


RECOGNIZEME_FRAMEWORK = RECOGNIZEME_APP + "/Contents/Frameworks/Foo.framework"
RECOGNIZEME_FOO = RECOGNIZEME_FRAMEWORK + "/Versions/B/Foo"
RECOGNIZEME_CURRENT = RECOGNIZEME_FRAMEWORK + "/Versions/Current"
RECOGNIZEME_FOO_LINK = RECOGNIZEME_FRAMEWORK + "/Foo"
RECOGNIZEME_RESOURCES = RECOGNIZEME_FRAMEWORK + "/Resources"
RECOGNIZEME_INFO = RECOGNIZEME_FRAMEWORK + "/Versions/B/Resources/Info.plist"
RECOGNIZEME_ABSOLUTE_LINK = "/usr/local/bin/recognizeme-foo"
RECOGNIZEME_PANE = "/Library/PreferencePanes/RecognizeMe.prefPane/Contents/MacOS/RecognizeMe"


def sha(data):
    return hashlib.sha256(data).hexdigest()


class RecognizeMeFixture:
    """A synthetic Recognizeme.app stage: signed thin Mach-Os, plain resources, and framework link rows."""

    def __init__(self, root):
        self.staging = root / "staging"
        self.rows = []
        self.link_paths = {}
        self.main = self.binary(RECOGNIZEME_CLIENT, "com.unixnu.gate.main")
        self.foo = self.binary(RECOGNIZEME_FOO, "com.unixnu.gate.foo")
        self.text(RECOGNIZEME_INFO, b"<plist/>\n", "0644")
        self.link(RECOGNIZEME_CURRENT, "B")
        self.link(RECOGNIZEME_FOO_LINK, "Versions/Current/Foo")
        self.link(RECOGNIZEME_RESOURCES, "Versions/Current/Resources")
        self.link(RECOGNIZEME_ABSOLUTE_LINK, RECOGNIZEME_FOO)
        self.write_manifest()

    def _row(self, kind, path, dest, mode):
        staged = path.relative_to(self.staging).as_posix()
        self.rows.append("\t".join(("recognizeme", kind, "1", mode, "root", "wheel", sha(path.read_bytes()), staged, dest, "-")))

    def binary(self, dest, identifier):
        path = self.staging / f"files/recognizeme{dest}"
        path.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(["/usr/bin/lipo", "-thin", "arm64e", "/bin/echo", "-output", str(path)],
                       check=True, capture_output=True)
        path.chmod(0o755)
        subprocess.run(["/usr/bin/codesign", "--force", "--sign", "-", "--identifier", identifier, str(path)],
                       check=True, capture_output=True)
        self._row("file", path, dest, "0755")
        return path

    def text(self, dest, data, mode):
        path = self.staging / f"files/recognizeme{dest}"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        path.chmod(int(mode, 8))
        self._row("file", path, dest, mode)
        return path

    def link(self, dest, target):
        path = self.staging / f"files/recognizeme/links{dest}"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(target.encode())
        self.link_paths[dest] = path
        self._row("link", path, dest, "0755")
        return path

    def update_link(self, dest, target):
        self.link_paths[dest].write_bytes(target.encode())
        for index, row in enumerate(self.rows):
            cols = row.split("\t")
            if cols[8] == dest:
                cols[6] = sha(target.encode())
                self.rows[index] = "\t".join(cols)
                break
        self.write_manifest()

    def write_manifest(self):
        self.manifest = self.staging / "manifest.tsv"
        self.manifest.parent.mkdir(parents=True, exist_ok=True)
        self.manifest.write_text("\n".join(self.rows) + "\n")
        self.manifest_sha = sha(self.manifest.read_bytes())

    def untrusted(self):
        return {RECOGNIZEME_CLIENT: {"thin": next(iter(signatures(self.main).values()))}}

    def esp(self, trusted, untrusted=None, *, userland=None, record=None):
        if record is None:
            info = {"directory": ".", "manifest_sha256": self.manifest_sha}
            if untrusted is not None:
                info["untrusted_cdhashes"] = untrusted
            if userland:
                info.update(userland)
            record = {"userland": info}
        return SimpleNamespace(directory=self.staging, cdhashes=frozenset(trusted), record=record)


class RecognizeMeGateTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.count = 0

    def fixture(self):
        self.count += 1
        return RecognizeMeFixture(self.root / f"case{self.count}")

    @staticmethod
    def trusted(fixture):
        return set(signatures(fixture.foo).values())

    @staticmethod
    def evidence_rows(expected):
        rows = []
        for item in expected.values():
            hashes = ",".join(f"{arch}={cd}" for arch, cd in item.cdhashes.items())
            if item.target is None:
                rows.append((item.dest, "-", item.digest, f"{hashes}," if hashes else "-"))
            elif item.target_sha is None:
                rows.append((item.dest, item.digest, "unavailable", "-"))
            else:
                rows.append((item.dest, item.digest, item.target_sha, f"{hashes},"))
        return rows

    def verify(self, expected, cache, rows=None, exit_code=0):
        rows = self.evidence_rows(expected) if rows is None else rows
        output = "".join(f"PIANO_LIVE\t{dest}\t{link}\t{sha}\t{hashes}\n" for dest, link, sha, hashes in rows)
        remote = Mock(return_value=subprocess.CompletedProcess([], exit_code, output))
        messages = []
        result = verify_live(SimpleNamespace(remote=remote, log=messages.append), expected, cache, Path("gate.log"))
        return result, messages

    def test_recorded_untrusted_client_and_relative_framework_links(self):
        fixture = self.fixture()
        client = set(signatures(fixture.main).values())
        self.assertEqual(len(client), 1)
        trusted = self.trusted(fixture)
        expected = expected_userland(fixture.esp(trusted, fixture.untrusted()))
        for dest in (RECOGNIZEME_CLIENT, RECOGNIZEME_FOO, RECOGNIZEME_INFO, RECOGNIZEME_CURRENT,
                     RECOGNIZEME_FOO_LINK, RECOGNIZEME_RESOURCES, RECOGNIZEME_ABSOLUTE_LINK):
            self.assertIn(dest.casefold(), expected)
        main = expected[RECOGNIZEME_CLIENT.casefold()]
        self.assertTrue(main.untrusted)
        self.assertEqual(set(main.cdhashes.values()), client)
        self.assertFalse(expected[RECOGNIZEME_FOO.casefold()].untrusted)
        current = expected[RECOGNIZEME_CURRENT.casefold()]
        self.assertEqual((current.target, current.target_sha, current.cdhashes), ("B", None, {}))
        self.assertEqual(current.digest, sha(b"B"))
        resource_link = expected[RECOGNIZEME_RESOURCES.casefold()]
        self.assertEqual(resource_link.target, "Versions/Current/Resources")
        self.assertIsNone(resource_link.target_sha)
        self.assertEqual(resource_link.cdhashes, {})
        foo_link = expected[RECOGNIZEME_FOO_LINK.casefold()]
        self.assertEqual(foo_link.target, "Versions/Current/Foo")
        self.assertEqual(foo_link.target_sha, sha(fixture.foo.read_bytes()))
        self.assertEqual(set(foo_link.cdhashes.values()), trusted)
        absolute = expected[RECOGNIZEME_ABSOLUTE_LINK.casefold()]
        self.assertEqual(absolute.target, RECOGNIZEME_FOO)
        self.assertEqual(absolute.target_sha, sha(fixture.foo.read_bytes()))
        good, messages = self.verify(expected, trusted)
        self.assertTrue(good, messages)
        self.assertTrue(any("Userland verified at" in line for line in messages))
        present, messages = self.verify(expected, trusted | client)
        self.assertFalse(present)
        self.assertTrue(any("Present in ESP trust cache" in line for line in messages), messages)
        rows = self.evidence_rows(expected)
        index = next(i for i, row in enumerate(rows) if row[0] == RECOGNIZEME_CLIENT)
        arch = next(iter(main.cdhashes))
        rows[index] = (RECOGNIZEME_CLIENT, "-", main.digest, f"{arch}={'f' * 40},")
        wrong, _ = self.verify(expected, trusted, rows)
        self.assertFalse(wrong)

    def test_client_cdhash_must_match_recorded_untrusted_cdhash(self):
        fixture = self.fixture()
        trusted = self.trusted(fixture)
        client = next(iter(signatures(fixture.main).values()))
        cases = (
            ("mismatch", {RECOGNIZEME_CLIENT: {"thin": "0" * 40}}),
            ("missing entry", {}),
            ("other destination", {"/Applications/RecognizeMe.app/Contents/MacOS/Other": {"thin": client}}),
            ("extra recorded hash", {RECOGNIZEME_CLIENT: {"thin": client, "arm64e": "1" * 40}}),
            ("invalid hash", {RECOGNIZEME_CLIENT: {"thin": "abc"}}),
        )
        for name, untrusted in cases:
            with self.subTest(name=name):
                with self.assertRaisesRegex(ValueError, "absent from the ESP trust cache|Invalid untrusted CDHash"):
                    expected_userland(fixture.esp(trusted, untrusted))
        with self.subTest(name="no untrusted record"):
            with self.assertRaisesRegex(ValueError, "absent from the ESP trust cache"):
                expected_userland(fixture.esp(trusted))
        with self.subTest(name="recorded hash in trust cache is refused"):
            with self.assertRaisesRegex(ValueError, "untrusted main binary.*trust cache"):
                expected_userland(fixture.esp(trusted | {client}, fixture.untrusted()))

    def test_untrusted_main_binary_in_trust_cache_is_refused(self):
        fixture = self.fixture()
        trusted = self.trusted(fixture)
        client = next(iter(signatures(fixture.main).values()))
        with self.assertRaisesRegex(ValueError, "untrusted main binary.*trust cache"):
            expected_userland(fixture.esp(trusted | {client}, fixture.untrusted()))
        with self.assertRaisesRegex(ValueError, "untrusted main binary.*trust cache"):
            expected_userland(fixture.esp(trusted | {client}, {RECOGNIZEME_CLIENT: {"thin": "0" * 40}}))

    def test_untrusted_record_only_applies_to_the_client_path(self):
        fixture = self.fixture()
        trusted = self.trusted(fixture)
        client = next(iter(signatures(fixture.main).values()))
        foo = next(iter(signatures(fixture.foo).values()))
        with self.subTest(name="other path recorded in untrusted_cdhashes"):
            untrusted = {RECOGNIZEME_CLIENT: {"thin": client}, RECOGNIZEME_FOO: {"thin": foo}}
            with self.assertRaisesRegex(ValueError, r"Foo\.framework/Versions/B/Foo"):
                expected_userland(fixture.esp(set(), untrusted))
        with self.subTest(name="another bundle binary not recorded"):
            fixture.binary(RECOGNIZEME_PANE, "com.unixnu.gate.pane")
            fixture.write_manifest()
            untrusted = {RECOGNIZEME_CLIENT: {"thin": client}}
            with self.assertRaisesRegex(ValueError, r"RecognizeMe\.prefPane"):
                expected_userland(fixture.esp(trusted, untrusted))

    def test_relative_link_rules(self):
        fixture = self.fixture()
        trusted = self.trusted(fixture)
        esp = lambda: fixture.esp(trusted, fixture.untrusted())

        for name, target in (("parent traversal", "../B"), ("inner traversal", "B/../B"),
                             ("deep traversal", "../../../../etc"), ("dot component", "./B")):
            with self.subTest(name=name):
                fixture.update_link(RECOGNIZEME_CURRENT, target)
                with self.assertRaisesRegex(ValueError, "Invalid expected link target"):
                    expected_userland(esp())
                fixture.update_link(RECOGNIZEME_CURRENT, "B")

        with self.subTest(name="absolute link inside the app"):
            fixture.update_link(RECOGNIZEME_CURRENT, RECOGNIZEME_FRAMEWORK + "/Versions/B")
            with self.assertRaisesRegex(ValueError, "Invalid expected link target"):
                expected_userland(esp())
            fixture.update_link(RECOGNIZEME_CURRENT, "B")

        with self.subTest(name="relative link outside a framework"):
            fixture.link(RECOGNIZEME_APP + "/Contents/Resources/link", "Foo")
            fixture.write_manifest()
            with self.assertRaisesRegex(ValueError, "Invalid expected link target"):
                expected_userland(esp())
            fixture.rows = [row for row in fixture.rows if row.split("\t")[8] != RECOGNIZEME_APP + "/Contents/Resources/link"]
            fixture.write_manifest()

        with self.subTest(name="relative link outside the app"):
            fixture.link("/usr/local/bin/relative-link", "Foo")
            fixture.write_manifest()
            with self.assertRaisesRegex(ValueError, "Invalid expected link target"):
                expected_userland(esp())
            fixture.rows = [row for row in fixture.rows if row.split("\t")[8] != "/usr/local/bin/relative-link"]
            fixture.write_manifest()

        with self.subTest(name="dangling relative link"):
            fixture.update_link(RECOGNIZEME_FOO_LINK, "Versions/Current/Missing")
            with self.assertRaisesRegex(ValueError, "Missing or cyclic expected link target"):
                expected_userland(esp())
            fixture.update_link(RECOGNIZEME_FOO_LINK, "Versions/Current/Foo")

        with self.subTest(name="cyclic framework links"):
            fixture.link(RECOGNIZEME_FRAMEWORK + "/A", "B")
            fixture.link(RECOGNIZEME_FRAMEWORK + "/B", "A")
            fixture.write_manifest()
            with self.assertRaisesRegex(ValueError, "Missing or cyclic expected link target"):
                expected_userland(esp())

    def test_recorded_untrusted_input_shapes(self):
        fixture = self.fixture()
        trusted = self.trusted(fixture)
        client = next(iter(signatures(fixture.main).values()))
        records = (
            ("flat arch map", {"userland": {"directory": ".", "manifest_sha256": fixture.manifest_sha,
                                            "untrusted_cdhashes": {"thin": client}}}),
            ("flat hash list", {"userland": {"directory": ".", "manifest_sha256": fixture.manifest_sha,
                                             "untrusted_cdhashes": [client]}}),
            ("client list", {"userland": {"directory": ".", "manifest_sha256": fixture.manifest_sha,
                                          "untrusted_cdhashes": {RECOGNIZEME_CLIENT: [client]}}}),
            ("file records", {"userland": {"directory": ".", "manifest_sha256": fixture.manifest_sha,
                                           "files": [{"dest": RECOGNIZEME_CLIENT, "untrusted_cdhashes": {"thin": client}}]}}),
            ("entry list", {"userland": {"directory": ".", "manifest_sha256": fixture.manifest_sha,
                                         "untrusted_cdhashes": [{"dest": RECOGNIZEME_CLIENT, "cdhashes": {"thin": client}}]}}),
        )
        for name, record in records:
            with self.subTest(name=name):
                expected = expected_userland(fixture.esp(trusted, record=record))
                self.assertTrue(expected[RECOGNIZEME_CLIENT.casefold()].untrusted)


if __name__ == "__main__":
    unittest.main()
