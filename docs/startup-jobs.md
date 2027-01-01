# Piano startup: one system service, one session helper

Everything Piano starts by itself runs under two launchd jobs:

| Job | Domain | Program |
| --- | --- | --- |
| `com.unixnu.piano-system` | system (root), from launchd's early system scan | `/usr/local/libexec/PianoHelper system` |
| `com.unixnu.piano-session` | each desktop session (Aqua, as the user) and the login window (LoginWindow, uid 0) | `/usr/local/libexec/PianoHelper session` |

A third job, `com.unixnu.pianousb-shell`, is the USB recovery shell. It depends on neither helper, on purpose.

The tasks are one table, `tooling/userland/startup-jobs/tasks.h`. A row is one child process. **To add a task, add one row there and
its program to `configs/userland.toml`.** No plist, no installer change.

**Why not one process.** The boot tasks need root and start before anybody logs in, so they belong to launchd's system domain. The
desktop tasks (rotation, on-screen keyboard, camera default) talk to WindowServer, the user's preferences and the user's launchd
session, which macOS gives only to a process of that login session, running as that user; and the keyboard and the rotation of the
login window need the LoginWindow session, which ends at login. A root daemon cannot join those sessions by itself. So the smallest
number is two jobs, and the session job's plist covers both session kinds.

## Where the plists are, and why nothing is announced

macOS announces ("App background activity") and lists in Login Items every plist that appears in `/Library/LaunchDaemons`,
`/Library/LaunchAgents` or `~/Library/LaunchAgents`: launchd hands those directories to smd, which records them in Background Task
Management. The three plists of this layout, and the boot guard's `boot-switch clear-attempts` job, are in the App-cryptex view instead, which launchd reads itself:

    /private/var/ngpu/app-library/LaunchDaemons/com.unixnu.piano-system.plist
    /private/var/ngpu/app-library/LaunchDaemons/com.unixnu.pianousb-shell.plist
    /private/var/ngpu/app-library/LaunchAgents/com.unixnu.piano-session.plist
    /private/var/ngpu/app-library/LaunchAgents/org.unixnu.piano.boot-healthy.plist

