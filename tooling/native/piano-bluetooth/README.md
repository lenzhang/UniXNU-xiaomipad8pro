# Piano Bluetooth host tools

The level-5 controller provides the POSIX H4 service for the installed BlueTool
and bluetoothd jobs. The project stages no Bluetooth runtime, mount, probe or
launchd job.

The kernel and the desktop change together. The driver answers the installed
daemon, and the patched one it replaces is only right with the driver before
it. `tests/test-stock-manifest.py`, which the native build runs, fails on a
tree that still stages the old runtime. Compare complete cold-boot pairs: a
boot that mounted the old runtime keeps its views until the next restart.

The native build's existing entry point, `tests/test-start-runtime.py`, runs
inert startup-manifest and H4 fixtures. It never opens the serial device or
launches a service. A host pass leaves HID retention, discovery, stereo and
actual microphone and call quality for the separate BT3 comparison.

The capture decoder, probe source and LE peer sources are separate diagnostics.
