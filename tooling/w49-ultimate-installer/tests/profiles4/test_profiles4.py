"""Offline checks of the installer's compatibility decisions: unit registry records, ESP memory geometry, late boots and
recovery receipts. Every ESP, ADT, tablet answer and clock here is synthetic. The installer is never run: single functions
and methods are called with their device commands replaced."""

import contextlib
import hashlib
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
from types import SimpleNamespace
import tomllib
import unittest
from unittest.mock import patch

INSTALLER = Path(__file__).resolve().parents[2]
TOOLING = INSTALLER.parent
sys.path.insert(0, str(INSTALLER))
sys.path.insert(0, str(TOOLING / "adt"))
sys.path.insert(0, str(TOOLING / "persist"))

import pad_install  # noqa: E402
from pad_gui_alive import BootIdentity  # noqa: E402
from pad_install import MIB, Install, Stop, Unit  # noqa: E402
import layout_pad2 as layout  # noqa: E402
import ram_profiles as ram  # noqa: E402

SERIAL = "aaaa0001"
GPT = ["1" * 64, "2" * 64]
RECORD = {"serial": SERIAL, "maint_host": "198.51.100.2", "ssh_iface": "en99", "gpt": GPT,
          "esp_lba": 90139648, "esp_mib": 1024, "data_partition": [90401792, 34150395]}
SESSIONS = [f"00000000-0000-4000-8000-{n:012d}" for n in range(4)]
OLD, NEW = "a" * 64, "b" * 64


def sha(data):
    return hashlib.sha256(data).hexdigest()


def cache(count):
    start = 4 + 4 * count
    return (struct.pack("<I", count) + b"".join(struct.pack("<I", start + 24 * n) for n in range(count))
            + struct.pack("<I16sI", 2, b"", 0) * count)


def adt(window, dram=None, pram=None, *, base=ram.RUN_BASE):
    """A device tree with the memory facts make-piano-adt.py writes. DRAM and PRAM default to the 16 GB line's."""
    dram = ram.get("16g").run if dram is None else dram
    pram = ram.get("16g").pram_base if pram is None else pram

    def node(props, children=()):
        out = struct.pack("<II", len(props), len(children))
        for name, value in props:
            out += name.encode().ljust(32, b"\0") + struct.pack("<I", len(value)) + value + b"\0" * (-len(value) % 4)
        return out + b"".join(children)

    def quad(value):
        return struct.pack("<Q", value)

    chosen = [("name", b"chosen\0"), ("dram-base", quad(base)), ("dram-size", quad(dram))]
    if window is not None:
        chosen.append(("darwinboot-memory-size", quad(window)))
    return node([("name", b"\0")], [node(chosen), node([("name", b"pram\0"),
                                                         ("reg", struct.pack("<QQ", pram, ram.PRAM_SIZE))])])


def line(profile):
    """The ADT of one of the table's own static lines."""
    return adt(profile.owned, profile.run, profile.pram_base)


MENU = b'[boot]\ndefault="macos"\n[[entry]]\nid="macos"\ntype="xnu"\npath="Payloads/k273/kernel.macho"\n'


class Fixture(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix="profiles4-")
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()

    def registry(self, records):
        path = self.root / "units.json"
        path.write_text(json.dumps(records))
        return patch.dict(os.environ, {"PAD_INSTALL_UNITS": str(path)})