The kernel (k27 patch 0074, `sheng-gpu-addon=1`) mounts that directory read-only over `/System/Cryptexes/App/System/Library` before it
starts launchd. The Metal plugin is in the same folder; programs see it in the OS cryptex ([below](#the-graphics-drivers-place-the-os-cryptex-w-581)). A boot without the view has no Metal plugin and none of these jobs; the
installer therefore refuses to move a tablet whose running kernel does not have the view. A new or changed plist is seen at the next
boot. The place is `startup_job_root` in `configs/userland.toml`; the stager's
`VIEW_JOB_DIRS` and the installer's `VIEW` name the same one, and a host test compares them. `stage.py` refuses any kit that has a
`/Library/Launch*/com.unixnu.piano*.plist` beside the helpers.

### The graphics driver in the same view (W-563)

WindowServer and every app load the Metal plugin from this view and from the one over `/System/Library/Extensions`
(`/private/var/ngpu/addons`). Files replaced there one by one under a running desktop showed half of a driver: an app started in
between loaded a main file and a compiler of two versions, and a cut left that mixture for the next start. So `install.sh` never
writes into the folder the view shows when a driver file changes:

1. Before anything else of the kit, `/private/var/ngpu` is cloned (APFS, no data copied) to `/private/var/ngpu.next`; the driver's
   files are written and compared with the manifest there; the volume is flushed.
2. One `renamex_np(RENAME_SWAP)` exchanges the two folders. A power cut leaves the whole old or the whole new driver in the place the
   next start uses, never a part of each.
3. The mount holds the folder it was made from, not its path, so the running system keeps the whole old driver, now called
   `/private/var/ngpu.shown`. The next start mounts the new one; its `install.sh --boot` removes the old one.

A file that fails its check stops the exchange: everything stays as it was. Without a driver change nothing is cloned. An update
restarts by itself after the exchange. Where the exchange was completed by `--boot` under a desktop already running (the update was cut
before it), `piano-update boot` restarts once more, at most once per kit. A plain `install.sh --live` says that the driver starts with
the next restart. `install-pack.sh` (a DirectMetal pack) works the same way. A bundle in `/Library/GPUBundles`, which has no view, is
still replaced in place.

Other files `install.sh` may change under running programs (read in the code, not tried on a tablet). None needs the same:

- Single programs and scripts in `/usr/local`: harmless. Each is replaced by one rename; a running process keeps its old file.
- Tasks of PianoHelper: harmless. Exactly the tasks whose program changed are restarted.
- PianoHelper and the view's plists: harmless. Both wait for the next start.
- `PianoMonitor.app`, `PianoTouchKeyboard.app`: harmless. The running app keeps its program; a text or picture may be the new one until it
  is opened again.
- `PianoCamera.app` with its extension: harmless. macOS runs its own copy of the extension until `piano-camera-activate` hands over the new.
- `PianoUnlock.bundle`: harmless. A login window that opens between two of its files may refuse it; `piano-unlockd` then gives Apple's
  login back. Its seal is checked at the end of every run.
- Neural engine and DSP libraries (`piano-ane-helper`, `piano-fastrpc-tools`): harmless. Opened by the helper, which is restarted when its
  own program changed; a helper that opens the DSP library between the two replacements gets the new one early, until its restart.
- Bluetooth, display scale and disk arbitration settings: harmless. Read at a start.
- `piano-update`: harmless. Its parts are replaced one by one; the boot step waits for the installer. An update started by hand in those
  seconds may stop with an error before it changes anything, and can be started again.
- `piano-iconcache-sync`: harmless. It does nothing in a start in which a driver file was written, so it records the new driver only
  when the desktop has it.

Host test: `tooling/userland/tests/test-driver-exchange.py` (`INSTALLER=FILE` runs it on another `install.sh`). Tablet row:
`tooling/regress/gpu-driver-whole.sh`.

### The graphics driver's place: the OS cryptex (W-581)

Some apps guard themselves against foreign code: at every image that loads they compare its path with a list of Apple's places and end
themselves with SIGKILL, without a message or a crash report, when it is in none of them. Read in the installer of the Doubao input
method (v1.2.2.3): `/usr/lib/`, `/System/Library/`, `/System/iOSSupport/System/Library/`, the same two below
`/System/Volumes/Preboot/Cryptexes/OS/`, `/var/run/com.apple.security.cryptexd/`, and its own bundle. Up to v1.3.7 the driver's real
path was in `/System/Volumes/Preboot/Cryptexes/App`, where a Mac has Safari's files only, and dyld reports the real path whatever link
was opened. The App cryptex was chosen for the browsers' sandboxes, which map code only from a cryptex. They take the OS cryptex as
well (read in 27.3.1, 26C91):

| Profile | App cryptex | OS cryptex |
| --- | --- | --- |
| `dyld-support.sb`, read and map, every program in a sandbox that imports it | line 27, `.../Cryptexes/App/System` | line 29, `.../Cryptexes/OS` |
| WebKit's `com.apple.WebKit.GPUProcess.sb`, read (Safari) | line 92 | line 93 |
| the same, map code | line 98, `.../App/System/Library/Frameworks` | line 102, `.../OS/System/Library/Frameworks` |
| Chrome 159's common profile, read and map (in its framework; an Electron app's has the same rule) | `.../Cryptexes/App/System` | `.../Cryptexes/OS` |

Patch 0074 therefore shows the driver in `/System/Volumes/Preboot/Cryptexes/OS/System/Library/Frameworks`, and only there. Before
launchd, after the view of the App cryptex, it mounts two more:

1. `/private/var/ngpu/app-library/Frameworks`, the driver's files, over the OS cryptex's `System/Library/Frameworks`.
2. `/private/var/ngpu/app-library/FrameworksInOS` over `Frameworks` in the App cryptex's view, if the first one shows the driver. It
   holds one link, `NativeAdrenoMetal6.bundle`, to the place of the first.

So the links in `/System/Library/Extensions` stay as they are, and every path ends at the same file on the same mount. That matters for
Metal's compiler service: it aborts when the compiler beside the driver and the one in `/System/Library/Extensions` are not one file.
The link is a file of the driver's unit (`stage.py` `gpu_app2_layer`), changes with it in the same exchange, and is the kernel's sign
that the files know the new place. Kernel and files may be a start apart:

| Kernel | Files | The driver's place |
| --- | --- | --- |
| new | new: an update with both in one start, a fresh installation | OS cryptex |
| new | old, from v1.3.7 or a test build: an update whose files come only after this start | App cryptex, as before; OS from the next start |
| old | new: back to the kernel before, or files installed by hand | App cryptex, as before; the folder with the link is not looked at |
| old | old | App cryptex |
| new | damaged or cut: no link, or no `Info.plist` | App cryptex, as before |
| new | any, on an older system disk whose `Cryptexes/OS` is a link to `/` | App cryptex, as before |

No start has programs that take the driver from both places. An `install.sh` that puts in or takes out the link does it in the copy, so the running system keeps
the place it started with. The `install.sh` of a test build between W-563 and W-581 does not know that a view can have a root of its
own: run under the new kernel to go back to that build, it may remove the copy the running system shows. New programs
then have no driver until the restart such an update makes anyway; the next start is whole.

Host test: `tooling/k27/test-gpu-os-view.py` (the patch's lines and the stager's files, each pair). Tablet row:
`tooling/regress/gpu-view-os.sh`.

Measured on pad2 on 2026-12-25 with 34 plists in this view: no record in `sfltool dumpbtm`, no banner from them. The seven banners of
that night came from seven other plists the installer of that layout put into `/Library/LaunchAgents` for a few seconds. This
installer writes nothing of ours there, not even for a moment, except in a rollback to a kit whose own jobs live there.

Piano Monitor's menu bar app keeps its own "open at login" switch: a visible app the user controls. Its bundle has
no launchd agent: the two that earlier kits sealed in it (the keyboard watcher, the Wallet policy) are tasks now,
so an old registration has nothing to load.

## PianoHelper

- It starts, reaps, restarts and stops children, and does no work of its own. A task that hangs or crashes affects nothing else. If
  the helper dies, launchd ends its process group and starts it again after 5 s (`KeepAlive`); a restarted helper starts the
  long-running tasks again. A one-shot receipt requires exit 0 without a stop request. The helper retries failed
  `ONLY_ONCE` tasks until success and starts a missing program when it appears. Boot-only replacements wait for reboot.
- Adaptive tasks space consecutive short attempts by 1, 2, 3 … seconds. Program arrival, new queue entries or login can
  wake waiting work sooner. The first-login worker checks each request's own GUI domain. The default stop timeout is 15 s.
- `SIGUSR1` (sent by `install.sh`) restarts exactly the tasks whose program changed. A new PianoHelper or plist waits for the next boot.
- `PianoHelper tasks UID` prints one line per task: `SCOPE LABEL on|off|absent|earlier-definition`.

What a task used from launchd, and what does it now:

| launchd key | Task | Now |
| --- | --- | --- |
| `MachServices` | power-settings | declared on the system job's plist, since launchd gives a declared service only to that process. The helper passes each request and the sender's uid to the task (`relay.h`), on a queue of its own |
| `QueueDirectories` | first-login | the helper watches the directory (kqueue) and runs the task while it has entries |
| `LaunchOnlyOnce` | nine run-once tasks, the three boot steps | a success mark per boot and task in `/private/var/run`. Aqua marks also use the audit session in per-user temporary storage |
| on-demand start | wifi-join | the last step of airportd-kick, its only caller |
| `LimitLoadToSessionType=LoginWindow` | rotation, keyboard | the session job's plist lists `Aqua` and `LoginWindow`; uid 0 means login window |
| `ProcessType=Background` | lw-quiet | `taskpolicy -b` in the row |
| `ProcessType=Adaptive` | keyboard watcher | dropped: without an XPC transaction it equals the default |

## Tasks

`S` system, `D` desktop session, `L` login window. "once" = once per boot; "always" / "failure" = restarted after any exit / a failure,
with seconds between starts where fixed. Desktop one-shots run once per Aqua session. Labels have the prefix `com.unixnu.piano-`.

| Task | Runs | What it does |
| --- | --- | --- |
| account-agents | S once | iCloud and Find My jobs the old seed switched off, given back before anybody logs in ([README](../tooling/userland/icloud/README.md)) |
| airdrop-defaults | S once | AirDrop's pairing codes off unless the user set them, so devices of one Apple Account see each other |
| airplay-420 | S once | decoder preferences AirPlay receiving needs |
| airportd-kick | S load, failure 30 | waits for the Wi-Fi driver, wakes airportd, then the saved-network join (`piano-wifi-join`), which stays until a network is joined or the owner decides otherwise; after a cut only the join is made up for |
| aned-helper | S failure 60, stop limit 5 | The neural engine's helper: offers an engine once the DSP has passed its proof, else rests ([drivers/ane.md](drivers/ane.md) section 7). |
| battery-saver | S always 10 | low-power settings by power source |
| boot-settime | S once | clock and time zone when the RTC has no date (`/private/var/settime.sh`, of the seed) |
| boot-install | S once | `install.sh --boot`: completes an install that was cut |
| boot-desk-dev | S once | the USB network address and development desk setup (`/private/var/piano/desk-dev.sh auto`) |
| boot-quiet | S load | launchd overrides of services this tablet has no hardware for |
| brightness-sync | S failure adaptive | brightness slider to panel, and after wake |
| computer-name | S once | a tablet with only the product's name gets one of its own |
| data-concurrent | S load | concurrent I/O on the Data volume |
| desktop-ux | S once | the desktop services this tablet uses |
| first-login | S while its queue has entries, adaptive | per account: Piano Monitor's login item |
| iconcache-sync | S once | empties the icon cache after a Metal driver change |
| keepawake | S failure adaptive | the maintenance keep-awake switch |
| keyboard-type | S once | ANSI keyboard type, so no setup window |
| lw-quiet | S failure 10, stop limit 5 | stops audiomxd at the login window while it spins; ends at once with `piano-lw-quiet=0` |
| pmset-defaults | S once | sleep defaults |
| policy-agent | S always 10 | background resource policy |
| unlockd | S always 5 | the opt-in PIN / pattern login: vault, failure count, and the stock login rule back when the plugin is gone, does not load or does not come up. Nothing until someone enrolls |
| power-settings | S always 10 | the service behind Piano Tablet Settings |
| screen-sharing | S once | the preference that keeps Screen Sharing in Standard mode |
| setup-pages | S once | after setup, no account stops at Setup Assistant's pages ([userland.md](userland.md)) |
| securetoken | S once | lets an account that an earlier installer kept out of SecureToken have one, when the kernel makes them |
| spotlight-index | S once | the indexing preference |
| spotlight-scope | S failure adaptive | Spotlight exclusions of a new store |
| still-wallpaper | S once | the still stock picture for every account that never chose a wallpaper |
| swap-vm | S once | the swap volume |
| touchid-boot | S once | puts the Touch ID service in the place of Apple's when the sensor's driver and files are there ([fingerprint-touchid.md](drivers/fingerprint-touchid.md)) |
| update | S once | `piano-update boot`: hands the touch driver the numbers of this tablet's panel ([touch.md](drivers/touch.md) §7) and the storage driver whether HyperOS may charge a tablet that is off ([off-charging.md](drivers/off-charging.md)), tells the boot guard that the desktop came, installs the userland of a self-update and undoes one that did not start ([tablet-update.md](tablet-update.md)) |
| update-notices | S once | no badge, notice or download for a macOS update, which cannot be installed here |
| usbnet-address | S failure 30 | the USB network's fixed address |
| wifi-controls | S failure 10 | hands Wi-Fi to the system after the desktop is up |
| wifi-supplicant | S failure 10 | the Wi-Fi association helper |
| osk-watch-loginwindow | L failure adaptive | decides when the on-screen keyboard is there at the login window |
| touchkeyboard-loginwindow | L always adaptive | `PianoTouchKeyboard` above the login window |
| rotated-loginwindow | L failure adaptive | rotation at the login window |
| camera-default | D load | the front camera for an account that chose none, once ([camera.md](drivers/camera.md)) |
| icloud | D failure 60 | one line on whether what iCloud needs is ready ([README](../tooling/userland/icloud/README.md)) |
| osk-watch | D failure adaptive | decides when the on-screen keyboard is there on the desktop and lock screen ([on-screen-keyboard.md](on-screen-keyboard.md)) |
| touchkeyboard | D always adaptive | `PianoTouchKeyboard` on the desktop and lock screen |
| panel-rate | D failure adaptive | the panel starts at 120 Hz, or at the rate it had, in each combination of displays macOS has no choice for; it touches each once. 144 Hz is 120 Hz while the pen is in use and at a size 144 Hz cannot carry. In Low Power Mode any rate above 60 Hz is 60 Hz, as on MacBooks with ProMotion |
| passd-policy | D load | the Wallet daemon (uid 501): stock where the keystore and nfcd are there, held where one is absent; records what it reads in `passd-policy/status` |
| pen | D failure adaptive | the Focus Pen: no pen scan while it charges, and the cursor on the panel ([README](../tooling/native/piano-pen/README.md)) |
| rotated | D failure adaptive | rotation in the desktop |
| wallpaper-sync | D failure adaptive | the still default where nobody chose a wallpaper; a chosen one, still or Aerial, is also the lock and idle picture ([gpu-userspace.md](drivers/gpu-userspace.md)) |
| slim-session | D load | posts the login event used by boot-quiet, policy-agent and the first-login queue |
| store-apps | D load | LaunchServices records for the apps in `/Applications` that have none there, so the App Store offers Open |
| unlock-session | D failure | with the PIN login enabled, shows it once the lock screen asks for a password |

Deleted, not moved (2026-12-26):

- **login-front**: brought the Finder to the front once after login; a cosmetic step no feature needs.
- **aerial-idle-still first-login** used to replace idle video before hardware decoding. `still-wallpaper` covers desktop and login pictures.
- **coreimage-restore** (and `piano-coreimage-compat`): removed an old Core Image preference; the policy that set it was retired on
  2026-12-19 ([camera.md](drivers/camera.md)).
- **osk-first-boot**: put the system keyboard into the login window's feature store, which macOS 27.3 refuses; `PianoTouchKeyboard`
  stands there now.
- **wifi-join job**: see airportd-kick. **org.droidvm.run.0**, the seed's boot job: its three useful steps are the `boot-` rows, its
  other two repeated still-wallpaper and keyboard-type.

`com.unixnu.pianosnap` (`~/Library/LaunchAgents`, a test tool of the lab tablets) is no part of a kit.

## Switching a task off

Put its full label on a line of `/Library/Preferences/com.unixnu.piano.startup-disabled` (root). The helper reads the file when it
starts: at the next boot, or for the desktop tasks at the next login. Remove the line to turn the task on.
`/Library/Preferences/com.unixnu.piano.startup-migrated` records domain (`system`, `gui/UID` or `gui/0`), label and state.
`disabled` and `pending` keep a task off in that domain. Earlier kits wrote `unregistered` and `default-off` without a user
choice. These records remain for rollback and no longer suppress startup.
`launchctl disable` has no effect on a task.

## Install and rollback

`install.sh` changes files only. No startup job is loaded, stopped, enabled or disabled; what runs keeps running until the reboot,
and the next boot starts the new layout. It moves both earlier layouts: the PianoSupport supervisors in `/Library` (up to Step 3.6.94)
and the one-plist-per-task view of 2026-12-24.

Upgrade: (1) copy the lists of switched-off tasks and add what the earlier layout kept elsewhere (launchd overrides, Login Items
registrations); (2) programs; (3) flush the volume; (4) the three view plists; (5) flush; (6) rename the earlier plists, the two in
Piano Monitor's bundle and the seed's boot job included, to `/private/var/db/piano-userland/startup-previous`. Programs only the running layout needs go at the next boot.

Rollback, with the current installer on the earlier stage (the release's rollback archive does this): (1) programs; (2) flush;
(3) the earlier plists back into `/Library`; (4) the lists as they were, and accounts whose agents were unregistered stay so;
(5) flush; (6) the view plists out. The archive publishes the earlier stage only after all files are in place. macOS announces the
earlier kit's `/Library` jobs again: that is a property of that kit.

A cut at any step leaves a tablet that boots with one owner per task, because PianoHelper leaves a task alone while an earlier
definition of it is on disk. One exception: while only the seed's boot job is left, keyboard-type and still-wallpaper run from it and
from the helper, as they did from the seed and the supervisor on every boot before; both write the same preferences. The recovery shell has a plist at every moment. The next `install.sh --boot` completes the move.

Not cleaned up: launchd's own list `/private/var/db/com.apple.xpc.launchd/disabled.501.plist` keeps the labels the 2026-12-24 layout
disabled. launchd ignores entries without a job, this kit adds none, and no supported command removes one.

`install.sh --check` says whether the installation is healthy: files, the three jobs and where they are loaded from, no leftover
plist. It prints the Login Items records of ours for information and never fails for one, because macOS drops the record of a job that
is gone in its own time. The judge of the records is the regress row; the first boot after the change may still show the seed's.

Checks: `install.sh --check`; `tooling/userland/test-startup-jobs.py` and `test-release-startup.py` (host);
`tooling/userland/rehearse-transition.py --rollback` (two real stages on a scratch root); the regress row
`startup-two-helpers-no-login-items` (tablet).
