# fp-probe: the fingerprint reader in the power key, outside Android

Two experiments of W-448, both from Maintenance Linux (`fastboot boot installer.img`), without a kext: `probe.sh` asks which reader
answers; `gfpia.sh` starts the reader's own trusted app.

# probe.sh: which reader answers?

It asks the stock trusted app `fpapp` for the reader's chip id. `probe.sh` pushes, runs and pulls the log; what each answer
means is at its top.

**It ran on tablet 1 on 2026-12-31 (Linux 7.4.0-rc2-piano113): chip id 0x05050201, status 1, everything put back.** That is the Goodix
gf3656 of stock's table. The program said "not the expected reader" then because the expected value here was wrong (0x05020231: one
instruction of mfp-daemon's table was misread); it is corrected. L9 was off before (0 mV), gpio73 an input with pull-down.

It is here and not beside `piano-keyboard-auth` because that daemon's source is in the Linux port's repository and is shipped by it. This is
a one-time experiment of this repository, pushed into RAM by this repository's `maint-shell.py`, and no image contains it. It links the
port's Mink libraries when it is built.

| File | |
|---|---|
| `probe.sh` | on the Mac: push, run, pull |
| `on_tablet.py` | takes `fpapp` out of this tablet's own modem partition with stage-firmware's code (read-only mount; the slot that code picks), checks that it is the build the command was read from, runs `fp-probe` for at most 45 s |
| `fp-probe.c` | load, supply, reset, one command, everything back; a time limit on every secure call, and the name of one that does not come back |
| `board.h` | what both programs do to the board: modules, pins, time limits |
| `fp_message.h` | the 56 bytes, with the addresses in `fpapp` that read them |
| `l9/piano_fp_l9.c` | the supply: on while the module is loaded |
| `build.sh`, `check-abi.sh`, `tests/` | build in an Ubuntu 24.04 arm64 machine, host tests |

## The supply

Stock powers the reader from `pm_humu_l9` (RPMh resource `ldob9`) at 3.3 V. The installer's device tree has no node for it, the kernel has no
user-space regulator consumer, and debugfs only shows regulators the kernel knows. Whether L9 is on already is not known; the module reads it
first and prints it. The least that works is a module that sends stock's three RPMh votes and takes them back when it is unloaded: no
device-tree overlay, no `/dev/mem`. If L9 is on at 3300 mV in high-power mode, it writes nothing. Reset is gpio73 through the GPIO character device.

The order is stock's (`mfp-daemon`, `mi_fp.ko`): load `fpapp`, supply on, 1 ms, reset low 10 ms, high 10 ms, command, reset low, supply off, unload.

## What it does not do

No `gfpia`, keymaster, listener or RPMB command, and no write to a partition. The chip id is the model's number, the same in every tablet.
Nothing else of the answer is printed.

# gfpia.sh: does the reader's own app run?

`gfpia` (Goodix, modem_a) is the app stock uses for this reader. `gfpia.sh` loads it, gives it what Android's side gives it, and sends
the start sequence of the vendor's HAL up to the factory test's "is the sensor valid"; `--finger` then takes one image and prints its
quality and valid area, nothing else; `--enrol` stops at the token (below). What each answer means is at the top of `gfpia.sh`.
**It has not run on a tablet yet.** What the host tests cannot show: the memory helper, the listeners and gfpia inside the real QTEE.

| File | |
|---|---|
| `gfpia.sh` | on the Mac: push, run with the output as it comes, pull the log |
| `gfpia_on_tablet.py` | `gfpia` and the two models of `libgf_hal.so` out of this tablet's own modem and odm partitions (read-only mounts, both builds checked), the cover keyboard's daemon out of the way, everything back |
| `fp-gfpia.c` | the run: supply, pins, messages, time limits, what is printed |
| `gf_message.h` | the messages, read out of gfpia, `libgf_ca.so` and `libgf_hal.so` |
| `listeners.h` | files (only gfpia's known names, only in `/run/fp-store` in RAM) and the RPMB (reads pass, writes are counted and refused) |
| `mem/piano_fp_mem.c` | shared memory above 4 MB and below 4 GB for this one process, while loaded |
| `tests/run_gfpia.py` | the stock app's own handler takes our messages in an emulator |
| `tests/flow_gfpia.c` | the whole run against fakes, each step failing or hanging |

**The cover keyboard.** QTEE has one RPMB listener, and `piano-keyboard-auth` holds it in the installer environment. Its loop is stopped and
the daemon ended for the run, then the loop goes on and starts it again. A cover that is attached meanwhile works after that.

**The power key.** The reader is the key, and the installer's screen takes the key as a click. With `--finger` its input device is
grabbed, so nothing reaches the screen; if that fails, the run does not start. The finger only rests on the key, it does not press.

**Enrolment.** For this chip gfpia's configuration switches its token check on. The HAL first gets a key from keymaster (command 0x205)
that gfpia unwraps; without it enrolment ends with 1002. The enrolment command 0x3ef carries a 69-byte `hw_auth_token`, of which gfpia
checks the version (1055), the challenge it gave out itself (1056) and an HMAC-SHA256 with that key (1057). Only the secure world's
gatekeeper signs such a token, after it has checked the lock screen's PIN. The program contacts no keymaster and makes no token.

**Not provided.** The time listener and any file name gfpia is not known to use: a request for one is printed by name (long numbers in it
masked) and answered "does not exist".