class RegistryTests(Fixture):
    def unit(self, record, label="third"):
        with self.registry({label: record}):
            return pad_install.units()[label]

    def test_extra_keys_and_notes_beside_the_records_are_accepted(self):
        with self.registry({"schema": 2, "comment": "kept by hand", "third": {**RECORD, "color": "black", "storage": {"tb": 1}}}):
            unit = pad_install.units()["third"]
        self.assertEqual((unit.serial, unit.esp_lba, unit.data_partition), (SERIAL, 90139648, (90401792, 34150395)))

    def test_an_unfinished_record_stops_only_its_own_unit(self):
        with self.registry({"third": RECORD, "fourth": {"serial": "bbbb0002"}}):
            known = pad_install.units()
            self.assertEqual(known["third"].serial, SERIAL)
            self.assertEqual(known["pad1"], pad_install.UNITS["pad1"])
            self.assertEqual(set(known), {"pad1", "pad2", "third", "fourth"})
            self.assertIn("fourth", known)
            with self.assertRaisesRegex(Stop, "'fourth': serial, maint_host and ssh_iface are required"):
                known["fourth"]

    def test_a_record_under_a_reference_name_stops_only_that_name(self):
        with self.registry({"pad1": RECORD, "third": RECORD}):
            known = pad_install.units()
            self.assertEqual((known["third"].serial, known["pad2"]), (SERIAL, pad_install.UNITS["pad2"]))
            with self.assertRaisesRegex(Stop, "names are taken"):
                known["pad1"]

    def test_registry_file_states(self):
        with self.registry({}):
            self.assertEqual(set(pad_install.units()), {"pad1", "pad2"})
        with self.registry([RECORD]), self.assertRaisesRegex(Stop, "JSON object"):
            pad_install.units()
        with patch.dict(os.environ, {"PAD_INSTALL_UNITS": str(self.root / "gone.json")}), \
                self.assertRaisesRegex(Stop, "cannot be read"):
            pad_install.units()

    def test_without_a_measured_top_the_smallest_capacity_is_the_bound(self):
        self.assertEqual(self.unit(RECORD).ram_top, ram.get("8g").run_top)
        self.assertEqual(self.unit({**RECORD, "ram_run_top": ram.get("12g").run_top}).ram_top, ram.get("12g").run_top)
        for bad in (0, -1, "0xb00000000", True, 1.5):
            with self.subTest(top=bad), self.assertRaisesRegex(Stop, "ram_run_top must be"):
                self.unit({**RECORD, "ram_run_top": bad})

    def test_gpt_digests_in_either_case(self):
        self.assertEqual(self.unit({**RECORD, "gpt": ["AB" * 32, "cd" * 32]}).gpt, ("ab" * 32, "cd" * 32))
        for bad in (["ab" * 32], ["ab" * 32, "x" * 64], ["ab" * 32, None], "ab" * 32):
            with self.subTest(gpt=bad), self.assertRaisesRegex(Stop, "gpt must be"):
                self.unit({**RECORD, "gpt": bad})

    def test_esp_and_data_extents_never_overlap(self):
        first, blocks = 90139648, 1024 * MIB // 4096
        for data in ([first + blocks, 10], [first - 10, 10]):       # adjacent on either side
            self.assertEqual(self.unit({**RECORD, "data_partition": data}).data_partition, tuple(data))
        for data in ([first + blocks - 1, 10], [first - 10, 11], [first, blocks], [first - 1, blocks + 2]):
            with self.subTest(data=data), self.assertRaisesRegex(Stop, "extents overlap"):
                self.unit({**RECORD, "data_partition": data})

    def profile(self, serial=SERIAL, change=None):
        """A unit layout profile the way layout_pad2.py --json completes one."""
        sizes = layout.default_spec(257933312)
        data = {"layout_kind": layout.TRIPLE_OS_MARKER, "serial": serial, "layout_spec": sizes,
                "layout": json.loads(json.dumps(layout.triple_os(sizes)))}
        if change:
            change(data)
        path = self.root / "profile.json"
        path.write_text(json.dumps(data))
        return {**{key: RECORD[key] for key in ("serial", "maint_host", "ssh_iface", "gpt")}, "profile": str(path)}

    def test_profile_with_additions_is_accepted(self):
        unit = self.unit(self.profile(change=lambda data: data.update(notes=["x"], battery={"mah": 1})))
        self.assertEqual((unit.layout, unit.esp_mib), ("pad2", 2048))
        self.assertGreaterEqual(unit.data_partition[0], unit.esp_lba + unit.esp_mib * MIB // 4096)

    def test_profile_of_another_unit_or_with_a_changed_table_is_refused(self):
        def overlap(data):
            entries = data["layout"]["entries"]
            next(e for e in entries if e["name"] == "macos_data")["first"] -= 1

        def stale(data):
            data["layout"]["esp_first"] += 256

        with self.assertRaisesRegex(Stop, "is unit bbbb0002's, not unit aaaa0001's"):
            self.unit(self.profile(serial="bbbb0002"))
        for change in (overlap, stale):
            with self.subTest(change=change.__name__), self.assertRaisesRegex(Stop, "stored layout differs"):
                self.unit(self.profile(change=change))

    def test_reference_units_carry_their_measured_tops(self):
        self.assertEqual(pad_install.UNITS["pad1"].ram_top, ram.get("16g").run_top)
        self.assertEqual(pad_install.UNITS["pad2"].ram_top, ram.get("24g").run_top)


class EspTests(Fixture):
    unit = Unit(SERIAL, "198.51.100.2", "en99", 256, 1, tuple(GPT), (512, 10), ram_top=ram.get("16g").run_top)

    def read(self, tree=None, *, unit=None, record=None, menu=MENU, count=1, more=None, **options):
        tree = line(ram.get("16g")) if tree is None else tree
        image = self.root / "esp.img"
        image.write_bytes(bytes(MIB))
        kernel = "EFI/UniXNU/Payloads/k273/kernel.macho"
        files = {kernel + ".trustcache": cache(count), kernel + ".adt": tree, "EFI/UniXNU/unixnu.toml": menu, **(more or {})}
        common = SimpleNamespace(
            fat32_read=lambda path, expected_sha: {"problems": [], "sector_bytes": 4096, "hidden_sectors": 256, "files": files},
            adt_ram_window=lambda data: ram.adt_facts(data).get("window"), ram_profiles=lambda: ram,
            OLD_DARWINBOOT_WINDOW_MAX=0x200000000, toml_loads=tomllib.loads, trust_hashes=lambda data: set())
        return pad_install.read_esp_image(image, sha(bytes(MIB)), unit or self.unit, common, record, **options)

    def on(self, top):
        return pad_install.replace(self.unit, ram_top=top)

    def test_every_line_that_fits_the_unit_is_accepted(self):
        lines = {"8g": ram.get("8g"), "12g": ram.get("12g"), "16g": ram.get("16g"), "universal": ram.old_fd_fallback()}
        fits = {"8g": {"8g", "universal"}, "12g": {"8g", "12g", "universal"}, "16g": set(lines), "24g": set(lines)}
        for capacity, names in fits.items():
            for name, profile in lines.items():
                with self.subTest(unit=capacity, line=name):
                    check = contextlib.nullcontext() if name in names else self.assertRaisesRegex(Stop, "above this unit's DDR run")
                    with check:
                        self.assertEqual(self.read(line(profile), unit=self.on(ram.get(capacity).run_top)).window, profile.owned)

    def test_a_registry_unit_takes_its_own_capacity_line(self):
        """Formerly every registry unit without a ram_window was pinned to the 16 GB line's exact request."""
        with self.registry({"third": {**RECORD, "esp_lba": 256, "esp_mib": 1, "data_partition": [512, 10],
                                      "ram_run_top": ram.get("12g").run_top}}):
            unit = pad_install.units()["third"]
        self.assertEqual(self.read(line(ram.get("12g")), unit=unit).window, ram.get("12g").owned)
        with self.assertRaisesRegex(Stop, "above this unit's DDR run"):
            self.read(unit=unit)

    def test_a_smaller_request_over_a_larger_run_is_accepted(self):
        for window in (ram.get("12g").owned, 9000 * MIB, 12288 * MIB, 8192 * MIB, 256 * MIB):
            with self.subTest(mib=window // MIB):
                self.assertEqual(self.read(adt(window)).window, window)
        self.assertEqual(self.read(adt(None)).window, 256 * MIB)     # DarwinBoot's own default

    def test_requests_darwinboot_cannot_parse_are_refused(self):
        for window in (0, 254 * MIB, 9001 * MIB, 13314 * MIB, 9000 * MIB + 4096):
            with self.subTest(window=window), self.assertRaisesRegex(Stop, "Unsupported DarwinBoot RAM window"):
                self.read(adt(window))

    def test_overlapping_memory_is_refused(self):
        sixteen, twelve = ram.get("16g"), ram.get("12g")
        cases = (
            (adt(sixteen.owned + ram.BLOCK), "overlaps /pram"),                        # one block into /pram
            (adt(sixteen.owned, sixteen.run, twelve.pram_base), "overlaps /pram"),     # /pram in the middle of the window
            (adt(twelve.owned, twelve.run, sixteen.pram_base), "outside its DRAM run"),
            (adt(256 * MIB, sixteen.run, ram.RUN_BASE - MIB), "outside its DRAM run"),
            (adt(twelve.owned, sixteen.run + (1 << 30), twelve.pram_base), "DRAM run ends at"),
        )
        for tree, reason in cases:
            with self.subTest(reason=reason), self.assertRaisesRegex(Stop, reason):
                self.read(tree)
        self.read(adt(sixteen.owned))                                                  # ends exactly where /pram starts

    def test_stale_build_metadata_is_refused(self):
        good = {"ram_window": ram.get("16g").owned, "default": "macos", "builder": "newer", "extra": {"x": 1}}
        self.assertEqual(self.read(record=good).record, good)
        trust = "EFI/UniXNU/Payloads/k273/kernel.macho.trustcache"
        for change, reason in (({"ram_window": 256 * MIB}, "RAM window differs"), ({"default": "older"}, "default boot entry"),
                               ({"files": {trust: OLD}}, "trust cache differs")):
            with self.subTest(reason=reason), self.assertRaisesRegex(Stop, reason):
                self.read(record={**good, **change})

    def test_menu_additions_are_accepted_and_the_default_stays_unique(self):
        self.read(menu=MENU + b'[[entry]]\ntitle="separator"\n[[entry]]\nid="tools"\ntype="efi"\npath="x.efi"\n')
        for menu in (MENU.replace(b'"xnu"', b'"efi"'), MENU + MENU[MENU.index(b"[[entry"):]):
            with self.subTest(menu=menu), self.assertRaisesRegex(Stop, "unique default XNU entry"):
                self.read(menu=menu)

    def test_module_bound_is_one_caches(self):
        """Two boot entries with 40 and 30 modules: each kernel is started with its own cache only."""
        second = "EFI/UniXNU/Payloads/older/kernel.macho.trustcache"
        self.assertEqual(self.read(count=40, more={second: cache(30)}).modules, 70)
        with self.assertRaisesRegex(Stop, "41 modules"):
            self.read(count=40, more={second: cache(41)})

    def test_image_record_without_a_byte_count(self):
        directory = self.root
        self.read()                                                                    # writes esp.img
        digest = sha(bytes(MIB))
        (directory / "esp.img.sha256").write_text(digest + "\n")
        with patch.object(pad_install, "read_esp_image", side_effect=lambda image, value, *rest: value):
            for info, reason in (({}, None), ({"bytes": MIB}, None), ({"bytes": MIB - 1}, "byte length"),
                                 ({"sha256": OLD}, "checksum"), ({"path": "other.img"}, "does not identify")):
                (directory / "esp.json").write_text(json.dumps({"image": {"path": "esp.img", "sha256": digest, **info}}))
                with self.subTest(info=info), (self.assertRaisesRegex(Stop, reason) if reason else contextlib.nullcontext()):
                    self.assertEqual(pad_install.read_esp(directory, self.unit, None), digest)

    def test_a_booted_image_is_restored_on_a_unit_without_a_measured_top(self):
        """The 16 GB line on a unit whose top nobody recorded: not taken for an install, but a backup that ran there is."""
        unit = self.on(ram.get("8g").run_top)
        with self.assertRaisesRegex(Stop, "above this unit's DDR run"):
            self.read(unit=unit)
        self.assertEqual(self.read(unit=unit, booted=True).window, ram.get("16g").owned)
        with self.assertRaisesRegex(Stop, "not built for LBA"):
            self.read(unit=pad_install.replace(unit, esp_lba=257), booted=True)


class Clock:
    """time as pad_install sees it: only sleep() moves it."""

    def __init__(self):
        self.now = 1000.0

    def monotonic(self):
        return self.now

    def sleep(self, seconds):
        self.now += seconds


class RunFixture(Fixture):
    """An Install without __init__: no executable, address, lock or run folder of the host is looked up."""

    def setUp(self):
        super().setUp()
        self.clock = Clock()
        clock = patch.object(pad_install, "time", self.clock)
        clock.start()
        self.addCleanup(clock.stop)
        self.lines = []
        self.run_dir = self.root / "run"
        self.run_dir.mkdir()
        run = self.tablet = Install.__new__(Install)
        run.__dict__.update(
            args=SimpleNamespace(pad="third", boots=1, rollback=None, login_secret=None), run=self.run_dir, poll=1.0,
            unit=Unit(SERIAL, "198.51.100.2", "en99", 256, 1, tuple(GPT), (512, 10), layout="pad2"),
            boot_timeout=240.0, maint_timeout=100.0, reboot_min_uptime=240, fixed_limits=set(),
            maintenance_active=False, maint_image="maintenance.img", rollback_plan=None, resume_number=None,
            resume_identity=None, resume_from_maintenance=False, preflight_ws_baseline=None, ws_report_baseline=None,
            pending_login_items=None, log=self.lines.append)
        for name in ("command", "remote", "ms", "fb"):                 # nothing here may start a process
            setattr(run, name, self.forbidden(name))

    def forbidden(self, name):
        def call(*args, **kwargs):
            raise AssertionError(f"device command in an offline test: {name} {args}")
        return call


class LateReadyTests(RunFixture):
    def maintenance(self, ready_after, in_abl=lambda now: False):
        start = self.clock.now
        self.tablet.fb = lambda *args, **kwargs: SimpleNamespace(returncode=0)
        self.tablet.maintenance_ready = lambda: self.clock.now - start >= ready_after
        self.tablet.abl = lambda: in_abl(self.clock.now - start)
        self.tablet.extend_maintenance = lambda: self.lines.append("extended")
        self.tablet.open_maintenance()
        return self.clock.now - start

    def test_a_late_maintenance_shell_is_used(self):
        self.assertEqual(self.maintenance(5), 5)
        self.assertEqual(len(self.lines), 1)
        self.assertEqual(self.maintenance(180), 180)
        self.assertIn("has left ABL fastboot", self.lines[1])

    def test_a_maintenance_boot_that_failed_still_stops(self):
        with self.assertRaisesRegex(Stop, "did not become ready"):
            self.maintenance(1e9, in_abl=lambda now: True)             # never left, or came back
        self.assertEqual(self.clock.now, 1100)
        with self.assertRaisesRegex(Stop, "did not become ready"):
            self.maintenance(1e9)                                      # hung on the way
        self.assertEqual(self.clock.now, 1100 + 100 + 240)
        self.tablet.fixed_limits = {"PAD_INSTALL_MAINT_TIMEOUT"}
        with self.assertRaisesRegex(Stop, "did not become ready"):
            self.maintenance(1e9)
        self.assertEqual(self.clock.now, 1440 + 100)

    def boot(self, ready_after, console_until=0.0, returns_to_abl=None):
        """Boot 1 answers SSH after READY_AFTER s; its kernel console prints until CONSOLE_UNTIL s."""
        run, start = self.tablet, self.clock.now
        console = self.run_dir / "boot-01/console/kernel-port0.txt"

        def elapsed():
            return self.clock.now - start

        def identity(log, timeout, **options):
            if elapsed() <= console_until:
                with console.open("ab") as handle:
                    handle.write(b".")
            return BootIdentity(SESSIONS[1], 101) if elapsed() >= ready_after else None

        @contextlib.contextmanager
        def capture(folder):
            console.parent.mkdir()
            yield

        run.capture_console, run.boot_identity = capture, identity
        run.abl = lambda: returns_to_abl is not None and elapsed() >= returns_to_abl
        run.reboot_maintenance = run.shot = run.log_probed_memory = run.dump_retained_console = lambda *args: None
        run.qualify_boot = lambda *args, **options: "PASS"
        run.final_state = lambda log: None
        outcome, seen = run.monitor_boot(self.run_dir, 1, SimpleNamespace(sha=NEW), None, None,
                                         manifest_matches=True, after_deploy=False)
        return outcome, elapsed()

    def test_a_late_boot_with_a_live_console_is_not_a_timeout(self):
        self.assertEqual(self.boot(700, console_until=690), ("PASS", 700))
        self.assertTrue(any("kernel console is active" in line for line in self.lines))

    def test_a_boot_in_time_is_unchanged(self):
        self.assertEqual(self.boot(60, console_until=60), ("PASS", 60))
        self.assertEqual(self.lines, ["Boot 1: PASS"])

    def test_a_silent_boot_times_out_after_its_last_output(self):
        outcome, waited = self.boot(1e9, console_until=30)
        self.assertEqual(outcome, "TIMEOUT")
        self.assertTrue(240 <= waited - 30 <= 242, waited)

    def test_a_limit_set_by_the_operator_is_the_whole_wait(self):
        self.tablet.fixed_limits = {"PAD_INSTALL_BOOT_TIMEOUT"}
        self.assertEqual(self.boot(700, console_until=690), ("TIMEOUT", 240))

    def test_a_guard_reset_during_a_late_boot_is_still_a_freeze(self):
        self.assertEqual(self.boot(1e9, console_until=1e9, returns_to_abl=400), ("FROZE", 400))


class RestorationTests(RunFixture):
    def test_only_the_boot_this_run_started_is_adopted(self):
        previous, current = BootIdentity(SESSIONS[1], 101), BootIdentity(SESSIONS[2], 102)
        folder, reads = self.root, []

        def installed(value):
            def read(log):
                reads.append(value)
                return value
            return read

        def late(number=1, attempt=folder, outcome="TIMEOUT", before=None, now=current, live=NEW):
            self.tablet.read_ssh_esp_sha = installed(live)
            return self.tablet.late_boot(number, attempt, outcome, before, now, NEW, self.root / "log")

        self.assertTrue(late())
        self.assertTrue(late(outcome=""))                              # interrupted while it waited
        self.assertTrue(late(number=2, before=previous))
        self.assertFalse(late(live=OLD))                               # another image is installed
        self.assertFalse(late(live=None))                              # unreadable: maintenance reads it
        self.assertEqual(len(reads), 5)
        self.assertFalse(late(attempt=None))                           # no boot was started
        self.assertFalse(late(now=None))
        self.assertFalse(late(number=2))                               # the session before it is not known
        self.assertFalse(late(number=2, before=current))               # it has not rebooted
        for outcome in ("FROZE", "FAIL gui-dead (x)", "FAIL boot (x)", "FAIL fastboot (x)"):
            self.assertFalse(late(outcome=outcome))
        self.assertEqual(len(reads), 5)

    def test_receipts_of_another_serial_are_refused(self):
        run = self.tablet
        run.check_recorded_unit(self.root)                             # no receipt yet
        for name in ("rollback.json", "install-intent.json"):
            path = self.root / name
            for row, good in (({"pad": "third"}, True), ({"pad": "third", "serial": SERIAL}, True),
                              ({"pad": "third", "serial": "bbbb0002"}, False)):
                path.write_text(json.dumps(row))
                with self.subTest(name=name, row=row), (
                        contextlib.nullcontext() if good else self.assertRaisesRegex(Stop, "written for another unit")):
                    run.check_recorded_unit(self.root)
            path.unlink()

    def test_a_verified_write_records_a_rollback_that_restores_the_same_bytes(self):
        run = self.tablet
        run.run = self.run_dir
        image = self.root / "candidate/esp.img"
        image.parent.mkdir()
        image.write_bytes(b"new")
        original = b"original"
        steps = []

        def writer(action, args):
            steps.append(action)
            backup = Path(args[args.index("--backup-dir") + 1]) / "esp.img"
            backup.write_bytes(original)
            return SimpleNamespace(returncode=0, stdout=f"ESP_WRITE_OK new={sha(b'new')} backup={backup} "
                                                        f"backup_sha={sha(original)}\n")

        run.run_writer = writer
        run.check_live_memory = lambda: steps.append("memory")
        run.write_esp(image, sha(b"new"), None)
        self.assertEqual((steps[0], len(steps)), ("memory", 2))        # the tablet's memory is checked before the write
        plan = json.loads((self.run_dir / "rollback.json").read_text())
        self.assertEqual((plan["pad"], plan["serial"], plan["sha"], plan["backup_sha"]),
                         ("third", SERIAL, sha(b"new"), sha(original)))
        self.assertEqual(Path(plan["backup"]).read_bytes(), original)
        run.check_recorded_unit(self.run_dir)

        # A changed backup or candidate, or another label, stops before maintenance is asked for anything.
        for change in ({"backup_sha": OLD}, {"sha": OLD}, {"pad": "fourth"}):
            with self.subTest(change=change), self.assertRaisesRegex(Stop, "checksum mismatch|different unit"):
                run.rollback({**plan, **change})

    def test_a_tablet_whose_memory_cannot_be_read_gets_no_write(self):
        run = self.tablet
        run.run = self.run_dir
        run.repo = INSTALLER.parents[1]
        image = self.root / "esp.img"
        image.write_bytes(b"new")
        run.run_writer = self.forbidden("run_writer")
        for code, text in ((1, ""), (0, "bm90IGEgdHJlZQ==\n")):         # no answer; an answer that is no device tree
            run.ms = lambda *args, **options: SimpleNamespace(returncode=code, stdout=text)
            with self.subTest(code=code), self.assertRaisesRegex(Stop, "maintenance FDT|Live memory preflight failed"):
                run.write_esp(image, sha(b"new"), None)
        self.assertFalse((self.run_dir / "rollback.json").exists())

    def test_restoration_does_not_depend_on_the_memory_policy(self):
        """rollback() hands the backup to read_esp_image as a booted image, and restores the ESP before anything else."""
        run = self.tablet
        backup, image = self.root / "backup.img", self.root / "esp.img"
        backup.write_bytes(b"old")
        image.write_bytes(b"new")
        seen = []

        def read(path, digest, unit, common, record=None, *, booted=False):
            seen.append((path, digest, booted))
            raise Stop("fixture: userland unknown")

        run.args.rollback = self.root
        run.repo = self.root
        run.maintenance_ready = lambda **options: True
        run.extend_maintenance = lambda: None
        run.reset_sdam = lambda *args: seen.append("sdam")
        run.park_maintenance = lambda: seen.append("parked")
        run.run_writer = lambda action, args: (seen.append((action, args[args.index("--to-sha") + 1])) or
                                               SimpleNamespace(returncode=0, stdout=f"ESP_ROLLBACK_OK {sha(b'old')}\n"))
        with patch.object(pad_install, "published_release", return_value=({"deployment": "deployment.tsv"}, {})), \
                patch.object(pad_install, "load_module", return_value=None), \
                patch.object(pad_install, "read_esp_image", read), \
                self.assertRaisesRegex(Stop, "ESP restored and tablet parked"):
            run.rollback({"pad": "third", "image": str(image), "sha": sha(b"new"),
                          "backup": str(backup), "backup_sha": sha(b"old")})
        self.assertEqual(seen, [(backup, sha(b"old"), True), ("rollback", sha(b"old")), "sdam", "parked"])


if __name__ == "__main__":
    unittest.main()
