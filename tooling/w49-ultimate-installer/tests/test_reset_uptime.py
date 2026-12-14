"""reset_to_abl's settle (experiment E, 2026-12-15): a console reset into ABL waits until the running system's uptime is
>= RESET_MIN_UPTIME s. The boot time comes from kern.boottime's '{ sec = N,' field, never its usec."""
from pathlib import Path
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import pad_install  # noqa: E402

SESSION = "0A1B2C3D-0000-4000-8000-000000000001"


def installer(stdout, returncode=0):
    stub = SimpleNamespace(args=SimpleNamespace(pad="pad2"), logged=[])
    stub.remote = lambda shell, log, timeout=10: subprocess.CompletedProcess([], returncode, stdout)
    stub.log = stub.logged.append
    stub.boot_identity = lambda log, timeout=10: pad_install.Install.boot_identity(stub, log, timeout)
    return stub


class ResetUptime(unittest.TestCase):
    def settle(self, stdout, now, returncode=0):
        stub = installer(stdout, returncode)
        with tempfile.TemporaryDirectory() as directory, \
                patch("pad_install.time.time", return_value=now), patch("pad_install.time.sleep") as sleep:
            pad_install.Install.settle_before_reset(stub, "installer preflight", Path(directory) / "preflight-console")
        return [call.args[0] for call in sleep.call_args_list], stub.logged

    def test_boot_time_is_the_sec_field(self):
        for usec in ("123456", "99999999999"):
            with self.subTest(usec=usec):
                stub = installer(f"{{ sec = 1797280150, usec = {usec} }} Tue Dec 15 04:29:10 2026\n{SESSION}\n")
                self.assertEqual(stub.boot_identity(Path("/dev/null")).epoch, 1797280150)

    def test_young_system_waits_the_gap(self):
        sleeps, logged = self.settle(f"{{ sec = 1797280150, usec = 99999999999 }} Tue Dec 15\n{SESSION}\n", 1797280150 + 30)
        self.assertEqual(sleeps, [pad_install.RESET_MIN_UPTIME - 30 + 2])
        self.assertIn("uptime 30 s < 120 s", logged[0])

    def test_settled_or_silent_system_does_not_wait(self):
        line = f"{{ sec = 1797280150, usec = 0 }} Tue Dec 15\n{SESSION}\n"
        self.assertEqual(self.settle(line, 1797280150 + 120)[0], [])
        self.assertEqual(self.settle("No SSH destination ready for pad2\n", 1797280150, 69)[0], [])

    def test_wait_is_bounded(self):
        # A tablet clock ahead of the host gives a negative uptime: the wait is still at most RESET_MIN_UPTIME s.
        sleeps, _ = self.settle(f"{{ sec = 1797280150, usec = 0 }} Tue Dec 15\n{SESSION}\n", 1797280000)
        self.assertEqual(sleeps, [pad_install.RESET_MIN_UPTIME])

    def test_reset_to_abl_settles_before_the_console_reset(self):
        source = Path(pad_install.__file__).read_text()
        body = source[source.index("    def reset_to_abl("):source.index("    def settle_before_reset(")]
        self.assertLess(body.index("self.settle_before_reset(purpose, log_dir)"), body.index('"reset fastboot"'))


if __name__ == "__main__":
    unittest.main()
