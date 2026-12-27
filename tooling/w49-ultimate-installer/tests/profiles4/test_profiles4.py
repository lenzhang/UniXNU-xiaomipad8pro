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


if __name__ == "__main__":
    unittest.main()
