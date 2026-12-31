# Installed GUI checks

Build the arm64 probe on the Mac that owns the tablet's USB and C920 connections.

```sh
mkdir -p out/piano-gui-checks
bash tooling/native/piano-gui-checks/build.sh out/piano-gui-checks/gui
```

Source [the spec fragment](../../tooling/native/piano-gui-checks/gui-checks.spec) from the harness-approved actions file for a `tabletrun.sh` spec with `BOOT=installed`, `KIND=observe` and `REC_C920=0`. The harness owns the installed boot, lock, desk login and teardown. Its compiler binds `verify` steps to registered actions and fixed step lists. Register the GUI action and its step with the harness before submitting a spec. Use `desklogin` and a `shot desktop-reference` before the action. If the plan needs an optical gate, grade that still in the actions file. The harness's `lit` step requires continuous recording.

An actions file can wire `verify gui-checks` as follows. Set `GUI_SSID_FILE` and `GUI_REDACT` in the host actions environment. `GUI_REDACT` points to the harness's `redact-wifi.py`. Set `GUI_BIN` if the build lives outside `out/piano-gui-checks/gui`.

```bash
source tooling/native/piano-gui-checks/gui-checks.spec

verdict() { printf '%s\n' "$1" >> "$R/verdict.txt"; log "verdict: $1"; }
fexpect() { grep -Eq -- "$2" "$R/$1"; }

verify_action() {
    case "$1" in
        gui-checks) gui_checks_installed ;;
        *) return 2 ;;
    esac
}
```

Use a visible, previously saved Wi-Fi test network with DHCP and auto-join enabled. Keep the local UTF-8 fixture file outside the repository. It accepts one SSID line or a single `ssid=` entry. The Wi-Fi phase sends only the SSID on stdin to a mode-0600 file in the tablet's staging directory. It saves scalar receipts through the redactor. The fragment uses C920 stills only during brightness checks because Wi-Fi images could show network names. The desktop account must match the harness USB SSH account, and the tablet must use installed Data (`data-persist=2`).

## Battery Energy Mode picker

For a dedicated installed observation on v13.1y12q, register `verify gui-energy-picker` through the same harness action and desktop gates. Add this case to `verify_action`.

```bash
gui-energy-picker) gui_checks_installed energy-picker ;;
```

Use an unlocked English-language desktop and keep the power source steady. The opt-in action uses the same native build, staging checks and Accessibility probe. It needs neither Wi-Fi fixtures nor camera evidence.

The check reads the active `pmset -g` mode, both preferences from `pmset -g custom` and the original powerd and driver state. It opens System Settings directly to Battery. It finds the pop-up for the active power source and uses AX presses on the named menu items. The cycle visits Low Power, Automatic and High Power, starting after the initial mode so each selection proves an actual change.

Each selection must read back in AX and propagate within 15 seconds to `pmset`, both `notifyutil` states, both `machdep.piano_policy_*` flags, the PianoThermal profile in `machdep.piano_cpufreq_state` and the PianoA830 ceiling in `machdep.piano_gpu_state`. PianoPolicy's written ceiling and fresh GPU state confirm the 342 MHz Low Power limit and its release. The inactive power source's preference must stay at its original value. For Automatic, PianoThermal must report profile 0 for the default policy rule or profile 2 for `piano-policy-profile=2`.

The session journals both original preferences before opening Settings. On success, error or INT/TERM/HUP it quits Settings normally, restores either changed preference with source-specific `pmset` writes and verifies both preferences. The runner then reads back the full chain with a fresh driver sample. The harness exit handler retries cleanup under the same lock as the AX operations and retains the recovery journal if it cannot confirm cleanup.

The private capture is `gui-checks/energy-picker.json` under the harness results directory. When the picker or menu is missing or ambiguous, the receipt includes a bounded AX hierarchy with roles, labels and identifiers. Those labels can contain desktop account details. The pure-Python grader can replay the capture offline.

```sh
python3 tooling/native/piano-gui-checks/grade.py energy-picker "$R/gui-checks/energy-picker.json"
```

**PASS** (0) requires three genuine selections and verified cleanup. **FAIL** (1) means usable evidence shows a wrong selection, propagation mismatch or cleanup failure. **VOID** (2) means the action or its evidence could not establish a result, such as a missing picker, stale sample or empty capture. The host tests build the native helper and exercise the harness with mocked transport and AX receipts. A desktop run is still needed to validate the live Battery AX hierarchy and the installed picker.

