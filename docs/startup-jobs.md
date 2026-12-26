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
Management. The three plists of this layout are in the App-cryptex view instead, which launchd reads itself:

    /private/var/ngpu/app-library/LaunchDaemons/com.unixnu.piano-system.plist
    /private/var/ngpu/app-library/LaunchDaemons/com.unixnu.pianousb-shell.plist
    /private/var/ngpu/app-library/LaunchAgents/com.unixnu.piano-session.plist

The kernel (k27 patch 0074, `sheng-gpu-addon=1`) mounts that directory read-only over `/System/Cryptexes/App/System/Library` before it
starts launchd. The Metal plugin comes through the same view. A boot without the view has no Metal plugin and none of these jobs; the
installer therefore refuses to move a tablet whose running kernel does not have the view. A new or changed plist is seen at the next
boot. The place is `startup_job_root` in `configs/userland.toml`; the stager's
`VIEW_JOB_DIRS` and the installer's `VIEW` name the same one, and a host test compares them. `stage.py` refuses any kit that has a
`/Library/Launch*/com.unixnu.piano*.plist` beside the helpers.

Measured on pad2 on 2026-12-25 with 34 plists in this view: no record in `sfltool dumpbtm`, no banner from them. The seven banners of
that night came from seven other plists the installer of that layout put into `/Library/LaunchAgents` for a few seconds. This
installer writes nothing of ours there, not even for a moment, except in a rollback to a kit whose own jobs live there.

Piano Monitor's menu bar app keeps its own "open at login" switch: a visible app the user controls. Its bundle has
no launchd agent: the two that earlier kits sealed in it (the keyboard watcher, the Wallet policy) are a task and a step of a task now,
so an old registration has nothing to load.

## PianoHelper

- It starts, reaps, restarts and stops children, and does no work of its own. A task that hangs or crashes affects nothing else. If
  the helper dies, launchd ends its process group and starts it again after 5 s (`KeepAlive`); a restarted helper starts the
  long-running tasks again. A run-once task counts as done when it ended by itself, in success or not: one that was cut off with the
  helper (or stopped by it) runs again, a finished one does not.
- Policy per row: start at load, once per boot, always restart, restart after a failure, or run while a directory has entries;
  seconds between two starts (default 10); seconds from SIGTERM to SIGKILL (default 15); environment; output files.
- `SIGUSR1` (sent by `install.sh`) restarts exactly the tasks whose program changed. A new PianoHelper or plist waits for the next boot.
- `PianoHelper tasks UID` prints one line per task: `SCOPE LABEL on|off|absent|earlier-definition`.

What a task used from launchd, and what does it now:

| launchd key | Task | Now |
| --- | --- | --- |
| `MachServices` | power-settings | declared on the system job's plist, since launchd gives a declared service only to that process. The helper passes each request and the sender's uid to the task (`relay.h`), on a queue of its own |
| `QueueDirectories` | first-login | the helper watches the directory (kqueue) and runs the task while it has entries |
| `LaunchOnlyOnce` | eight run-once tasks, the three boot steps | a mark per boot session and task in `/private/var/run`, written when the task ended |
| on-demand start | wifi-join | the last step of airportd-kick, its only caller |
| `LimitLoadToSessionType=LoginWindow` | rotation, keyboard | the session job's plist lists `Aqua` and `LoginWindow`; uid 0 means login window |
| `ProcessType=Background` | lw-quiet | `taskpolicy -b` in the row |
| `ProcessType=Adaptive` | keyboard watcher | dropped: without an XPC transaction it equals the default |

## Tasks

`S` system, `D` desktop session, `L` login window. "once" = once per boot; "always" / "failure" = restarted after any exit / a failure,
with the seconds between two starts. Labels have the prefix `com.unixnu.piano-`.

