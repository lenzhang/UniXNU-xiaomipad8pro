# PACKAGE step — Piano startup job inventory and design

Baseline `ab55630f6`, installed Step 87. The pad2 archived run
`pad2-s36p87-run-20261221-202426` records disk boot and verified stage
`44146fde23bebf95` in `results.tsv` and `verify.out`. Its
`install-check.out` names the staged kit. The kit's `SHA256SUMS`
hash is `44146fde23bebf95547d2d1877d1338b02aa43cffd448b9372e75ab16a5c5c1e`.
The manifest and each job's staged bytes were checked against those sums.

`configs/userland.toml` and `tooling/userland/stage.py` define the
current kit. `tooling/userland/install.sh` installs it through the live
stage or seed boot job. The pinned Bluetooth addon supplies its own row.
`tooling/w49-ultimate-installer/pad_userland.py` deploys and qualifies
these stages. The `w49-ultimate-r5u9*` builders and
`tooling/userland/login-items/prepare.py` describe earlier loose-Aqua and
coexistence layouts. `package/PianoAuto/daemon` supplies the standalone
rotation installer as well as the login-window plist. The
`userland/piano-startup-disk` Info.plist describes an app.

## Step 87 definitions

Labels in the first column have the prefix `com.unixnu.`. Each definition
is named `<full-label>.plist` in the specified directory.

- **D** is `/Library/LaunchDaemons` and **A** is `/Library/LaunchAgents`.
  On the owner's observed Settings page these legacy jobs can appear under
  the executable's file name, including unsigned scripts.
- **M** is `/Applications/PianoMonitor.app/Contents/Library/LaunchAgents`.
  These are Aqua jobs registered through Piano Monitor. The bundle sets
  `AssociatedBundleIdentifiers` and launches `PianoMonitor --run-agent`
  followed by the command shown. The Core Image apply job is off. The
  remaining embedded jobs are eligible for registration under Piano Monitor.
  The Step 87 install capture records the installed definitions and
  installer results. It supplies no enumeration of Settings rows or per-user
  approval state.
- Commands without an absolute directory use the prefix **L**
  (`/usr/local/libexec/`) or **B** (`/usr/local/bin/`) as marked below.
- **Load** means RunAtLoad. **Once** adds LaunchOnlyOnce. **Retry** is
  KeepAlive on unsuccessful exit and **Always** is unconditional
  KeepAlive. Numbers are the throttle in seconds. **LW** is LoginWindow.

