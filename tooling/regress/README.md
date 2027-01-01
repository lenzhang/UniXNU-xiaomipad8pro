# Regression read-backs: every fixed tablet bug, re-read on every install

A fix that was proven once on a tablet was never read again on the next image, so fixed bugs came back (the early-clock
row, the flip-to-copy regression, the aerial session storm). [checks.tsv](checks.tsv) holds one row per bug that was fixed
and proven on a tablet; [run-regress.py](run-regress.py) runs the rows on an installed system over SSH and FAILs the
read-back when a fix is gone.

**Rule (owner, 2026-12-09): closing a tablet bug means adding its row to `checks.tsv` in the same change.**

## Run

```
python3 tooling/regress/run-regress.py pad1 [--out DIR] [--only SUBSTR ...] [--sleep-once] [--quick]
```

`PAD` is a unit label of the installer. The target comes from the installer's own helpers, so nothing here names an
address, a serial or a host path: `PAD_INSTALL_<PAD>_SSH_TARGET` (or the link-local discovery on `PAD_INSTALL_<PAD>_SSH_IFACE`),
`PAD_INSTALL_SSH_KEY`, `PAD_INSTALL_SUDO_SECRET`, the unit registry (`PAD_INSTALL_UNITS`). The installer's environment already
carries them; by hand, source the same environment file the installer uses.

A row's command runs through `sh -c` on the tablet as the console user and is read-only. A command that begins with
`sudo ` runs through the installer's sudo transport: everything after that word runs under `sudo -S -p ''`, with the
credential on standard input. It is never in argv and never in a file this tool writes. Without a usable credential the
run stops (exit 2) before anything is judged.

Result per row: `PASS`, `FAIL`, `TIMEOUT` (no answer in the row's time; a failure), `ERROR` (the remote shell never ran:
SSH lost or sudo refused; a failure) or `SKIP` (a need of the row is not met on this boot, so nothing was judged).
Needs: `display-on`, `content` (swaps in the last second), `slept`, `aerial`, `vp09`, `uptime>=S`, `uptime<=S`, `idle>=S`.
A SKIP is never a pass: the summary shows it, and the row is judged on a boot that can show it.

