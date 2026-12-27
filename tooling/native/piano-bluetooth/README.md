# Piano Bluetooth host tools

The level-5 controller provides the POSIX H4 service for the installed BlueTool
and bluetoothd jobs. The project stages no Bluetooth runtime, mount or launchd
job, only the command `piano-bt-probe`.

`piano-bt-probe` (`probe.m`, `build.sh`, userland unit `piano-bt-probe`) looks
after your own devices from a shell: `--status`, `--power 0|1`, `--scan`,
`--paired`, `--pair`, `--connect`, `--unpair`, `--le-connect`, `--tone`. Its
other modes serve the test peers. It names a device by the last two octets of
its address at most. See `docs/drivers/bluetooth.md` 8.9 and 8.10. Its CDHash
has to be in the boot's trust cache, which staging takes care of.

`tests/test-probe-commands.py` runs every command of the real `probe.m` against
simulated Bluetooth, audio and input devices, never those of the Mac it runs on.

The kernel and the desktop change together. The driver answers the installed
daemon, and the patched one it replaces is only right with the driver before
it. `tests/test-stock-manifest.py`, which the native build runs, fails on a
tree that still stages the old runtime. Compare complete cold-boot pairs: a
boot that mounted the old runtime keeps its views until the next restart.

The native build's existing entry point, `tests/test-start-runtime.py`, runs
inert startup-manifest and H4 fixtures. It never opens the serial device or
launches a service. A host pass leaves HID retention, discovery, stereo and
actual microphone and call quality for the separate BT3 comparison.

The capture decoder and LE peer sources are separate diagnostics.