| Task | Runs | What it does |
| --- | --- | --- |
| airplay-420 | S once | decoder preferences AirPlay receiving needs |
| airportd-kick | S load, failure 30 | waits for the Wi-Fi driver, wakes airportd, then the saved-network join (`piano-wifi-join`); after a cut only the join is made up for |
| battery-saver | S always 10 | low-power settings by power source |
| bluetooth-path1 | S load | starts the Bluetooth runtime (kits that have it) |
| boot-settime | S once | clock and time zone when the RTC has no date (`/private/var/settime.sh`, of the seed) |
| boot-install | S once | `install.sh --boot`: completes an install that was cut |
| boot-desk-dev | S once | the USB network address and development desk setup (`/private/var/piano/desk-dev.sh auto`) |
| boot-quiet | S load | launchd overrides of services this tablet has no hardware for |
| brightness-sync | S failure 10 | brightness slider to panel, and after wake |
| data-concurrent | S load | concurrent I/O on the Data volume |
| desktop-ux | S once | the desktop services this tablet uses |
| first-login | S while its queue has entries, 15 | per account: Piano Monitor's login item, the Wallet daemon policy |
| iconcache-sync | S once | empties the icon cache after a Metal driver change |
| keepawake | S failure 10 | the maintenance keep-awake switch |
| keyboard-type | S once | ANSI keyboard type, so no setup window |
| lw-quiet | S always, stop limit 5 | stops audiomxd's spin at the login window |
| pmset-defaults | S once | sleep defaults |
| policy-agent | S always 10 | background resource policy |
| power-settings | S always 10 | the service behind Piano Tablet Settings |
| spotlight-index | S once | the indexing preference |
| spotlight-scope | S failure 60 | Spotlight exclusions of a new store |
| still-wallpaper | S once | still lock and idle picture per account |
| swap-vm | S once | the swap volume |
| usbnet-address | S failure 30 | the USB network's fixed address |
| wifi-controls | S failure 10 | hands Wi-Fi to the system after the desktop is up |
| wifi-supplicant | S failure 10 | the Wi-Fi association helper |
| osk-watch-loginwindow | L failure 10 | the on-screen keyboard at the login window |
| rotated-loginwindow | L failure 10 | rotation at the login window |
| camera-default | D load | front camera as default |
| osk-watch | D failure 10 | the on-screen keyboard of the desktop ([on-screen-keyboard.md](on-screen-keyboard.md)) |
| rotated | D failure 10 | rotation in the desktop |
| slim-session | D load | tells policy-agent that a session began |

Deleted, not moved (2026-12-26):

- **login-front**: brought the Finder to the front once after login; a cosmetic step no feature needs.
- **aerial-idle-still first-login**: per-account still idle picture; `still-wallpaper` writes the same defaults for each account at boot.
- **coreimage-restore** (and `piano-coreimage-compat`): removed an old Core Image preference; the policy that set it was retired on
  2026-12-19 ([camera.md](drivers/camera.md)).
- **passd-policy agent**: a step of `first-login` now; the root part always ran from the installer.
- **osk-first-boot**: put the system keyboard into the login window's feature store, which macOS 27.3 refuses; `osk-watch-loginwindow`
  turns that keyboard on there.
- **wifi-join job**: see airportd-kick. **org.droidvm.run.0**, the seed's boot job: its three useful steps are the `boot-` rows, its
  other two repeated still-wallpaper and keyboard-type.

`com.unixnu.pianosnap` (`~/Library/LaunchAgents`, a test tool of the lab tablets) is no part of a kit.

## Switching a task off

Put its full label on a line of `/Library/Preferences/com.unixnu.piano.startup-disabled` (root). The helper reads the file when it
starts: at the next boot, or for the desktop tasks at the next login. Remove the line to turn the task on.
`/Library/Preferences/com.unixnu.piano.startup-migrated` holds what was already off when a tablet moved to this layout
(`system`, `gui/UID` or `gui/0`, the label, `disabled`, `default-off`, `pending` or `unregistered`); its lines count the same way.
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