| Label suffix | Directory | Program and arguments | Trigger | Purpose and Step 87 disposition |
| --- | --- | --- | --- | --- |
| piano-coreimage-compat | M | B piano-coreimage-compat --apply | Aqua Load, off | Obsolete legacy CIKL policy. `7829a9817` disabled it when the modern CIKL path became usable. Keep the executable for restore. |
| piano-coreimage-restore | M | B piano-coreimage-compat --remove | Aqua Load | Keep for older per-user receipts and environment. An installation-wide capture cannot prove every account has migrated. |
| piano-camera-default | M | B piano-camera-default --apply | Aqua Load | Keep front-camera preference provisioning. Separate from the camera extension and its seal. |
| piano-passd-policy | M | L piano-passd-policy --apply | Aqua Load | Keep Aqua cleanup and its independent bootout during `--remove`, before restoring the Apple policy. |
| piano-boot-quiet | D | L piano-boot-quiet.sh --boot | Load | Keep pre-login policy and installer restore behavior. `userland-check.txt` confirms 31 checks and no drift. |
| pianousb-shell | D | L pianousb-shell /dev/pianousb /bin/zsh | Load + Retry 5 | Independent early maintenance transport for install and recovery. Keep its STDERR path and restart boundary. |
| piano-lw-quiet | D | L piano-lw-quiet | Load + Always, Background, 5 s stop limit | Keep the login-window audiomxd workaround. The source still enables it for the installed beta. The capture does not establish that its cause is fixed. Retain launchd's process classification and independent cleanup. |
| piano-usbnet-address | D | L piano-usbnet-address | Load | Keep setup of the maintenance link address and alias. |
| piano-data-concurrent | D | L piano-data-concurrent | Load, env PIANO_DATA_CONCURRENT_AT_BOOT=1 | Keep post-mount admission and the board runtime environment. |
| piano-policy-agent | D | L piano-policy-agent | Load + Always 10 | Keep desktop resource-policy daemon, including session notification. |
| piano-slim-session | M | /usr/bin/notifyutil -p com.unixnu.piano.slim.session | Aqua Load | Keep notification upon each new Aqua session. |
| piano-battery-saver | D | L piano-battery-saver | Load + Always 10 | Keep existing power-source policy helper unchanged. |
| piano-spotlight-index | D | L piano-spotlight-index | Load + Once | Keep applying the indexing preference to mounted volumes. |
| piano-spotlight-scope | D | L piano-spotlight-scope --first-boot | Load + Retry 60 | Keep provisioning system and Data exclusions on new Data stores. |
| piano-desktop-ux | D | L piano-desktop-ux | Load + Once | Keep enabling and starting the selected Apple desktop daemons/agents. |
| piano-swap-vm | D | L piano-swap-vm | Load + Once | Keep VM volume mount/prefix and installer check/rollback. |
| piano-rotated | M | L piano-rotated | Aqua Load + Retry 10 | Keep orientation handling in Aqua. |
| piano-rotated-loginwindow | A | L piano-rotated | LW Load + Retry 10 | Keep orientation before login. |
| piano-camera-grab | D | B piano-camera-grab --boot | Load, console output | Obsolete automatic probe from level-5 bring-up `a72fe1a39`. The signed CMIO package introduced by `7bca5b053` supplies standard capture and qualification. Step 87 verifies that path through the installed camera runtime and Photo Booth. Keep the diagnostic CLI and its flags. |
| piano-pmset-defaults | D | L piano-pmset-defaults | Load + Once | Keep applying existing sleep defaults. |
| piano-keepawake | D | L piano-keepawake --run | Load + Retry 10 | Keep the user-configured maintenance assertion and existing legacy caffeinate cleanup. |
| piano-power-settings | D | L piano-power-settings --run | Load + Always 10, MachServices | Keep native Mach service ownership at launchd for settings and boot-flag clients. |
| piano-keyboard-type | D | L piano-keyboard-type | Load + Once | Keep provisioning missing ANSI keyboard-type preferences. |
| piano-login-front | M | L piano-login-front | Aqua Load | Keep Finder activation after Aqua login. |
| piano-still-wallpaper | D | L piano-still-wallpaper | Load + Once, same output file | Keep stock still defaults and per-account migration stamps. |
| piano-aerial-idle-still | M | L piano-aerial-idle-still first-login | Aqua Load | Keep stock idle/login still provisioning for new accounts. |
| piano-wifi-controls | D | L piano-wifi-controls | Load + Retry 10 | Keep boot Wi-Fi control handoff after desktop readiness. |
| piano-brightness-sync | D | L piano-brightness-sync --run | Load + Retry 10 | Keep brightness bridge and wake behavior. |
| piano-osk-watch | M | L piano-osk-setup --watch-session | Aqua Load + Retry 10, Adaptive | Keep cover-aware accessibility keyboard with launchd's Adaptive process policy. |
| piano-osk-watch-loginwindow | A | L piano-osk-setup --watch-session | LW Load + Retry 10, Adaptive | Keep touch login and lock-screen keyboard with its own launchd policy. |
| piano-osk-first-boot | D | L piano-osk-first-boot | Load + Retry 60 | Keep new-store provisioning and existing retry preference. A per-store stamp is insufficient to drop the job from a reusable kit. |
| piano-wifi-supplicant | D | L piano-wifi-supplicant | Load + Retry 10 | Keep legacy or opted-in Wi-Fi association helper, with its existing internal policy. |
| piano-wifi-join | D | L piano-wifi-join | Explicit kickstart only, existing output file | Keep the launchctl endpoint used by airportd handoff. The plist has no automatic trigger. |
| piano-airportd-kick | D | L piano-airportd-kick | Load | Keep readiness/adoption wait and on-demand Wi-Fi join. |
| piano-first-login | D | L piano-first-login | QueueDirectories pending, throttle 15 | Keep queuing Piano Monitor and the remaining embedded job per user. The queue can receive new users and app builds after migration. |
| piano-bluetooth-path1 | D | L piano-bluetooth-start | Load, console output | Pinned Bluetooth packaging and runtime, excluded by owner. |
| piano-airplay-420 | D | L piano-airplay-420 | Load + Once | Keep the required AirPlay decoder preferences. `userland-check.txt` verifies helper and job. |
| piano-iconcache-sync | D | L piano-iconcache-sync | Load + Once | Keep driver-fingerprint change handling. `userland-check.txt` confirms the fingerprint and no loaded job after its run. |

