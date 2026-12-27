# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check actual staged menu waits. Pass the UniXNULib directory as argv[1]."""
import re
import sys
import unittest
from pathlib import Path

LIB = Path(sys.argv.pop(1)) if __name__ == "__main__" and len(sys.argv) > 1 else None
GUARD = Path(__file__).resolve().parents[3] / "firmware/bootmenu/guard"
FUNCTION = re.compile(r"^(?:[A-Za-z_][\w ]*[ *])?(\w+) ?\((?!.*;\s*$)")


def enclosing(text, function):
    if text.startswith("}"):
        return None
    match = FUNCTION.match(text)
    return match.group(1) if match and not text.startswith("#") else function


def violations(name, source):
    function = None
    errors = []
    for number, text in enumerate(source.splitlines(), 1):
        function = enclosing(text, function)
        if re.search(r"\b(?:WaitForEvent|Stall|PianoGhWdtPing)\s*\(", text) and function != "PianoMenuWait":
            errors.append(f"{name}:{number}: {function or '?'} bypasses the menu wait")
    return errors


class WatchdogTests(unittest.TestCase):
    def test_rejects_a_menu_with_its_own_wait(self):
        for body in ["gBS->Stall (5000)", "gBS->WaitForEvent(1, events, &idx)", "PianoGhWdtPing()"]:
            self.assertTrue(violations("menu", f"Menu (void)\n{{\n  {body};\n}}"))

    def test_synchronous_feed(self):
        tick = (GUARD / "PianoTick.h").read_text()
        self.assertLess(tick.index("PianoGhWdtPing();"), tick.index("gBS->Stall("))
        for name in ("PianoTick.h", "PianoWait.h", "PianoFullMenu.inc"):
            self.assertEqual([], violations(name, (GUARD/name).read_text()))

    @unittest.skipUnless(LIB, "requires a staged UniXNULib")
    def test_staged_callers(self):
        for name in ("Menu.c", "PianoTools.c", "PianoPicker/uefi_picker_glue.c"):
            with self.subTest(name=name):
                source = (LIB/name).read_text()
                self.assertEqual([], violations(name, source))
                self.assertRegex(source, r"\bPiano(?:WaitKey|MenuWait)\s*\(")

    @unittest.skipUnless(LIB, "requires a staged UniXNULib")
    def test_confirmations_require_release(self):
        for name, count in (("Menu.c", 1), ("PianoTools.c", 2)):
            self.assertEqual(count, (LIB/name).read_text().count("PianoIdleSeconds (), TRUE)"))


if __name__ == "__main__":
    unittest.main()