* `--sleep-once` first sleeps the pad once with a timer wake 90 s out (the ledger's owner-free sleep read-back); the pad
  must suspend once more and come back in the same boot, or the sleep rows FAIL.
* `--quick` leaves out the rows marked `slow` (`ws-mem-flat-idle` waits its ten minutes).
* The run's own row `boot-same` FAILs when another boot session answers at the end.

Output: `OUT/regress.tsv` (a `# key=value` line per fact of the boot, then `id, ledger row, status, seconds, detail`), the
same lines on stdout and a last `RESULT PASS|FAIL (PASS=.. FAIL=.. SKIP=.. TIMEOUT=.. ERROR=..; ..)` line. Exit 0 when no
row failed, 1 when any row FAILed, timed out or errored, 2 when the checks file, the target or the credential was unusable.

## What a FAIL means on today's lines

A FAIL is the truth about the image, not a harness fault. On 2026-12-09: `clock-boot-calendar` (ledger row 24, open) FAILs on
every kernel that takes its calendar from the build time instead of the RTC (the K2 line) and passes from the kernel that
reads the RTC first. `flips-over-copies-while-lit` (rows 14 and 28) FAILed on pad1's r5u9u-K2 (every swap copied) and
passes from r5u9w on. Its log window starts at the later of now-3m and `kern.boottime` (2026-12-15): run shortly after a reboot,
`--last 3m` took its first line from the previous boot and read a falling flip counter (542 then 308) as a FAIL. `smmu-translation-on` FAILs on the same KCs. `boot-quiet-r1-not-disabled` (new, 2026-12-09) FAILs on
every system whose `piano-boot-quiet` helper still lists the eight R1 jobs, and PASSes from the first boot of the helper
that re-enables them. The installer integration is in [INTEGRATION.md](INTEGRATION.md).

## exFAT and FAT disks

`tooling/regress/fat-disks.sh pad1` (or `pad2`, or `here`) is a check of its own, because it writes: it makes three small disk
images (HFS+ as the control, ExFAT, MS-DOS), opens each twice, compares the file it wrote, and deletes them. It also reads
`fskitd`'s run count and whether the hidden boot partition is mounted. It takes about a minute and prints `RESULT PASS` or
`RESULT FAIL`. It cannot replace one look with a real stick: put a stick with photos in, open one, copy a file to it, eject it, and
read it on another computer.

## One whole graphics driver

`tooling/regress/gpu-driver-whole.sh pad1` (or `pad2`, or `here` as root on the tablet) reads which graphics driver is on disk, which
one programs see, and which files WindowServer has mapped, and compares them with the installed kit's manifest. After an update all
three rows are `PASS`. Between the two starts of an update, or after `install.sh --live` without a restart, `view` says `WAIT`: the
whole driver before. `FAIL view: a mixture` must never appear. It also prints the start times ([startup-jobs.md](../../docs/startup-jobs.md)).

## One whole update

`tooling/regress/update-whole.sh pad1` (or `pad2`, or `here` as root on the tablet) says whether the last update arrived: the running
kernel, the programs' stage and every installed file are of the version the update was to, `piano-update status` has no failure, and
the boot partition keeps none of its programs. Update to A, to B and back to A, and run it after each; all five rows are `PASS`
([tablet-update.md](../../docs/tablet-update.md#when-the-new-version-does-not-work)).

## The graphics driver's place

`tooling/regress/gpu-view-os.sh pad1 [APP]` (or `pad2`, or `here` as root on the tablet) says whether the driver comes from the OS
cryptex's folder, whether every path to it ends at one file, and whether all running programs have it from one place. With `APP` (a path
on the tablet) it opens that app and looks whether it is still there after 10 seconds: the installer of the Doubao input method is the
app that was not (W-581). About 20 seconds. Run it once on the kernel before (v1.3.7) as the control: there `place` and `app` must
`FAIL` and `agree` must `PASS`. With the new kernel and files every row passes.

## A USB stick

`PIANO_PSSH=<helper that goes over Wi-Fi> tooling/regress/usb-stick.sh pad1` (or `pad2`, or `here` on the tablet) watches the USB-C port
for 90 seconds while you put a stick in: the port, VBUS, the controller's role, USB devices, disks and volumes, one line a second.
Then `PASS` or `FAIL` for 5 V within 3 s, host mode within 5 s, device, disk, volume, and 64 MB written and read back in a folder of its
own, which it removes. The stick needs the port of the debug cable, so the row runs on without a connection: change the cable, put it
back later and read the result with `usb-stick.sh pad1 log`. VBUS is reported about every 5 s; the row counts 5 V as late only when a
report made after the 3 s is still low. Take a stick with exFAT or FAT and 80 MB free, and run it three times: after a start with
nothing in the port, after a wake, and right after the Mac's cable. On v1.3.7 the first two must `FAIL` (the control).

## Add a row

One tab-separated line, nine columns, no tab or newline inside a field:

| column | what it holds |
|---|---|
| `id` | `kebab-case`, unique; the name the summary prints |
| `ledger row` | the row of the ledger (several as `14, 28`), or `new` with the date |
| `command` | read-only, absolute paths, one `sh -c` line; `sudo ` first only for what needs root; `launchctl` only as `launchctl print-disabled <domain>` (the override table, a read) |
| `expected` | the rule, below |
| `known-positive` | a real line from a capture, as the text that passes; for a `nore`, the failing line the fix removes |
| `needs` | the needs of the row, space separated, or empty |
| `owner-free` | `yes` (run on every install) or `no` (attended: listed, never run) |
| `verified` | where the OID or the log line is read in the code of this tree (`package/...`, `patches/...`, or `xnu` for XNU's own), or `UNVERIFIED` with why |
| `opts` | `timeout=S`, `slow` |

The rule is a list of clauses joined by ` && `:

* `re PATTERN`: a line of the output matches.
* `nore PATTERN`: no line of the output matches.
* `count PATTERN -> EXPRESSION`: `n` is the number of matching lines.
* `num PATTERN -> EXPRESSION`: the named groups of the first match (a number when they read as one); the expression also
  sees `host_now` and `kmg(value, unit)`.
* `skip unless PATTERN`: SKIP when no line matches (the feature is not on this boot: nothing to count).

A PASS also needs the command's own exit status to be 0 or 1 (1 is `grep` finding nothing).

Before committing the row: grep the OID in this tree and name the file in `verified`. The 12-08 read-back named
`machdep.piano_policy_display_sleep_requests`, which nobody registers; the right leaf was `..._served`.
[tests/test_run_regress.py](tests/test_run_regress.py) refuses an OID that is not in its table with its registration line,
and a `verified` column that names no file of this tree. A format that was read only on the host is `UNVERIFIED` on the pad
until a run prints it. Keep captures clean: no address, serial, SSID, MAC or account name in the file.

## Limits, so a result is read right

* Boot-time kernel lines are read with `log show --last boot`, not `dmesg`: the pad's message buffer wraps within a boot,
  and a line of the first second is gone from it by the time the desktop is up.
* `clock-boot-calendar` checks the early RTC record. `clock-wall-after-sync` checks wall time from 180 s after boot.
* `clock-boot-calendar` reads a mismatch stamped with one digit of seconds (`[0s]` to `[9s]`): the first report printed
  `[0s]` on every boot captured so far. A later line is timed's step and is not a FAIL.
* `ws-mem-flat-idle` is `UNVERIFIED` on the pad: its format was read on the host's tools.
* `pmset-defaults-no-override` judges no timer value (owner 12-09: the owner's pmset values are the owner's). It PASSes when
  piano-pmset-defaults has a state line per source (applied, or skipped because timers were there first) and no source it
  skipped was written this boot (no "<Source> Power: set" logger line after a skipped line).
* `ncm-no-ntb-in-timeouts` counts a line no tablet has printed yet; the row SKIPs until the NCM link is up this boot.
* `boot-quiet-r1-not-disabled` judges the first restore batch of `piano-boot-quiet` (docs/userland.md, "Boot quiet policy"):
  the eight one-shot calendar jobs read `enabled`, or have no line at all, in `system` and in `gui/501` (the tablet account;
  a read-back that runs as another account FAILs on the header count, it never passes). The table's form was read on the
  build Mac only, so the row is `UNVERIFIED` on the pad until a run prints it. A label the owner had disabled before the
  unit (the receipt's original `true`) stays disabled by design and reads FAIL here, naming the label.
* `boot-quiet-r2-appdirectory-enabled` judges the R2 restore (docs/userland.md): `com.apple.duetexpertd`, the host of the Apps
  window's app list, reads `enabled` or has no line in `gui/501`. It FAILs on every system that still carries the helper of
  12-09 (pad1 on Step 3.6.75: the Apps grid was empty). The `=> enabled` form was read on pad1 on 2026-12-19.
* `startup-two-helpers-no-login-items` (2026-12-26, docs/startup-jobs.md): launchd has the system helper, the session helper and
  the USB recovery shell from the App-cryptex view; every task the owner did not switch off has its program; two long-running
  tasks are children of the system helper; no job file of ours is in a /Library or user launchd directory; and Background Task
  Management has no record of ours but Piano Monitor's app switch and the snapshot test tool. It FAILs on every earlier layout.
* `iconcache-sync-driver-recorded` reads `piano-iconcache-sync --status` as root: the recorded fingerprint is the installed
  Metal driver's, so the icon store was emptied after the last driver change. It FAILs where the unit is not installed (pad1 on
  Step 3.6.75, which kept blank icons of an older driver), never ran, or recorded another driver; the owner's kill switch passes.
* `video-arena-kva` reads the page-list backing's arena line (`kernel-va-bytes`: 4 views under 33,000,000 bytes, 8 views under
  300,000,000). A boot with no session arena line at all (a fresh idle cold boot with no aerial decoder session) SKIPs on either
  pad: nothing was counted. On an image whose arenas still hold a kernel mapping it FAILs, as it should (a line with no
  kernel-va-bytes at all, a view count other than 4 or 8, or `session arena allocation refused` in the log); a session that
  copies its pictures out names its RAW views in the count.
* `wifi-menu-join-600-ping` never SKIPs. It judges the boot's last accepted menu join by the path airportd chose for it, read
  from the accepted SET 20's `h0c` word: `0x00001000` is the SAE lane (`machdep.piano_wifi_sae_state` joins and verified at
  least 1, and every SAE join this boot accepted was verified), `0x00000008` the WPA2-PSK path; both carry the 600-ping soak to
  the default gateway, which must be the join's interface. Any other word, no accepted line (`menu-join none this boot`) or a
  lost ping FAILs: a WPA2/WPA3 transition access point is not read as WPA2-PSK, the word says which path it took (review
  P1-1, 2026-12-09). It takes about two minutes, it is `UNVERIFIED` on the pad until a boot prints the accepted line, and a pad
  out of range of its network FAILs it: run it where the pad joins.
* The step-3.1 rows (2026-12-10). `memplan-pil-gate-adopted` reads word 7 of `/chosen/piano-inherited-dma-why`: its low
  nibble is the PIL gate, and `f` means the modem and ADSP spans were adopted. Its known-positive is pad2's 12-10 capture
  with the stock-tree MPSS FD. `prexnu-stage-byte-handoff` reads SDAM `0x7100[0x71]` through the survey. It must hold
  `0x30`: this boot's DarwinBoot stamped the XNU jump, and nothing clears the cell before the next FD. A boot from an FD
  without the stage byte leaves `00` and FAILs. `pon-history-snapshot` counts the PMIC PON FIFO entries that
  `piano-pon-history=1` logs. The last two rows are `UNVERIFIED` on the pad until an installed boot prints them. The
  memory size itself is judged per unit by the installer, not here. `memplan-top-headroom-2mib` (2026-12-10) reads the same
  boot's plan and /pram and holds the window-at-/pram rule: the window (`piano-memory-plan` base + size) ends exactly at /pram's
  start, /pram is 2 MiB-aligned inside MAIN and MAIN ends one block above it. No per-unit number is in the row: pad1 and pad2
  both satisfy it, and the 4 MiB headroom of before 0006's rule change FAILs it by 2 MiB. It is `UNVERIFIED` on the pad until
  an installed boot prints the two properties.
* A need that an install flow never meets (`slept`, `vp09`) leaves its row SKIP. Run with `--sleep-once` after an install,
  and after a VP9 clip, to judge them.

## No persistent pmset timers from a test

[pmset_guard.py](pmset_guard.py) fails on any command line that sets `sleep`, `displaysleep` or `disksleep` with pmset
(defaults-audit C8, 2026-12-09: a check's `pmset -a sleep 0 displaysleep 0 disksleep 0` stayed in the owner's store).
A test holds the pad awake with `caffeinate -dimsu -t RUN_S` or `-w PID`; a line that restores the macOS stock values
carries the marker `pmset-restore`. `tests/test_pmset_guard.py` runs it over `tooling/` and `scripts/`; run it over the
host harness folders too: `python3 tooling/regress/pmset_guard.py DIR ...`.

## The defaults-audit rows (2026-12-09)

Four rows whose `ledger` is `new 2026-12-09` guard that no unit of ours overrides the owner's own macOS setting again. They have no
tablet capture of their own: the `known-positive` of a `nore` row names the line the removed code printed, read from its source,
and `verified` says what the host test guards. The two owner-free ones run on every install:

| id | what it reads | the line it must not find |
|---|---|---|
| `lock-screen-setting-untouched` | the owner's two Lock Screen values, then this boot's log of `piano-power-settings` | a Lock Screen write: `askForPassword 0 -> 1, askForPasswordDelay 300 -> 0` (written at every start before 2026-12-09, so "after 5 minutes" was "immediately" again after a reboot) |
| `spotlight-flags-not-rewritten` | `mdutil -s` of `/` and Data, then this boot's log of the two Spotlight units | `volumes: indexing on ... (mdutil -i on)` and `spotlight: indexing paused on ... (mdutil -i off)`: the owner's `mdutil -i off` turned back on |
| `lw-quiet-active-resumed-at-login` | process of the temporarily restored `piano-lw-quiet` task, the console owner and `audiomxd`'s process state | `lw-quiet=active` plus `lw-quiet=resumed-at-login`; `lw-quiet=inactive` or `lw-quiet=not-resumed-at-login` fails. TODO(macos-27.3-ga): remove with the temporary macOS 27.3 beta workaround |

The first two read FAIL on the old units only on a boot where the owner's value was actually being overwritten (the old daemon
wrote nothing when the values already were 1 and 0): that is the boot where the row matters. A `nore` pattern is never spelled in
its row's own predicate. The one-time put-back of an earlier battery-saver pause (`spotlight: an earlier version had paused
indexing on ...`) does not match the Spotlight row.

Two are attended (`owner-free = no`): `passd-owner-state-recorded`, read after the owner ran
`launchctl enable gui/501/com.apple.passd` and logged in again (`policy=owner`), and `installer-hold-ended`, read after an install
exited (`caffeinate=none`): during an install the installer's own hold is in force by design, so this one can never be an
owner-free row of a run the installer itself starts.

## The WindowServer-on-Direct gate (2026-12-15, HARD)

`python3 tooling/regress/ws-direct-gate.py PAD [--since dock|now|EPOCH] --out DIR` (exit 0 PASS, 1 FAIL, 2 VOID; the caller
holds the pad lock and counts VOID as FAIL). Run it on every pad whose WindowServer renders through Direct: in the post
check of every install of a whole-system Direct kit (`--since dock`), and right after every live apply of a Direct, Core
Animation or WindowServer change (`--since now`), before a kit that carries the change is built. A FAIL is an install FAIL,
never a GUI-only waiver.

It reads twice as root, --min-desktop-s (300) apart, and in between one `log show --style ndjson` over the window, every
event transferred and checked against log's own count. FAIL: any Core Animation Metal "Failed to allocate", "nil linear
texture", "SYSMEM pass build failed", "render aperture exhausted", "missing render BO range", "used_mask names components",
"MTLTexture creation failed", "Direct timeout site=", RenderBox "unable to create texture" (any process), SkyLight's
"Detected command buffer completion failure" (WindowServer), a WindowServer crash report or restart, a Dock restart, a
RenderBox spinner (ControlCenter, NotificationCenter, com.apple.dock.extra) at 10 % of a CPU or more. VOID unless all
known-positives hold: WindowServer has the Direct executable and libpiano_a830_direct.dylib mapped and no Turnip ICD at
both reads (lsof), PianoA830's kernel "R3b DISPLAY" line and this run's `logger` marker, both of this boot and inside the
window. Recorded: the Direct files' sha256, WindowServer's GPU import residency (imports, import-bytes, window) at both
reads, the spinners' CPU share. `--count FILE.ndjson --boot --start --end --marker` grades a saved read. Why: on 12-15
pad1 S36p38 logged tens of thousands of these (no wallpaper, no menu bar, a capture abort) while runs=1, the timeout
counters and the CA host all passed.

## The GB score gate (2026-12-15, HARD)

`python3 tooling/regress/gb-perf-gate.py run PAD --out DIR --runner RUNNER --kit LABEL [--lock-held]` (exit 0 PASS,
1 FAIL; the install chain runs it after the WindowServer-on-Direct gate). Why: pad1 went from GB7.1 CPU 2276/7322 (S36p36)
to 2043/5495 and Metal Path Tracer 0 (S36p39) while every other gate stayed green; none measured the owner's goal.

- One GB7.1 CPU run and one GB7.1 Metal run on the INSTALLED kit through the GB lane's runner (run-gb71-ab.sh): every
  PIANO_* launch variable and PIANO_ALT_NAM_EXEC removed, so Geekbench loads the system bundle; charge hold per run,
  chill to die <= 42 C, quiet check, settle to max cpufreq hot_dC <= 60 C (both clusters) after the HID login.
- FAIL: SC or MC more than 3 % below the pad's reference; any Metal workload 0 or more than 5 % below its reference
  workload. A workload at 0 FAILs even a VOID run (a 0 is not thermal).
- VOID (WARM-START, STILL-LATCHED, SETTLE-TIMEOUT, VOID-LATCH, QUIET-FAIL, SPIN of a process other than WindowServer,
  NO-RESULT): that part is rerun once cold in a fresh folder; VOID twice = FAIL. WindowServer load is measured, not VOID.
- References: one JSON file per checkout (`GB-PERF-REFERENCE.json` in the git-ignored host-check notes; each pad only against its own);
  `ref-set` / `ref-show` manage it. A valid run raises a reference only beyond noise: CPU when SC and MC are both
  >= 2 % higher, GPU when the total is >= 2 % higher, each workload keeping its old value unless > 3 % higher (old values
  kept as history).
- Known-pending code FAILs: `known-add PAD WORKLOAD --kits KIT --fixed-in NEXTKIT --reason TEXT` (named kits only). A
  matching failure is logged `KNOWN-FIXED-IN NEXTKIT reason` and does not count; when it is the only failure the verdict
  is FAIL-KNOWN (exit 4): the next kit is not blocked if it carries the fix and a host GB rerun shows it.
- A FAIL blocks the next kit. The lead classifies it code or env with evidence; a code FAIL gets the pre-built
  single-change variants and a hash-diff bisect, and the pad stays on the better of the two kits.
- Fail-closed: `run` writes a provisional VOID verdict first; SIGHUP/SIGTERM/SIGINT stop the runner's process group
  (its EXIT trap restores the pad) and leave VOID (exit 2); an attempt whose runner did not end with rc=0 (signal,
  timeout, other rc, or no rc because the gate was killed) is VOID in every part; a missing part is VOID (NO-RESULT).
  Callers PASS only when `check DIR` prints PASS (a missing, provisional or inconsistent verdict is VOID). Run the gate
  and its chain in detached tmux, never bound to a Terminal window.

## Tests

`python3 scripts/ci/self-tests.py --only tooling/regress` runs [tests/test_run_regress.py](tests/test_run_regress.py) with no
tablet: `checks.tsv` against this tree, the rule grammar, and `run-regress.py` end to end over a fake `ssh`
([tests/fake_ssh.py](tests/fake_ssh.py)) whose answers are lines captured on the installed systems: every fix is read back
in its healthy form and in the form it must not return to. The menu-join row's command is also run on the host itself, with
stubs for the tablet's `log`, `sysctl`, `route` and `ping`, for both log shapes and the no-join shape.