The probe replacement evidence is the installed camera qualification in
`results.tsv`, `installed-camera-runtime.txt` and `verify/photobooth.out`
alongside the continuing capture CLI. No claim is made that the old
debug capture option was replaced one-for-one.

## Seed, historical and user registrations

| Id or label | Destination | Program and trigger | Scope and Settings eligibility |
| --- | --- | --- | --- |
| org.droidvm.run.0 | D | Seed's existing settime/boot command at load, with staged installer appended by the legacy seed builder | Seed bootstrap, outside the staged kit and required for boot. Data-volume job on legacy seeds. |
| com.unixnu.piano-userland-bootstrap | D | Seed installer command via /bin/sh at load on a desktop seed without org.droidvm.run.0 | Independent bootstrap so an unstaged seed can install the helpers. No second bootstrap on a legacy seed. |
| com.unixnu.piano-monitor | A, older loose wrapper | PianoMonitor, Aqua Load in earlier overlay | Legacy listed app wrapper. The current app uses SMAppService.mainApp, retains its user toggle, and appears as an app login item when enabled. |
| Nine labels marked M | A in older coexistence kits | Loose forms generated by the historical builders and rotation's standalone installer | Listed loose agents when present. None appear as loose rows in the checksum-bound Step 87 manifest. |
| com.unixnu.piano.keepawake | D, older legacy job | /usr/bin/caffeinate, legacy assertion | Existing migration in piano-keepawake owns this exact historical job and its rollback. |
| com.unixnu.piano-startup-disk | /Applications/PianoStartupDisk.app (developer install) | Installer/UI app | No launchd job. |

The bounded source scan found no Piano `~/Library/LaunchAgents` writer in
these paths and no staged `WatchPaths` or `StartInterval` definitions.
The separate Login Items analysis was unavailable at inventory time. No
placement choice relies on a system-volume listing or an Apple-private API.

## Design (2026-12-24): launchd system jobs from the App-cryptex view

The Step 87 design below the inventory (one native supervisor, PianoSupport, in `/Library`) is replaced. Every Piano startup
task is its own launchd job, and its plist lives in the App-cryptex view source of kernel patch 0074:

