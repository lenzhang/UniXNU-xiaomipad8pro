# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Only synthetic panel inputs. Never invoke the firmware compiler."""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

path = Path(__file__).resolve().parents[1] / "touch/stage.py"
spec = importlib.util.spec_from_file_location("picker_stage", path)
stage = importlib.util.module_from_spec(spec)
spec.loader.exec_module(stage)


class Stage(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(dir=Path.cwd())
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        pins = patch.object(stage.fwsets, "SETS_DIR", self.root)
        pins.start()
        self.addCleanup(pins.stop)
        env = patch.dict(os.environ, PIANO_TOUCH_FW_DIR=str(self.root),
                         PIANO_TOUCH_CALIBRATION="", PIANO_FWSET="os3")
        env.start()
        self.addCleanup(env.stop)
        self.rows = []
        for panel, data in (("boe", b"\x01\x02"), ("csot", b"\x04\x08")):
            name = f"novatek_nt36532_piano_fw_{panel}.bin"
            (self.root / name).write_bytes(data)
            self.rows.append(dict(name=name, bytes=len(data), sha256=hashlib.sha256(data).hexdigest()))
        self.pins("os3")

    def pins(self, name):
        (self.root / f"{name}.json").write_text(json.dumps(dict(id=name, files=self.rows)))

    def test_overlay(self):
        with patch.object(stage.subprocess, "run") as run:
            stage.stage(self.root)
        dest = self.root / "touch"
        text = (dest / "TouchFirmware.h").read_text()
        self.assertIn("boe[] = {\n1,2,", text)
        self.assertIn("csot[] = {\n4,8,", text)
        for name in ("controller.h", "confirm.h", "pointer.h", "pointer.c"):
            self.assertEqual((stage.HERE / name).read_bytes(), (dest / name).read_bytes())
        self.assertEqual(run.call_count, 5)
        self.assertIn("--none", run.call_args_list[0].args[0])
        for unit, call in zip(("bus", "controller", "engine", "geni"), run.call_args_list[1:]):
            assembly = dest / f"panel_{unit}.inc"
            self.assertIn(assembly, call.args[0])
            self.assertIn(str(assembly), (dest / f"panel_{unit}.S").read_text())

    def test_pin_miss(self):
        (self.root / self.rows[1]["name"]).write_bytes(b"\x08\x04")
        with self.assertRaises(ValueError):
            stage.stage(self.root)
        self.assertFalse((self.root / "touch/TouchFirmware.h").exists())

    def test_missing(self):
        (self.root / self.rows[0]["name"]).unlink()
        with self.assertRaises(FileNotFoundError):
            stage.stage(self.root)

    def test_active_set(self):
        (self.root / self.rows[1]["name"]).write_bytes(b"\x08\x04")
        self.rows[1]["sha256"] = hashlib.sha256(b"\x08\x04").hexdigest()
        self.pins("os4")
        os.environ["PIANO_FWSET"] = "os4"
        self.assertIn("csot[] = {\n8,4,", stage.render_touch_firmware(self.root))


if __name__ == "__main__":
    unittest.main()
