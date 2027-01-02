# The tablet updates itself

The Mac builds; the tablet fetches the build over the home network and installs all of it, kernel side and userland, without a cable:
macOS asks for it, the maintenance Linux writes it, macOS puts the matching programs in place. Nothing goes to the internet.

## Using it

On the Mac, after a build:

```sh
tooling/pipeline/publish --kit KIT --pad pad1     # or: publish, for the newest out/ready build
tooling/pipeline/serve                            # leave it running; Ctrl-C ends it
```

On the tablet: Piano Monitor > "Restart and Update", or

```sh
piano-update check                       # is there a newer version?
sudo piano-update install                # restart, install, restart
sudo piano-update install --from FILE    # the same from a package file, or from an address typed here
sudo piano-update previous               # go back to the version before
piano-update status                      # what runs, how the last update ended
sudo piano-update island on              # macOS's Dynamic Island from the next restart on (island.md); off, or no word: how it is
```

A package file (`publish --tar piano-update-NAME.tar`) also works from a USB stick: start the maintenance system in the start
menu (选项 > 安装与修复, Options > Install or Repair) and choose "Install the newest version". The stick is used before the network. With `--from`, macOS does the
download, so this is also the way around Wi-Fi trouble in the maintenance system.

## What happens

1. `piano-update install` reads the server's manifest, leaves `request.json` on the volume Shared, sets the one-shot start
   ([boot-flag.md](boot-flag.md), request 11) and restarts.
2. The maintenance Linux joins the Wi-Fi, fetches the manifest, checks its signature with the key built into it, and fetches only the
   pieces the tablet does not have. Every file is written, synced and read back from the medium.
3. The new version gets its own folder on the EFI volume. The running one is not touched before the new folder is whole. Then boot_a
   (only when it changed), the firmware files, and last `unixnu.toml`, by one rename: the new version starts, and the version that ran
   becomes the entry `macos-rollback`.
4. macOS starts on the new kernel. `piano-update boot` checks the signature again (Shared is writable by every user), installs the
   userland and restarts once more. The next start is the finished update. A new graphics driver is not seen before that start: until
   then everything keeps the whole old one ([startup-jobs.md](startup-jobs.md#the-graphics-driver-in-the-same-view-w-563)).

Written: the EFI volume, `boot_a`, the folder `piano-update` on Shared. Nothing else is opened for writing; the owner's data volume is
not mounted by Linux.

## When the new version does not work

The version's boot line has `piano-boot-guard-exec=WindowServer piano-bootguard-clear-s=0`: only the desktop (login window or session)
ends the guard's watch ([boot-guard.md](boot-guard.md)). If it does not come, the guard restarts the tablet and the firmware starts
`macos-rollback` by itself. There `piano-update boot` puts the previous userland back and restarts through the maintenance system,
which makes that version the default again.

- **Back to the version before.** macOS keeps its programs in `/private/var/piano/userland.prev` and takes them from there, whether the
  way back is an update, `piano-update previous` or the guard. It waits for the install lock, which the boot job holds at each start
  (up to 1.3.8 it did not wait, and the tablet kept the kernel and the programs of two versions, W-586; there `sudo piano-update boot`
  in a running desktop completes it). If that copy is damaged, the archive on the boot partition is taken, when there is one.
- **When the programs cannot be installed**, `piano-update status` says why, `/private/var/db/piano-userland/live.log` has all of it, and
  the next start tries again. Their archive stays in `EFI/UniXNU/Update/<version>` until then. `stage-system` removes the folders
  there that belong neither to the running version, nor to the one it stages, nor to the one `state.json` still has to install.
- A **kernel panic** in the first 180 s stops in fastboot instead of restarting; "Start" there goes on.
- **boot_a** exists once. If the power goes while it is being written, the tablet needs fastboot and the Mac. That is why an update
  wants 30 % battery or the charger. At every other moment a power cut leaves a version that starts.
- `piano-version=` in the boot line is a label. `piano-update` reads it from `kern.bootargs`, and so does Piano Monitor, which
  says so when the running kernel and the installed components are of different releases.

## First installation, once per tablet

From the Mac, with the tablet connected as for any install:

1. `tooling/pipeline/publish --new-key` makes the signing key in the main checkout's `private/update/` (never in git). Once for all
   tablets. Keep a copy: without it every tablet needs this section again.
2. `tooling/update/build-maint.py --base <maintenance initramfs> --key private/update/signing-key.pub --cache DIR OUT`.
3. Start that system from RAM first and see that the USB shell, the screen and Wi-Fi work: it has another kernel than the one before.
4. Build the kit from a tree with request 11 (selector, firmware patch 0014, PianoDwc3) and `build-k273-esp.py --maint-from OUT`, and
   install its boot_a, EFI volume and userland as usual.
5. `serve` on the Mac prints `sudo piano-update setup UNIT URL`: run it on the tablet. It asks for the Wi-Fi's name and password and
   prints the update key's fingerprint, which must be the one `serve` shows.

`updater.py install --dry-run` in the maintenance system's shell prints every step and writes no version.

## What to know

- macOS has no Python (`/usr/bin/python3` only offers to install the Command Line Tools), so `piano-update` brings its own in
  `/usr/local/libexec/piano-update/python` and uses no other: CPython as python-build-standalone publishes it, pinned by SHA-256 in
  `tooling/update/python/python.lock.toml`, with only the modules our scripts need (22 MB, 9 MB in the archive). Its programs are in the
  kit's trust cache like all others. HTTPS is checked against macOS's own `/etc/ssl/cert.pem`. A script that needs one more module:
  `tests/test_python_kit.py` says which.
- After an update everything staged in `EFI/UniXNU/Cache` on the hidden ESP goes, except `uefi/`: the UEFI modules under their
  SHA-256 (175 files, 7.5 MB), nearly the same from version to version. Both the maintenance Linux and macOS leave them; the next
  `stage-system` checks each one, downloads only what is missing and drops what the new recipe does not name.
- The Wi-Fi password lies readable in `/Volumes/Shared/piano-update/config.json`: the maintenance system must read it, and Shared keeps
  no owners.
- `serve` answers private addresses only, below a random path. The connection is not encrypted; the signature decides what is installed.
- The server's name may be the Mac's `.local` name: macOS resolves it at each update and hands Linux the address.
- After a self-update the EFI volume is not the one the Mac's records name: take a new backup (`maint-session.py`, `--new-backup`)
  before the next install from the Mac.
- With `--no-restart` the boot-target page shows the pending start as unavailable until the restart.

The package format: [MANIFEST.md](../tooling/pipeline/MANIFEST.md). Tests: `tooling/update/tests/run.sh` (a power cut at every write, on
a file with pad1's partition table), and by hand `rehearse.py` (the real maintenance system in QEMU).