## Results

In the harness results directory, read `verdict.txt` for the checks, `gui-checks/` for scalar evidence and `shot-brightness-*.jpg` for the C920 stills. The fragment returns 0 when every check passes, 1 for a graded failure, or 2 for a setup or cleanup failure. In harness dry mode it records an INFO verdict and returns 0 without contacting the tablet or requiring a build or secrets.

- **Wi-Fi row click.** The helper locates the menu-bar Wi-Fi extra owned by Control Center, opens the popover, inventories pressable rows and finds an exact SSID match. It expands Other Networks when necessary. The saved receipts confirm that the menu opened and the target row was found. If the boot already joined the target, the runner disassociates once to create a baseline. The helper checks again immediately before pressing the row. Within 30 seconds of the press, the driver must report the exact SSID on `en0` with active link and a DHCP ACK and lease matching the configured IPv4 address.
- **Wi-Fi toggle.** The same popover switch must cause GET19 to report off and the link to drop within 15 seconds. The runner holds off for at least five seconds, then presses the switch back on. Power, target association and a matching DHCP lease must return within 30 seconds. Both windows use tablet monotonic timestamps. The runner attempts to restore power through the menu if the cycle is interrupted.
- **Brightness via AX value.** The helper opens Control Center Display, reads the original slider level, sets `AXValue` to 30%, then 70%, then the original level. Every target must settle within ten seconds and still pass after its photo.
- **Brightness via simulated drag.** The runner reads the slider's AX bounds and thumb value and uses acknowledged pointer reports from `piano-input` to hold, move and release the left button. It uses Quartz cursor readings to correct for relative pointer acceleration. This path repeats the same targets and readbacks.

Both brightness grades require the AX slider and CoreBrightness's normalized `DisplayServicesGetBrightness` level to land within five percentage points. The `PianoBacklight` registry provides `BrightnessMilliNits` and the code and lit flags for both ICs. The chips must agree and be lit, and applied millinits must be within 5% of CoreBrightness's `DisplayNitsKey`. The hardware code is a physical control value, so the comparison uses nits. The C920 shot of the same center crop must rise by at least 3 YAVG units from 30% to 70% and change in the expected direction on return. If the original level lies within five points of 70%, the return shot is compared with the original shot.

## Accessibility

The fragment verifies the SHA-256 of both staged files and their root-owned installed copies. The remote session checks the boot UUID, console UID, Finder, GUI bootstrap and unlocked state before probing `AXIsProcessTrusted` and running GUI actions via `launchctl asuser` and `sudo -u`. If the probe needs a grant, the session inserts the SSH wrapper's Accessibility row only when the policy is absent, restarts the console user's `tccd`, and probes again. Cleanup matches the inserted row's ID, timestamp, requirement and grant attributes before deleting it and restarting `tccd`. The exit handler attempts both remote and staging cleanup and checks each receipt, including after setup or phase failures.

## Offline verification

```sh
PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tooling/native/piano-gui-checks/tests -v
shellcheck -s bash tooling/native/piano-gui-checks/{build.sh,session.sh,gui-checks.spec}
PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tooling/native/tests -v
PYTHONDONTWRITEBYTECODE=1 python3 tooling/native/test_piano_input.py -v
```

The panel and luminance fixtures contain scalar output from earlier brightness checks. The DHCP packet and GUI receipts use offline fixture data. The native DHCP parser test compiles the probe on arm64 macOS and runs against a file. The AX selectors, installed TCC attribution and simulated drag still require a run against the installed tablet.

## W-403 batch (v1.3.0)

`verify_w403_batch.py` runs the ten feature rows of the batch (P1, P2, P4, P5, U1 to U6) and four regression rows (system, crashes, GPU, modes put back) once, in under 120 seconds.

```sh
python3 tooling/native/piano-gui-checks/verify_w403_batch.py --mock                      # a simulated tablet, no device
python3 tooling/native/piano-gui-checks/verify_w403_batch.py --mock --fault wifi-stall    # one of its faults
PIPE_SECRET=FILE python3 tooling/native/piano-gui-checks/verify_w403_batch.py --pad pad1 --out out/w403-pad1
```