- system jobs: `/private/var/ngpu/app-library/LaunchDaemons/<label>.plist` (24, plus the Bluetooth runtime's when installed);
- session jobs: `/private/var/ngpu/app-library/LaunchAgents/<label>.plist` (10), each with `LimitLoadToSessionType` `Aqua`
  or `LoginWindow`.

launchd sees them as `/System/Cryptexes/App/System/Library/LaunchDaemons` (an entry of its one early system scan,
`Bootstrap.Paths`) and `.../LaunchAgents` (in every user domain's path list, before `/Library/LaunchAgents`). Jobs from
these paths are never handed to smd, so Background Task Management keeps no record of them: no Login Items row, no switch.
launchd itself does what the supervisor did: RunAtLoad, LaunchOnlyOnce, KeepAlive (always or on failure), ThrottleInterval,
StartInterval, WatchPaths, QueueDirectories, MachServices, environment and log paths, per job, with the 92k task table's
values (`tooling/userland/test-startup-jobs.py` compares them to the 92k supervisor's own table, compiled from its source).

Why it works before anything else of ours runs: `load_init_program` mounts Data and then the 0074 view (`sheng-gpu-addon=1`,
which the installed Metal layout already needs) before it executes launchd, and the k27 union mount merges per directory, so
Apple's ten App-cryptex agents stay visible beside ours. A job starts at launchd's system scan (seconds before smd hands over
`/Library/LaunchDaemons`); each script keeps its own bounded, logged wait for what it needs (the Data volume, the USB
network interface, airportd, the console user), so nothing waits with a bare sleep. The two early network-discovery jobs
(`airportd-kick`, `usbnet-address`) also return nonzero on a transient discovery/address timeout and launchd retries them
with `KeepAlive={SuccessfulExit=false}` and `ThrottleInterval=30`; success remains terminal, never an unbounded busy loop.

- **Programs.** No new Mach-O. A script job names its Apple interpreter (`/bin/sh` or `/bin/bash`, the script's own `#!`); the
  Mach-O jobs (rotation, keep-awake, power settings, the Wi-Fi tools, brightness, the camera default, Core Image restore) run
  the binaries the installed kit already trusts, built from unchanged inputs (same CDHash; the test proves it per job).
- **Piano Monitor** keeps exactly one login item: the menu-bar app's own Launch at login (it is a user-visible app). The two
  agents sealed in its bundle (`osk-watch`, `passd-policy`) stay byte for byte (the app's CDHash and seal are unchanged) but
  are never registered: `piano-first-login` asks only for `main`, so an earlier registration is undone. Their tasks run as
  the view jobs `com.unixnu.piano-osk-watch-aqua` and `com.unixnu.piano-passd-policy-aqua`; new labels, because unregistering
  the bundled agent boots out its label.
- **Exceptions.** The USB recovery shell keeps its own legacy job, byte for byte, at
  `/Library/LaunchDaemons/com.unixnu.pianousb-shell.plist`: it must not depend on this mechanism. The seed's boot job
  `org.droidvm.run.0` (and a desktop seed's `com.unixnu.piano-userland-bootstrap`) is the seed's, untouched.
- **Switches.** Nothing here has a switch in Settings. `launchctl disable` turns a task off for good, and what was off before
  the hand-over is off after it ("Owner choices" below).
- **Guard.** No Piano plist but the USB shell's is staged under `/Library/LaunchDaemons` or `/Library/LaunchAgents`
  (`test-startup-jobs.py`); `install.sh --check` requires every view label's loaded definition at its expected App-cryptex
  path (the alias or canonical Preboot spelling), accepts a completed LaunchOnlyOnce job and an unavailable session domain,
  and fails on any such legacy file or enabled Login Items record of ours but the shell's and Piano Monitor's app. A blocked
  bundled-agent remnant is accepted by both that check and `tooling/regress` row `startup-jobs-system-view-no-login-items`.

### Hand-over (install.sh), effective at the next boot

The installer never loads, unloads or restarts a startup job in the running boot; it changes files, and the next boot reads the
new layout. At every cut there is exactly one runner per task (none of the Wi-Fi and USB-network tasks is ever without one),
from two launchd facts and the supervisor's own rule: one job per label in a domain (the view is read first, a later
`/Library` plist of a loaded label is refused), and PianoSupport yields every task whose `/Library` plist exists. So while the
supervisor and the view plists are both on disk, a same-label `/Library` copy of the view plist (a bridge) makes the supervisor
yield and launchd runs the label once.

- upgrade: bridges, then the view plists (payload), then the supervisor's three plists, then every `/Library` Piano plist whose
  label runs from the view (bridges, the old exception jobs), then PianoSupport and its catalog;
- rollback (the 92k stage applied with this installer): bridges for the on-disk view plists, then 92k's supervisor, plists and
  jobs (payload, none loaded), then the view plists, then the bridges.

Every retirement is a rename into `/private/var/db/piano-userland/startup-retired/` (a dated name when one is there), each
step behind a full flush of the Data volume. `startup-handover` marks an unfinished hand-over (the next run resumes it);
`startup-reboot-pending` holds the boot session of a finished one, during which `--check` reports the moved jobs as taking
effect at the next boot. The two renamed Aqua agents also carry BTM registration state in this transaction. Their view
plists call `piano-startup-aqua-handover`: while the per-user first-login profile names the old bundled plist, the old BTM
agent is the one runner and the view invocation exits successfully; after the atomically renamed profile selects the other
layout, the view helper execs its task. On rollback those two view plists and the helper stay hand-over-owned until the 92k
registration profile is durable, then are retired by rename before the journal closes. The installer never runs that queue
live while a hand-over or reboot is pending, so no registration, bootstrap or bootout changes the running boot.
`test-startup-jobs.py` models the old and new BTM sets and both `-aqua` labels at every cut, resumes the installer from the
cuts, and executes the arbitration helper against pending, done and parked-failed profiles.

### Owner choices: off before, off after

A task that does not run today because it was switched off does not run after the hand-over, in either direction. `install.sh`
reads the state before its first change, records it (`/private/var/db/piano-userland/startup-choices.tsv`: domain, label, on or
off, why), sets the new layout's switches, waits until launchd's own file holds every one of them, the tasks that are on as well
as those that are off, flushes the volume, and only then opens the hand-over journal. So at every cut both layouts find the task
as it was. A switch made a moment before the hand-over that launchd has not written yet is set again and awaited first. If the
state cannot be read or recorded, no startup job changes and the old layout keeps running.

One function, `startup_evaluate`, decides whether a task was on. The first row that fits counts
(`test-startup-jobs.py` has a test for every row):

| Task runs in the 92k layout from | launchd override | Login Items record | Saved startup preference or request | Task |
| --- | --- | --- | --- | --- |
| the supervisor (28 tasks) | any, of the task's own label (stale) | - | label in `/Library/Preferences/com.unixnu.piano.startup-disabled` | off |
| | | - | `startup-migrated` has `disabled`, `default-off`, `pending` or `unregistered` in `system`, `gui/<uid>` or `gui/0` | off |
| | supervisor disabled | - | none | off |
| | - | supervisor's record off | none | off |
| | - | supervisor's record on or absent | none | on |
| its own `/Library` plist (`lw-quiet`, `power-settings`, `wifi-join`, `osk-watch-loginwindow`, Bluetooth) | disabled | any | not read | off |
| | - | off | not read | off |
| | - | on or absent | not read | on |
| Piano Monitor's bundle (`osk-watch`, `passd-policy`; per account) | disabled | any | any | off |
| | - | on | any | on |
| | - | switched off (not `allowed`) | any, also a pending request or none | off |
| | - | unregistered (`allowed`, not `enabled`) or absent | a pending request names it, or the account has no request at all | on |
| | - | unregistered or absent | a finished or failed request, or a pending one without it | off |
| a view job that an earlier rollback kept (below) | disabled | any | not read | off |
| | - | any | not read (a LoginWindow job: in `startup-disabled` = off) | on |

The two files may have CRLF lines.

The switch in the view layout:

- **System jobs:** `sudo launchctl disable system/<label>`; `enable` turns the job on again at the next boot.
- **Session jobs (`-aqua` agents and the other Aqua ones):** `sudo launchctl disable user/<uid>/<label>`, per account.
  `user/<uid>` and `gui/<uid>` use one override list (`/private/var/db/com.apple.xpc.launchd/disabled.<uid>.plist`), and launchd
  makes the `user/<uid>` domain on demand, so root sets it with nobody logged in. An account made later starts with every task on.
- **The two LoginWindow jobs:** launchd keeps no override list for that domain (`launchctl disable gui/0/<label>` fails with
  125). Their plists look for their own label in `/Library/Preferences/com.unixnu.piano.startup-disabled`, one label per line,
  CRLF or not, and exit successfully when it is there. Only these two jobs read that file in the view layout.

`install.sh --check` prints one line per task, `startup task <label>: on ...` or `off (<why>; on again: <command>)`; a task that
is off is not a failure. The USB recovery shell has no line and no switch.

Rollback starts from the two preference files as they were before the upgrade and edits only the lines of tasks whose state
changed since, so without a change both are byte-equal. The bundled agents get their override under the old label; a job with
its own `/Library` plist keeps the one it has.

What a rollback cannot do is turn on a Login Items switch: no supported command writes one. A task that is on in the view while
its old runner is off there (its own record, its supervisor's, or the bundled agent's) keeps its view job: launchd reads the view
first and refuses the later `/Library` job of the same label, the supervisor is told to leave the task alone (its line in
`startup-disabled`; `rotated-loginwindow`, which reads that file itself, has a `gui/0` line in `startup-migrated`), and a bundled
agent is disabled in launchd under its old label for that account. The login window's keyboard watcher stays the same way while
it is off, because Login Items is the only switch 92k has for it. `/private/var/db/piano-userland/startup-kept` lists these jobs
(`view <plist>`, `agent <uid> <old plist>`); the installer prints a line for each, and the next upgrade removes the file. The
installer never switches a task off that is on, and it never names the USB recovery shell.

Rolling back with 92k's own `install.sh` instead of the current one (the
commands are in userland.md, 7.4) carries nothing over.

No Piano program has a user interface for these switches. Piano Monitor toggles its own login item, and Piano Tablet Settings
has no startup setting. A switch in either app is a new Mach-O, so it needs a boot trust-cache change.

## Step 87 design (superseded 2026-12-24)


Use a native supervisor named PianoSupport in the ordinary Data-volume
LaunchDaemons and LaunchAgents locations. Keep the placement together in
the kit plan. Use separate launchd domains for root, Aqua and LoginWindow.
Use the task table for exact argv, environment, initial run, failure-only
or unconditional retry, throttle and output paths. Watch events and
intervals can be scheduled by the same supervisor. Follow the live first
login queue as a level trigger because it remains active while entries
are pending. Log supervisor lifecycle messages under the prior task labels,
and preserve the helpers' own log destinations.

Native spawn, event monitoring and child reaping require a new ad hoc
Mach-O, so the updated stage needs its CDHash in the boot trust cache.
Changing Piano Monitor's sealed layout also changes its CDHash. Stage both
through the existing trust integration. The camera extension and the
Bluetooth runtime are outside this change.

Reuse the install receipt and live rollback stage to retire exact old job
paths and restore their definitions. Preserve helper dependencies and
installer policy checks. Keep the maintenance transport, the native Mach
service, Bluetooth, the on-demand Wi-Fi endpoint, the independently reversible passd agent and the jobs with their own
launchd process classifications as explicit exceptions. Runtime preferences
are a single root-managed list of task labels, empty by default.

The full carried manifest has 11 definitions. PianoSupport replaces 28 definitions,
three obsolete registrations are gone, and eight exceptions remain. The true
LoginWindow supervisor runs pre-login rotation. The independently managed OSK
still keeps its launchd Adaptive process policy in both sessions. The inherited
seed bootstrap runs before userland is installed and lies outside these counts.

Use `/Library/Preferences/com.unixnu.piano.startup-disabled` for supervisor
debugging. Put one full old label on each line and restart its supervisor to
read the file. A missing or empty file runs every task. Existing explicit
installer steps still run at install/check time. A new boot or Aqua audit
session consumes its one-shot triggers. An in-place payload update restarts
only the changed task. The paired boot trust cache must be active when the
new executables are launched.

The Settings row count and stale Background Task Management registration
cleanup require device confirmation. The kit and host rehearsal operate on
the launchd definitions, without depending on a system-volume exemption.
