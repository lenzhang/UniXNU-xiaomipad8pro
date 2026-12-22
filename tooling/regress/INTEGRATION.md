# Installer integration: the read-back after boot 2

For the lead to apply in `tooling/w49-ultimate-installer/pad_install.py`; nothing in the installer was changed by the
suite's change. Two edits, ten lines, as a method of `Install` beside `verify_current_gui`, the installer's own
after-the-fact gate. The method below was run as written against the suite's fake `ssh`: a healthy boot gave `RC=0` and the
line `Regress read-back: RESULT PASS (PASS=18 FAIL=0 SKIP=4 TIMEOUT=0 ERROR=0; 1 attended rows not run; TSV ...)`, one
broken row gave `RC=1` and `RESULT FAIL (PASS=17 FAIL=1 ...)`.

**1. A method on `Install`** (beside `verify_current_gui`):

```python
    def readback_regress(self):
        """The fixed-bug read-backs (tooling/regress/README.md): every owner-free row of checks.tsv on the installed system."""
        log = self.run / "regress.log"
        result = self.command([os.environ.get("PAD_INSTALL_PYTHON") or "python3", "-B", self.repo / "tooling/regress/run-regress.py",
                               self.args.pad, "--out", self.run / "regress"], log, float(os.environ.get("PAD_INSTALL_REGRESS_TIMEOUT", "1800")))
        summary = [line for line in result.stdout.splitlines() if line.startswith("RESULT")]
        self.log(f"Regress read-back: {summary[-1] if summary else f'no RESULT line (exit {result.returncode})'}")
        return result.returncode
```

**2. The end of `boot_series`**, where a passed final boot returns today:

```python
            if deployed or number == self.args.boots:
                require(self.readback_regress() == 0, f"FAIL read-back: a fixed tablet bug is back ({self.run / 'regress'})")
                return
```

`if deployed or number == self.args.boots: return` is the line it replaces. It sits after `raise Stop(f"Boot {number}: {outcome}")`,
so the call runs only once the final boot printed PASS: the ESP and the userland are final by then, and a FAIL is a
read-back FAIL (`STOP: FAIL read-back ...`, exit 1), never a rollback. The control flow before it is untouched.

What the lead should know before applying it:

* The subprocess inherits the installer's environment (`PAD_INSTALL_<PAD>_SSH_TARGET` / `_IFACE`, `PAD_INSTALL_SSH_KEY`,
  `PAD_INSTALL_SUDO_SECRET`, `PAD_INSTALL_PYTHON`) and rediscovers the target by the installer's rules. It takes no tablet
  lock, and it builds its own run folder under a temporary `PAD_INSTALL_RUNS`, so no stray folder lands among the install runs.
  Evidence of the run: `<run>/regress/regress.tsv` and `<run>/regress.log`.
* Time: about two minutes when the panel is lit. `ws-mem-flat-idle` waits its ten minutes once HID has been idle for two
  (the usual state after the gates), so budget a quarter of an hour; `PAD_INSTALL_REGRESS_TIMEOUT` bounds it and `--quick`
  in the command leaves the slow row out.
* `sleep-no-selfwake` needs a completed suspend and `vp9-first-psc-no-quarantine` needs a VP9 request. A missing
  prerequisite yields SKIP. The clock rows check the boot RTC record and wall time after synchronization.
* `wifi-menu-join-600-ping` (ledger 18) never SKIPs and adds about two minutes (600 pings) to every read-back. It judges the
  final boot's menu join by the `h0c` word of its accepted SET 20 line, so a pad whose final boot did not join its network
  FAILs it (`menu-join none this boot`) and the install ends `FAIL read-back`: install where the pad reaches its network.
* On a kernel that takes its calendar from the build time (every K2 kernel of 2026-12-09) the read-back FAILs on
  `clock-boot-calendar` (ledger row 24, open). That is the suite doing its job: land that fix, or the install of such an
  image ends `FAIL read-back` until it does.
* `tests/test_pad_install.py` needs a case for it: after the final boot's PASS, the fake tablet answers the read-back's
  commands with a `RESULT PASS` line (one PASS, one FAIL with the STOP line).
