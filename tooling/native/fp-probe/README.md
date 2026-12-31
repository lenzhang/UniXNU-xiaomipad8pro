# fp-probe: which fingerprint reader answers in the power key?

The first experiment of W-448. It asks the stock trusted app `fpapp` for the reader's chip id from Maintenance Linux
(`fastboot boot installer.img`), so no kext is needed for the answer. `probe.sh` pushes, runs and pulls the log; what each answer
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