A live run takes `/tmp/padN.lock` with atomic `mkdir` and releases it on completion, error or Ctrl-C. A busy lock stops the run immediately. If the batch already holds the directory, pass `--assume-locked`. The caller remains responsible for release. Pass `--lock-owner TEXT` to also check the owner file (this option alone implies reuse). `PIPE_SECRET` names the file with the sudo password and `PIPE_PSSH` the ssh helper, as in `tooling/pipeline/pad.sh`.

- **PASS** is measured and right, **FAIL** is measured and wrong or a feature that is not there, **VOID** is not measured. The exit status is 0 for all PASS, 1 with a FAIL, 3 with a VOID and no FAIL, 2 when the run did not start.
- `CONTRACT` at the top of the script lists every path, service, preference and sysctl name the rows read. The runner checks nearby installation directories for moved tools. Missing probes and incomplete counters give `VOID`. A measured fault still gives `FAIL` if another check is unavailable.
- U5 reads what each angle does to the two volume keys from the line PianoInput logs at a change of angle (`KEYS_SWAPPED_AT`), because the sysctl gives only the angle.
- The run changes the keyboard mode, `machdep.piano_touch_mode` and `machdep.piano_input_rotation`, opens Preview, Photos and QuickTime Player, and copies four small video fixtures to the tablet. Each script puts its mode back when it ends, also at its own time limit after a lost connection. Row R4 compares the modes with those before the run. Only apps opened here are closed, by PID.
- `restore_authdb.sh` is only called when the installed copy has a `--check` option, and the login rights are compared before and after.
- Look and touch are outside this run: how the glass controls look, the unlock pages, the selection handles and the gestures need a picture or fingers.

With `--out DIR`, the runner saves `result.json` and `result.md`. Only graded measurements, timings and runner-generated messages are reported. Raw sections, filenames and device diagnostics stay in memory.

`w403_mock_pad.py` runs the same scripts and graders against stand-in tools. A pass there checks the runner, not the tablet.

```sh
python3 tooling/native/piano-gui-checks/tests/test_verify_w403_batch.py
```

## Every control of Piano Monitor

`verify_monitor_controls.py` operates each control of the app, reads back what it must change, and brings the state before back through the same controls. The table `CONTROLS` has one entry a control: its accessibility identifier, the place it is shown in, the action, and the system value, window or other control that must follow.

```sh
python3 tooling/native/piano-gui-checks/verify_monitor_controls.py --list     # the table, no device
bash tooling/native/piano-gui-checks/build.sh out/piano-gui-checks/gui
PIPE_SECRET=FILE python3 tooling/native/piano-gui-checks/verify_monitor_controls.py --pad pad1 --out out/w440-pad1
PIPE_SECRET=FILE python3 tooling/native/piano-gui-checks/verify_monitor_controls.py --pad pad1 --only panel.update --only tile.torch
```

- **PASS**: the action changed what it must, and the state before is back. **FAIL**: the control is missing, does nothing, does something else, or could not be taken back. **VOID**: not measured, for example because the control is greyed out. **SKIP**: not operated, with the reason. The exit status is 0, 1 with a FAIL, 3 with a VOID and no FAIL, 2 when the run did not start.
- The transport, `PIPE_SECRET`, `PIPE_PSSH`, `/tmp/padN.lock`, `--assume-locked` and `--lock-owner` are those of the W-403 batch. The SSH account must be the user at the unlocked screen. `session.sh` gives the SSH wrapper Accessibility for the run and takes it away again.
- What a row changed and could not bring back is put back at the end: through the app's controls, or, for a choice of the app that they do not bring back, in its preferences while it is closed. An app that a row opened is closed. The last row, `END`, names what was put back and what is still not as before.
- A row of the flashlight that finds it off says the driver's last reason, for example the battery's temperature.
- Buttons are pressed through Accessibility, so none is found by its place on the screen. A press does not show that a finger or the pointer reaches the button. The pattern and the two animations of the welcome guide are drawn with pointer events.
- Dialogs that restart the tablet are opened and cancelled. No report is sent. The app is ended and opened again at the end.
- `--set-lock` stores a PIN and a pattern in piano-unlockd with the password in `PIPE_SECRET`, switches the touch lock off and on, and removes both. It does nothing on a tablet that has a PIN or a pattern already. Without the option these rows are SKIP.

`tests/test_monitor_controls.py` reads the controls from the app's sources and fails when one has no identifier or no entry here, or when an entry's control is gone. It also runs the table against a simulated app.
