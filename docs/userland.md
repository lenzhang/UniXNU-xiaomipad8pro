# Userland: what this repository installs on the tablet's macOS, and how

## Installed baseline (2026-11-27)

**v13.1y12q** booted with the owner's Data store and the daily userland layer. The manifest records staged files and job
defaults. Current staging gives Aqua jobs a signed app owner.
[Userland manifest](../configs/userland.toml) · [Background Task Management](#3a-background-items-and-first-login) ·
[November 27 results](results-2026-11-27.md)

- **Login and debug.** `piano-lw-quiet` temporarily holds a spinning `audiomxd` until login, removing the roughly 1.3-core macOS 27.3 beta
  retry loop at the login window (restored by Owner decision on 2026-12-10, section 1). Kernel 0076 exposes the full merged arguments through `kern.piano_bootargs` for the USB shell, USB network address,
  rotation and brightness sync helpers. [Support status](STATUS.md) · [November 26 results](results-2026-11-26.md#v131y12o-installed)
- **Chrome and Metal.** Kernel 0074's read-only cryptex bindfs views (the OS cryptex from v1.3.8, the App cryptex before) expose the GPU plug-in through the path used by
  Chrome's GPU sandbox. On v13.1y12q, Chrome ran without GPU, WebGPU or sandbox flags. WebGPU opened 6/6 contexts on Adreno
  with correct compute and pixel readback. All 17 Chrome processes reported secure V8 sandbox mode with a 1152 GB reservation
  on the 47-bit user address space from patch 0075. [27.3 kernel and profile](k273-line.md#current-line-2026-11-27) ·
  [Installed Chrome results](results-2026-11-27.md#chrome)
- **Bluetooth runtime.** Installed `piano-bt=5` reached `BT_PREFLIGHT READY`, 32/32 checks after 48 s. All four runtime hashes
  verified. `bluetoothd` was running, LE event mask bits 6 and 11 were set, and the controller published and reported power on.
  Keyboard and mouse pairing remain attended checks. [Bluetooth preflight](results-2026-11-27.md#bluetooth-preflight)
- **Audio inputs.** The installed line exposes raw `Mic` as the default and `Mic (noise reduced)` through RNNoise. The latest
  installed audio check confirmed the daily timing and readiness read-only. Active duplex testing is pending. [Support status](STATUS.md) ·
  [Audio duplex baseline](results-2026-11-27.md#audio-duplex-baseline)
- **Rotation.** The `piano-rotated` LaunchAgent is staged by default and exits without a `piano-rotate` opt-in. RAM qualification
  passed the accelerometer stream and the boot-argument read past 1024 bytes. Daily auto-rotation stays off.
  [RAM qualification](results-2026-11-27.md#ram-qualification) · [Support status](STATUS.md)

### Historical first staging (2026-11-11)

The first offline staging run passed 125 host checks, including a 64 MiB APFS seed and installer runs under `/bin/sh` and
`/bin/dash`. It replaced hand-written `stage-soft-metal.py --file/--boot-run` entries with a manifest, a staging tool and an
installer. The original tablet test matrix is preserved in §9.

## 1. The pieces (`configs/userland.toml`)

This table describes the manifest's defaults. The installed observations above have their own test evidence.
[Userland manifest](../configs/userland.toml)

| Unit | Installed files (all root:wheel) | Manifest default | Activation or role | Trust cache |
|---|---|---|---|---|
| `pianousb-shell` | `/usr/local/libexec/pianousb-shell` 0755, its own job in the App-cryptex view | on | `piano-usb-shell=1` (without it, it exits at once with status 0 and launchd leaves it stopped) | its CDHash |
| `piano-lw-quiet` | `/usr/local/libexec/piano-lw-quiet` 0755 | on | Temporary macOS 27.3 beta workaround: stops `audiomxd` with `SIGSTOP` once it spins while logged out (25 % of a core in three samples in a row), continues it at login and on daemon unload. `piano-lw-quiet=0` opts out. | none (a script) |
| `piano-data-concurrent` | `/usr/local/libexec/piano-data-concurrent` 0755 (shell script) | on | Switches a mounted, resumed Data store from single-gate mode to concurrent admission. [Concurrent mode at boot](data-store.md#concurrent-mode-at-boot-piano-data-concurrent-2026-11-26) | none (a script) |
| `piano-policy-agent` | `/usr/local/libexec/piano-policy-agent` 0755 (the shell script) | on | PianoPolicy (`piano-policy=N`) for the sysctl; the clamshell state for display sleep. One idle `notifyutil -w`, no polling | none (a script) |
| `piano-battery-saver` | `/usr/local/libexec/piano-battery-saver` 0755 (the shell script) | on | macOS's power source | On battery: named processes deferred; back on external power; kill switch `battery-saver/off` (`policy.md` section 4.2). The desktop picture and Spotlight are not touched any more (what an earlier version replaced or paused is put back once). Not run on the tablet yet |
| `piano-rotated` | `/usr/local/libexec/piano-rotated` 0755, a desktop and a login window task | on | `piano-rotate=N` (exits 0 without it; `KeepAlive SuccessfulExit false`) | its CDHash |
| `piano-pen` | `/usr/local/libexec/piano-pen-agent` 0755, a desktop task; `/usr/local/bin/piano-pen` 0755 | on | PianoTouch's pen service: tells it whether the Focus Pen lies on its charger, moves the cursor to the panel when the pen comes near, and runs `piano-pen-pair keep` while a Focus Pen Pro is connected; `piano-pen on`/`off` keeps the user's choice ([README](../tooling/native/piano-pen/README.md)) | both CDHashes |
| `piano-pen-pair` | `/usr/local/bin/piano-pen-pair` 0755 | installed (a command) | Pairs the Focus Pen or Focus Pen Pro on the tablet's charger and names the first missing step; `keep` is the Pro's radio setup; Piano Monitor's row "Stylus" runs it ([README](../tooling/native/piano-pen-pair/README.md)). Private TCC entitlement, as `piano-bt-probe`. Not run on the tablet yet | its CDHash |
| `piano-torch` | `/usr/local/bin/piano-torch` 0755 | installed (a command) | PianoTorch at `piano-torch=2` | its CDHash |
| `piano-pmset-defaults` | `/usr/local/libexec/piano-pmset-defaults` 0755 | on | seeds unclaimed AC idle timers and, once, Power Nap off on battery (section 6) | none |
| `piano-keepawake` | `/usr/local/libexec/piano-keepawake` 0755 | on | Holds `PreventUserIdleSystemSleep` only on external power with a debug session on the USB link; nothing on battery, without the link or on a Mac that only charges. Retires the hand-installed `com.unixnu.piano.keepawake` job (section 6a) | its CDHash |
| `piano-power-settings` | `/usr/local/libexec/piano-power-settings` 0755 | on | The cover and power-button choices (`docs/policy.md` section 13): plist `/Library/Preferences/com.unixnu.piano.plist` to PianoPolicy's live sysctls, the Mach service `com.unixnu.piano.power-settings` (root or admin peers), `pmset displaysleepnow` for the power key's display-off request (section 6b) | its CDHash |
| `piano-keyboard-type` | `/usr/local/libexec/piano-keyboard-type` 0755 | on | nothing: once a boot it adds the missing keys of loginwindow's `/Library/Preferences/com.apple.keyboardtype.plist` for the keyboard cover (20555), the touch screen (20564), the USB debug keyboard (20565) and 4178 (VendorID 6900, CountryCode 0) as 40 (ANSI), with `defaults`; an existing key keeps its value. Without them a fresh Data store (a RAM image, a reinstall from the seed) opened Keyboard Setup Assistant when the cover was attached (2026-11-21) | none (a script) |
| `piano-setup-pages` | `/usr/local/libexec/piano-setup-pages` 0755 (`tooling/userland/account-setup/piano-setup-pages.sh`) | on | macOS's `/private/var/db/.AppleSetupDone`: only when it is there, once a boot it names all pages in `/Library/Managed Preferences/com.apple.SetupAssistant.managed.plist` and flags the file `uchg` (macOS empties the folder at a start), so an account made later and every account after a change of macOS reach the desktop. To sign in to an Apple Account, use System Settings. A file of somebody else or a configuration profile for the domain wins. `--remove`, run by the installer when the unit goes, takes it back | none (shell) |
| `piano-securetoken` | `/usr/local/libexec/piano-securetoken` 0755 | on | AppleKeyStoreState publishing `SoftwareSecureToken`: once a boot it removes `;DisabledTags;SecureToken` from the `AuthenticationAuthority` of the account with UID 501. The reference's early installers wrote that mark; nothing in piano does, and an account without it is not touched. opendirectoryd then gives the account a token at its next authentication. Without that kernel it changes nothing. Adapted from onepluspad-2pro-macos `image/project-links.sh`; not run on the tablet yet | none (a script) |
| `piano-touchid` | `/usr/local/libexec/piano-touchid`, `piano-biometrickitd` 0755, `/usr/local/share/piano-touchid/com.unixnu.piano-touchid.plist` 0644 | on | PianoFingerprint, the sensor's files from this tablet's HyperOS, a macOS the service knows; else Apple's service stays ([fingerprint-touchid.md](drivers/fingerprint-touchid.md)) | the service's CDHash |
| `piano-still-wallpaper` | `/usr/local/libexec/piano-still-wallpaper` 0755 (`tooling/k27/still-wallpaper.sh`), its three files in `/usr/local/share/piano/wallpaper/` 0644 (`still.png`, `Metadata.plist`, `Index.plist`: `tooling/k27/still-wallpaper.py`) | on | nothing: once a boot it converts the system volume's stock `DefaultDesktop.heic` (one-colour fallback) for the login window and desktop; it writes absent choices and replaces only our earlier `UniXNU Still` or generated choices, never the user's (`drivers/gpu-userspace.md`, the test images' still wallpaper; added 2026-11-12 for the installed system, whose seed is never restaged) | none (a script and data) |
| `piano-usbnet-address` | `/usr/local/libexec/piano-usbnet-address` 0755, `/usr/local/libexec/piano-bootargs.sh` 0644 | on | With `piano-usb-net`, keeps the USB network's link-local address through `configd` configuration and rechecks it for 600 s. | none (scripts) |
| `piano-wifi` | `/usr/local/bin/piano-wifi` | planned | the CLI of `drivers/wifi.md` §13.1 (not written: `status = "planned"`, listed and skipped) | — |
| `piano-passd-policy` | `/usr/local/libexec/piano-passd-policy` 0755, applied by the installer and by a login task | on, UID 501 only | leaves `com.apple.passd` stock while the keystore and `nfcd` are there and gives it back where an earlier kit switched it off; disables and unloads it while one is absent; the owner's own enable or disable stands (below) | none (shell) |
| `piano-display-scales` | `/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610/DisplayProductID-756e6b6e` 0644 | on | WindowServer reads the override of a built-in panel (vendor 0x610, product 0x756e6b6e) at display connection. The five `scale-resolutions` pairs match the framebuffer's 9/8 through 5/8 render sizes. The odd heights stay exact in pixels. Only the HiDPI point heights round up. The generated modes and native timing remain available. | none (a plist) |
| `piano-panel-rate` | `/usr/local/libexec/piano-panel-rate` 0755 | on | in the desktop session, as the user: macOS keeps a refresh rate per combination of displays and starts a new one at the panel's highest (144 Hz); this starts it at the rate chosen last (`PreferredRefreshRate`, 120 Hz where none was). A combination somebody has set, in System Settings or Piano Monitor, is left alone: in `com.apple.windowserver.displays` it has no `DefaultConfigVersion`, which marks the ones WindowServer made itself. A rate the panel refused goes back to the one it runs. 144 Hz is 120 Hz while the Focus Pen is in use, never saved ([stylus.md](drivers/stylus.md)). A size that the rate chosen cannot carry gets the highest rate that can, saved for that size ([dpu-m3.md](drivers/dpu-m3.md)). Host test: `tooling/native/piano-panel-rate/tests/run-panel-rate-host.sh` | its CDHash |
| `piano-store-apps` | `/usr/local/libexec/piano-store-apps` 0755 | on | at each desktop login, as the user: an app in `/Applications` that LaunchServices does not record at that path gets its record, so the App Store offers Open ([README](../tooling/userland/store/README.md)). `--check` only reads | its CDHash |
| `piano-airdrop-defaults` | `/usr/local/libexec/piano-airdrop-defaults` 0755 | on | once a boot: AirDrop's pairing codes off unless somebody set `PINPairingAirDrop`; the user's value stands ([UPSTREAM](../tooling/userland/airdrop/UPSTREAM)) | none (a script) |
| `piano-boot-quiet` | `/usr/local/libexec/piano-boot-quiet.sh` 0755 | on, system and UID 501 | applies receipt-backed boot storm policy and retires the old AC Power Nap override once. Weather and desktop widgets stay enabled. | none (shell) |
| `piano-screen-sharing` | `/usr/local/libexec/piano-screen-sharing` 0755 | on | once a boot it sets `hostSettings/preventHighPerformanceConnections` in `/Library/Preferences/com.apple.ScreenSharingServer`, so viewers connect in Standard mode (High Performance needs an HEVC 4:4:4 encoder, ours does 4:2:0); it does not turn Screen Sharing on or change who may connect | none (a script) |
| `piano-spotlight-index` | `/usr/local/libexec/piano-spotlight-index` 0755 | on | once a boot it clears the VM-era seed's launchd disable of the Spotlight indexers and loads them; it runs no `mdutil -i`: a volume's indexing flag is macOS's and the owner's (section 6c) | none (a script) |
| `piano-update-notices` | `/usr/local/libexec/piano-update-notices` 0755 | on | macOS updates need Apple's personalised boot, which this tablet cannot take, so they are not announced or downloaded. Once per Data store, new or installed: `AutomaticDownload` and `AutomaticallyInstallMacOSUpdates` false, `ConfigDataInstall` and `CriticalUpdateInstall` true where absent; a later choice in System Settings stands. Once a boot: `com.apple.SoftwareUpdateNotificationManager` disabled for each account without an override of its own. XProtect's data and app updates go on as on any Mac | none (a script) |
| `piano-desktop-ux` | `/usr/local/libexec/piano-desktop-ux` 0755 | on | once a boot it loads the safe desktop-UX daemons and agents (Game Mode, gamepads, Stage Manager, Notification Center, Focus) that launchd has not loaded; one that somebody disabled stays disabled (section 6d) | none (a script) | |
| `piano-account-agents` | `/usr/local/libexec/piano-account-agents` 0755 | on | once a boot, as root, before anybody logs in: gives iCloud and Find My jobs back that the VM-era seed switched off, in every account and only once ([README](../tooling/userland/icloud/README.md)). `--rollback` undoes it | none (shell) |
| `piano-computer-name` | `/usr/local/libexec/piano-computer-name` 0755 | on | once for each Data volume: a tablet that still has the product's name gets its own; a name somebody gave stays | none (shell) |
| `piano-icloud` | `/usr/local/libexec/piano-icloud` 0755 | on | at each desktop login, as the user: records whether what Calendar, Drive and Photos need is ready ([README](../tooling/userland/icloud/README.md)) | none (shell) |
| `piano-brightness-sync` | `/usr/local/libexec/piano-brightness-sync` 0755 | on | Native automatic brightness. Reports user moves to PianoBacklight and syncs CoreBrightness to the settled automatic level. | its CDHash |

The manifest also defines these units. It records each destination, owner, mode and build recipe.
[Userland manifest](../configs/userland.toml)

| Area | Units and defaults |
| --- | --- |
| Camera | `piano-camera-default` on: once per account it makes the front camera the default and leaves a chosen camera alone. `piano-camera-runtime` is an installed CDHash-check command. `piano-camera-grab` is staged by default and its boot job requires the camera and capture boot arguments. |
| Session | `piano-slim-session` on. `piano-login-readiness` is the installed secure-field readiness helper. |
| Wi-Fi | `piano-wifi-controls`, `piano-wifi-supplicant`, `piano-wifi-join` and `piano-airportd-kick` on. |
| Bluetooth | `piano-bt-probe` is an installed command in `/usr/local/libexec`: power, pairing, connections and link diagnostics from a shell ([drivers/bluetooth.md](drivers/bluetooth.md) sections 8.9 and 8.10). It carries a private TCC entitlement, so it runs only from the trust cache. |
| Emulation | `piano-vm` is an installed command in `/usr/local/bin` (root only): one arm64 Linux guest under PianoGunyah with virtio console, disk and network, staged with its CDHash in the trust cache ([drivers/gunyah.md](drivers/gunyah.md)). |
| Audio | `piano-mic-probe` is an installed command in `/usr/local/libexec` (the app-level microphone check, [drivers/audio.md](drivers/audio.md) section 15). It carries a private TCC entitlement, so it runs only from the trust cache. |

Two changes to existing pieces came with this. `pianousb-shell` now exits at once (status 0) on `/dev/pianousb` when the kernel
argument `piano-usb-shell` is missing, and its job is `KeepAlive SuccessfulExit false`. Before, it retried the open every 2 s
forever. `piano-policy-agent` got a LaunchDaemon plist instead of the `launchctl submit` line. Since 2026-11-12 evening
`pianousb-shell` waits with `select()`. Its `poll()` got `POLLNVAL` from `/dev/pianousb` at once, every call, so it spun and never
read ([drivers/usb-device-debug.md](drivers/usb-device-debug.md) §6). Its host test is
`tooling/native/pianousb-shell/test_pianousb_shell.py`.

**`piano-lw-quiet` temporarily restored (Owner decision 2026-12-10 15:18).** Temporary workaround for macOS 27.3 beta login-window BTAudioRoutingRequest/audioaccessoryd spin (Owner 2026-12-10); remove after upgrading to a newer macOS release.
**TODO(macos-27.3-ga): remove this unit, its two installed files and its regress row after that upgrade.** From 2026-11-25
(LT-D10) until its retirement on 2026-12-09 (defaults audit row A9), a LaunchDaemon held Apple's `audiomxd` with `SIGSTOP` while
nobody was logged in and continued it at login, because the daemon spins in a `BTAudioRoutingRequest` retry loop ("No user logged
in" -> "audioaccessoryd died" -> again) at about 1.3 cores. The same Apple loop is seen on a Mac mini's login window. The restored
unit keeps that behavior, since 2026-12-27 only for an `audiomxd` it has seen spinning: it handles a replacement PID, and its EXIT trap sends `SIGCONT` when the job is stopped or
unloaded so it does not leave the audio daemon stopped. `piano-lw-quiet=0` opts out. The staging path strips the source plist's
`/bin/sh` prefix just as for the other script daemons; its stable label, destination and direct script identity remain covered by
the BTM manifest audit, with no new app association or approval claim.

## 2. The manifest

### passd policy (2026-12-27; host-tested, not run on a tablet)

passd builds its payment coordinator when the keystore reports the account unlocked since boot and `nfcd` has answered about the
hardware. Until then it takes a synchronous payment query and never replies. `AppleKeyStoreState` publishes that keystore state
since 2026-11-29, and a Mac without a Secure Element runs passd too. So `piano-passd-policy --apply`, at the install and at every
login of UID 501, reads the `AppleKeyStore` service (`ioreg`) and `system/com.apple.nfcd` (`launchctl print`):

| Read | Policy | `passd-policy/status` |
| --- | --- | --- |
| both there | stock; what this unit switched off is enabled and loaded once, then both receipts go | `PASS disabled=false loaded=true uid=501 policy=stock` |
| one absent | disabled and unloaded; the log names it (`passd is held: ... is absent`) | `PASS disabled=true loaded=false uid=501 policy=passd1` |
| one unreadable | nothing changes | `FAIL cannot read what passd depends on` |
| the owner's `launchctl enable` while held, or `disable` while stock | it stands | `policy=owner` |

A kit whose boot-quiet list still names `nfcd` therefore keeps passd held. `passd launches: runs=N last_exit=M` in the
log is launchd's own count for this login; the unit never restarts passd. The next section is the evidence and the earlier policy,
which held passd everywhere.

### Historical passd policy investigation (2026-11-18)

**Confirmed from the decoded 27.3 binaries and earlier tablet samples:** Safari's synchronous Apple Pay availability query can
reach `passd` before its payment coordinator is initialized. Piano lacks the AppleKeyStore unlock contract needed by that
initialization. The handler sends to the absent coordinator without invoking its reply block. Removing the loaded service
released the sampled Safari wait. **Inferred:** persistently preventing that service from loading makes the client return false
through its XPC connection failure path. A cold Safari timing test is still required; this policy does not implement Apple Pay.

The installer runs `piano-passd-policy --install` synchronously. It prepares a private state directory owned by UID 501, then
drops privileges to that account before using its state. With `gui/501` present it records `print-disabled`'s original true,
false or absent state once, executes `launchctl disable gui/501/com.apple.passd`, verifies it, then bootouts the loaded service.
With no GUI it records PENDING; the `passd-policy` task of the session helper does the same at every login. Other UIDs exit without changing services.
Subsequent installs retain the original record. The supported launchctl override survives reboot; no Apple plist, binary,
launchd database or system volume is edited. There is no respawn denial loop.

`/private/var/db/piano-userland/passd-policy/status` must contain
`PASS disabled=true loaded=false uid=501 policy=passd1` before testing Safari (or `policy=owner` after the owner enabled passd,
which is not a system to test Safari's Apple Pay query on). `--check` verifies the live disabled/unloaded
state. Removing the unit (including the empty-layer rollback), or turning it off in the manifest, restores the saved effective
state. An absent or false original is restored with `launchctl enable`, then the original system LaunchAgent is bootstrapped;
the absent override becomes explicit false, with the same effective enabled behavior. An originally disabled service stays
disabled. If a recorded policy cannot be restored, including when GUI 501 is absent, removal fails and the installer keeps the
whole unit and receipt for retry after login. It never reports a successful removal while leaving an untracked override.

**Applied once, never over the owner (2026-12-09, defaults audit row A8; host-tested, not run on the tablet).** Until then every
boot (the installer's `--install`, which runs `--apply`) and every login (the Aqua agent) ran `launchctl disable` again, so an
owner's `launchctl enable gui/501/com.apple.passd` lasted only until the next one. The receipt `passd-policy/applied` is written
after the first successful apply. Once it exists, a passd that is enabled again means somebody ran `launchctl enable`: the owner's
switch, and the unit leaves it alone (`--apply` records `PASS disabled=false loaded=true uid=501 policy=owner` after the next
login; `--check` passes on that state at once). While the policy is in force the override database is written only when the state
differs: once to apply, once to restore. A system updated from an earlier layer (the original receipt, the policy in force, no
`applied`) is adopted by the first run without a write. Removing the unit drops both receipts. The unit itself stays until the
AppleKeyStore unlock contract exists: without it the Safari wait above returns the moment passd loads.

Disabling this Apple job also disables its Wallet card management, virtual-card services and remote iPhone/Watch payment
handoff. Ordinary Safari password/address/credit-card AutoFill is a separate path and remains a tablet regression check;
Wallet virtual cards are expected to be unavailable. The policy deliberately covers only UID 501.

Host rehearsal: `python3 tooling/userland/test-passd-policy.py` exercises the real staged installer and receipt-based removal,
GUI present/absent, loaded/unloaded service, original true/false/absent override, repeated installation, non-501 login, off
profile, command failures, and deferred removal; the owner's `launchctl enable` standing across a login, a boot and a later
install; a policy in force writing nothing again; and a policy of an earlier version adopted. `passd-probe.html` is a Safari test page: it requires a secure context and the
real ApplePaySession API, measures three synchronous calls, and requires false in under 1000 ms for every call. A missing API
or an exception is a failure. A separate HID click increments the page title after the calls; an outer SSH timeout and process
sample detect a stuck page without relying on a timeout scheduled on its blocked JavaScript thread. If a local file does not
expose that API, the result is an unqualified context, requiring a trusted local HTTPS fixture before the API gate can pass.

### Boot quiet policy

The system job applies on load. If UID 501's GUI domain is still absent, it
waits for the existing `piano-slim-session` Aqua notification, applies the GUI
policy, and exits. The helper accepts `--dry-run` and `--status`. Its policy
receipts live in `/private/var/db/piano-userland/boot-quiet/`.

Both profiles leave AC Power Nap to the owner. Older kits forced it off.
With a `powernap.orig` receipt, apply and rollback restore a saved 1 only
if AC still reads 0. A saved 0 or a current 1 requires no write. After
success the receipt goes away, so later choices survive. With no receipt
there is no change. A missing AC value waits for the next apply (including
an existing login pass). Invalid receipts and failed restores remain for
retry. Rollback reports failure while the receipt is unresolved.

**What the policy still holds (2026-12-28).** Both profiles read `tooling/userland/services/disabled-jobs`; `--dry-run` prints
each label with its reason. A label with an IOKit class is held only while that class is absent, so installing a driver gives the
job back without a userland update.

- `com.apple.watchdogd`: no IOWatchdog on this board; it traps at every start, and stopping a running one panics the kernel.
- `com.apple.mobileactivationd`: crashes while validating factory identity data that only Apple hardware carries; its clients can
  otherwise wait through repeated launches.
- `com.apple.prngseedd`: no Secure Enclave; `seputil` exits and launchd starts it again every 10 s.
- `com.apple.security.xprotectd` and `com.apple.endpointsecurity.endpointsecurityd`: held only while `EndpointSecurityDriver` is
  absent, as in the collections up to v1.3.11, where both end at once and are started again. Since v1.3.12 (`W-665`, k27 0248) the
  collection has the driver, and both jobs are released at the next start. `xprotectd` then runs all the time. `endpointsecurityd`
  is loaded but does not run until a security program of another maker is installed, as on any Mac.
- `com.apple.fairplayd` and `com.apple.lskdd`: held only while `com_apple_driver_FairPlayIOKit` is absent, avoiding their 10 s
  failure loops. A collection with that driver releases both automatically.
- `com.apple.AppSSODaemon` and `com.apple.security.cryptexd`: each ends at every start (pad1, 2026-12-28). The login window waits for
  AppSSODaemon, so the boot logo covered it for about 10 minutes.
- `com.apple.filesystems.fskitd`: held only while `com_apple_filesystems_lifs` is absent (W-548). It mounts exFAT and FAT: macOS 27
  has no kernel extension for them any more, `fskitd` runs each as an app extension and hands the volume to the kernel's `lifs`
  (`tooling/kc/README.md`, "File systems"). Without `lifs` it exited 1 at every start (pad1, 2026-12-28). From the collection that
  carries `lifs` on, the next start gives the job back.
- `com.apple.SubmitDiagInfo` and `com.apple.powerdatad` (system), `com.apple.ap.adprivacyd` and `com.apple.parsec-fbf` (each
  account): telemetry, ads and search feedback. These are the owner's privacy choices, not hardware workarounds.

**The hidden boot partition and FSKit.** The ESP sits in a partition table that NativeUfs makes up, with the type of an EFI system
partition. Apple's msdos module lists that type with `autodiskmount` false, so macOS knows the partition and does not mount it, as
on any Mac. v1.2.1 to v1.3.7 turned FSKit off in `/Library/Preferences/FeatureFlags/Domain` (W-402), because without `fskitd`
macOS took the partition for an unreadable disk; those two files are gone, an update removes them. `DADisableUnreadableNotification`
stays: it keeps that window away on a kernel without `lifs` too. Its price: a stick that macOS cannot read at all shows no
window either; Disk Utility lists it and can erase it. `mount_msdos` works on the boot partition now, but `piano-update` does not use
it: its files go through `piano-esp-fat`, which orders its writes for a power cut.

`gui/<uid>/com.apple.mediaanalysisd` is no longer held. Its 2026-11-29 Metal-driver crash is fixed and the native Hexagon NPU
helper is live, so Live Text, Visual Look Up and Photos analysis return to macOS's default. The boot helper's applied record
enables and loads it on an upgraded install; a fresh seed simply has no disable for it. `com.apple.PerfPowerServices` and
`com.apple.PerfPowerServicesExtended` likewise remain enabled for Battery history: the AppleSMC stand-in answers key-by-index
with `0xb8`, ending the enumeration that previously burned a core.

The separate `passd` policy stays unchanged: Piano has no Secure Element and lacks the AppleKeyStore/payment unlock contract, so
its documented dependency gate prevents the Safari payment-query wait. The `audioaccessoryd` / `audiomxd` login-window workaround
is also unchanged; that settled Apple beta issue is not a reason to disable audio services.

`gui/501/com.apple.siriactionsd` left GUI_BLOAT on 2026-12-01. It serves
`com.apple.siri.VoiceShortcuts.xpc`. Without it, the Control Center Stage Manager
control (`WindowManagerControlsExtension`) cannot serialize `StageManagerToggleIntent`
and stops in `WidgetKit/ControlAction.swift:70` at every login. That gave 2-3 crash
reports per login: 7 on 11-17/18 while the old seed trim had it off, then 62 from
11-29 to 12-01 after this policy turned it off on 11-28.

Taking a label out of a list undoes it on installed systems too. On `--apply` and
`--boot`, a receipt entry that no list names any more gets its recorded original
back (and is loaded again in a live domain), then leaves the receipt. An entry recorded as
off before the policy (`true`) leaves the receipt with nothing written: the job stays off, or on
where somebody enabled it since. A load that fails after the enable is a `WARN`; launchd loads the
job at the next boot or login. Without a user domain an entry waits for the login pass. `--dry-run` shows it as `RETIRE`, and
`--status` as `RETIRE pending`.

**Restore batch R1 (2026-12-09, the boot-quiet phase 2 REA).** Eight one-shot calendar jobs
left the lists: `com.apple.usbctelemetryd`, `com.apple.csrutil.report`,
`com.apple.logkextloadsd` and `com.apple.systemstats.daily` (system);
`com.apple.pluginkit.pkreporter`, `com.apple.appleseed.seedusaged` and
`com.apple.loginwindow.LWWeeklyMessageTracer` (UID 501); and
`com.apple.speech.speechdatainstallerd` (UID 501, the `recommended` profile). Each ran once
after a boot, runs at stock cadence on a stock Mac, and none has a driver-side reason to stay
off. Nothing else moved: `prngseedd`, `fairplayd` and the `mobileactivationd` bootout stay
(no SEP, no FairPlay kernel side, no activation), and so do the other lists.

Because `launchctl disable` persists in launchd's override database, the helper also enables
each of the eight again, exactly once (`reenable_r1()`): disabled -> `launchctl enable` in the
domain it was disabled in (`system/<label>`, `gui/<uid>/<label>`, or `user/<uid>/<label>` while
nobody is logged in; the UID 501 ones wait for the login pass); not disabled -> nothing.
Nothing is bootstrapped: launchd loads an enabled job at its next boot or login and schedules
it, so on an installed system the first boot with this helper turns the eight on, and they run
from the next boot (the next login for UID 501). `r1-restore.tsv` in the state folder is the
receipt that makes it once, one line per label (domain, label, what the override was): the step
never looks at a settled label again, so the owner's own later choice stands. A label the
unit's receipt names leaves that receipt with this step instead of the retire step.

Origin of a pre-unit disable (2026-12-09, pad2 live pre-run): `receipt.tsv` records only the
override found at the unit's first apply (`true`/`false`/`default`), not who set it, and the
owner had no UI for these launchd jobs, so a `true` there is the seed era's
`disabled.plist` (our own input), not a choice. The first R1 run therefore treats every one of
the eight as ours: disabled -> enabled, whatever the receipt's original says. Only a change
made after the label's `r1-restore.tsv` line exists is the owner's and stands. A `kept` line
written by the earlier helper (which read `true` as the owner's choice) is reopened once and
settled the same way.
`--dry-run` and `--status` say how many labels are still open. The regress row
`boot-quiet-r1-not-disabled` reads the same two override tables on every install. To turn one
of the eight off again on a pad: `launchctl disable` it by hand (that choice stays); staging
the previous helper turns all eight off again at its next boot.

R2 (2026-12-18/19) restores one GUI label the same way: `com.apple.duetexpertd`, the host of the
Mach service `com.apple.proactive.appDirectory`. The Apps window (Siri AI, launchd label
`com.apple.campo`) asks that service for the app list; with the label disabled its connection
fails with NSCocoaErrorDomain 4099 and the grid shows no icon (pad1, Step 3.6.75, measured
2026-12-19). duetexpertd alone is enough: the grid stayed full with `knowledgeconstructiond`
and `parsec-fbf` disabled again. Two things the measurement added:
- A client that started while the label was disabled keeps its invalidated connection and
  shows the empty grid until it restarts. When R2 enables and bootstraps the label inside a
  live session, the helper restarts the loaded clients (`R2_GUI_CLIENTS`: `com.apple.campo`)
  once. At the next boot the label is already enabled and nothing is restarted.
- `--status` reads DRIFT when a settled R2 label is disabled again, and the regress row
  `boot-quiet-r2-appdirectory-enabled` reads the `gui/501` override table on every install.
  `--status` is root's: the records are 0700, and read as the console user it answers
  `UNREADABLE ... run --status with sudo` (exit 2) where it used to answer `NOT_APPLIED`.
**The restore of 2026-12-27 (host-tested, not run on a tablet yet).** 25 services come back. Except the first
two below, none had a crash report or a respawn loop of its own:
- 21 UID 501 agents by the receipt, as above: Siri and Dictation (`assistantd`, `siriinferenced`, `siriknowledged`,
  `siriappintentsd`, `suggestd`, `SiriTTSTrainingAgent`), Apple Intelligence (`intelligencecontextd`, `intelligenceflowd`,
  `intelligenceplatformd`, `intelligencetasksd`, `visualintelligenced`, `callintelligenced`, `knowledgeconstructiond`),
  `spotlightknowledged` with `.importer` and `.updater`, `amsengagementd`, `tipsd`, `newsd`, `gamed` and `peopled`.
- `fairplayd` and `lskdd` once through `R2_SYS`. Both were held because each exited and started again every 10 s: there was no
  FairPlay kernel side. The collection now keeps FairPlayIOKit and SoftwareAES answers its key selectors, with keys made on the
  tablet. This helper and a kernel without FairPlayIOKit must not meet: the loop would be back. Playback of protected music and
  films is a separate matter and is not claimed.
- `nfcd` and `accessoryupdaterd` once through `R2_SYS`, whatever the receipt recorded: the old seed had system jobs off
  before the policy first ran.

The same day `R2_SYS` took the SMB RPC services `com.apple.msrpc.lsarpc`, `.mdssvc`, `.netlogon`, `.srvsvc` and `.wkssvc`: the
VM-era seed had them off, and the kernel collection keeps smbfs now. A system where they already run gets no write.
`com.apple.msrpc.echosvc` stays off, as Apple ships it.

**Model downloads and disk space.** Siri and Apple Intelligence can download multi-GB model assets when their features are enabled;
allow several GB of free disk before turning those features on. Their agents and the asset/catalog jobs (`modelcatalogd`,
`ModelCatalogAgent`, `modelmanagerd` and `mobileassetd`) stay at macOS's defaults: Piano does not block the downloads or enable a
feature on the owner's behalf. The launchd service list is not a model-download setting; System Settings remains the owner's
control.

A label a person disables afterwards stays disabled. Siri, Game Center and the other features keep their own switches in
System Settings. An app that was open before the login pass can keep a dead connection until it is restarted. The previous
helper switches the services off again at its next boot, and this one gives them back again.

The R2 fix of 2026-12-18 did not reach the tablet for two installs: the kit was staged in the freeze tree,
whose carried-unit gate compares against that tree's own HEAD, so the 12-09 helper read
"fresh" while the trunk had the R2 helper. `tooling/release/check-kit-trunk-userland.py KIT
--tip TRUNK` compares a staged kit with the trunk's `configs/userland.toml` (every
`build = "copy"` file by sha256, every default-on unit by its row) and fails on such a kit.
The same check names a default-on unit the kit lacks: `piano-iconcache-sync` was one, and the
icon store kept the blank and blueprint icons an earlier Metal driver had rendered (regress
row `iconcache-sync-driver-recorded`).
`piano-iconcache-sync` acts at a boot only: the userland installer loads the job as soon as it
is installed, while the running system still lacks the new driver's trust cache, so a run in
the boot in which a driver binary was put in place changes and records nothing, and the next
boot's run invalidates the caches (until then the regress row reads FAIL).

To retire the policy, stage the next layer with `--off piano-boot-quiet` or
remove the unit from the manifest. The installer unloads the job, reverts its
recorded effective overrides, resolves any AC Power Nap receipt and retires removed
files. A failed revert retains the helper and receipts for retry. If both user
domains are absent during rollback, retry after UID 501 logs in. For manual
rollback, disable and boot out the system job before invoking `--rollback`.

### Manifest fields

`configs/userland.toml` (format 1; its header documents every key):

- `staging = "/private/var/piano/userland"`: where the files are carried on Data.
- `[[unit]]` has `name`, `about`, `default_on`, and optionally `status = "planned"`. A planned unit may omit its files.
  A unit has at most one launchd job. A ready unit without a job is a command-line tool and is always installed.
- `[[unit.file]]` has `dest`, `owner` (default `root:wheel`), `mode`, and `build`:
  - `copy`
  - `cc`: `xcrun clang -arch arm64|arm64e -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror`, with `cflags` and `frameworks`. The
    output is named as `dest`, because the linker's ad hoc signature names the file and so enters the CDHash.
  - `script`: a command and its `output`, with the `inputs` its stamp covers. `piano-rotated` builds through
    `tooling/k27/build-piano-rotated.sh`, which runs PianoAuto's host tests first.
  - `trust` (default true) puts a Mach-O's CDHash into the trust cache. A fat Mach-O (`arch = "arm64e+arm64"`) has no single
    CDHash: every slice's is derived from the staged file (`macho_cdhash` per slice) and cached, so a re-sign of either slice
    moves the cache's hash with it, never a carried pin from a previous line.

`stage.py` refuses each of these, and every refusal is host-tested:

- a destination outside `/Library/LaunchDaemons`, `/Library/LaunchAgents`, `/usr/local/bin`, `/usr/local/libexec`,
  `/usr/local/share/piano/wallpaper` (data files only, since 2026-11-12) and a Metal plugin bundle's files (`--gpu-bundle`);
- a mode writable by group or others;
- a job file that is not `<Label>.plist` root:wheel 0644 (launchd refuses any other);
- two jobs in one unit, or `default_on = false` without a job;
- a duplicate destination, an unknown key, a missing source;
- a job whose program the manifest does not install, or that names a `/usr/local` path the manifest does not install;
- `Disabled` written by hand in a job file;
- a build output that is not a Mach-O, or a trusted fat Mach-O whose slices are not each signed thin Mach-Os (a fat file is
  trusted per slice, never as a whole).

## 3. Staging into the seed: `tooling/userland/stage.py`

```sh
python3 tooling/userland/stage.py --plan            # the manifest, checked, as a table
python3 tooling/userland/stage.py                   # out/turnip-a830/stage/{scratch-data.img,kernel.macho.trustcache} -> out/userland/stage
python3 tooling/userland/stage.py --off piano-pmset-defaults   # one build with a unit's job off (or --on); the record says so
```

What a run does:

1. **Builds** each file. A build is skipped when its stamp is unchanged: its sources' bytes, its command, and the toolchain
   (`clang --version`, the SDK path and version, `ld -v`). The builds are reproducible anyway: verified, with `pianousb-shell`,
   `piano-torch` and `piano-rotated` built 2-4 times to byte-identical files. ld's `__objc_stubs` ordering, which
   `build-turnip-a830.sh` works around, did not show in `piano-rotated`'s four links.
2. **Checks** each launchd job against the manifest (section 2). For a unit that is off in this build, it writes its plist with
   `Disabled = true`.
3. **Renders** the staging directory: `install.sh`, `manifest.tsv` (one line per file: unit, kind, on, mode, owner, group,
   sha256, staged path, destination, label), `SHA256SUMS`, and `files/<unit>/<name>`.
4. **Trust cache**: the input trust cache plus the missing CDHashes. A full 40-module cache merges those hashes into the reproducible Piano release module. This is
   `stage-soft-metal.py`'s `trust_bundle`. CDHashes already present are not added again.
5. **Seed**: `stage-soft-metal.py`'s mechanics, imported and not changed. `build-native-image.sh`'s stamp hashes that script, so
   editing it would restage the Turnip seed, which means a new identity. The steps:
   - unpack the DBRDISK1 seed to a sparse raw file in the output directory;
   - `hdiutil attach -nomount`, then `diskutil mount` the volume named Data (no sudo: ownership is ignored, so files are stored
     as uid/gid 99 with their modes);
   - make the staging directory exactly the rendered tree (stale files are removed);
   - add the boot command;
   - unmount, detach, and pack again.
6. **The boot job**: the seed's one boot job (`stage-soft-metal.py` `BOOT_JOB`, which runs `settime.sh`) is rewritten in place,
   so it keeps its owner. `sh /private/var/piano/userland/install.sh --boot` goes right after `settime.sh`, once. Commands
   already there stay after it: a `--log-errors` loop never ends, so a command appended at the end would never run.
7. **Writes** `userland.json` (inputs, every file with its sha256 and CDHash, outputs, identities) and `stamp`.

Idempotent:

- The staging stamp covers the input seed's and trust cache's sha256, every staged file's sha256 and mode, the boot command, and
  `FORMAT`. When it is unchanged, the outputs are left byte for byte as they were, and the seed keeps its identity
  (host-tested).
- A restage always starts from the input seed. Its result has the same files, the same trust cache and the command once.
- The input seed and trust cache are only read, and `--out` over them is refused.

### The NPU DSP runtime: unit `piano-npu-dsp` (2026-12-11; host-tested, not run on the tablet)

PianoFastrpc boots the CDSP's unsigned PD from the device's own `dsp_a` files (`drivers/cdsp.md`). The stock OS3 `dsp_a` is no
FAT volume, so on a mounted system the driver opens them from a directory instead: the one `piano-fastrpc-libdir` names
(default `/usr/lib/npu-dsp`), and when that answers `ENOENT`, `/private/var/piano/npu-dsp`. This step fills the second one. It
is not a manifest unit: the files are not redistributable and never enter this repository.

- **Source**: the Ubuntu port's `firmware/npu` (`xiaomipad-8pro-mainline`: `source.json` and the stock `dsp_a` set) on the
  build Mac. `--npu-runtime DIR` names it (`PIANO_NPU_RUNTIME=DIR` for scripts that run `stage.py`). Given nothing, the first of
  the clone next to this checkout and `$HOME/Downloads/XiaomiPad8Pro-Ubuntu/xiaomipad-8pro-mainline/firmware/npu` that exists
  is used. `--no-npu-runtime` (or `PIANO_NPU_RUNTIME=off`) leaves the step out.
- **Checks**: `source.json` is schema 1; every file it lists is a regular file with the size and the sha256 it records
  (`fastrpc_shell_3`, the signed shell, is checked and not staged) at the device path `dsp_a:/cdsp/<name>`.
- **Stages**: `fastrpc_shell_unsigned_3`, `libc++.so.1` and `libc++abi.so.1`, root:wheel 0644, under
  `/private/var/piano/npu-dsp` (6,268,812 bytes for the OS3.0.303.0.WPYCNXM set). The record (`userland.json`, `live.json`)
  carries `npu_runtime`: the stock build and the three sha256s.
- **A later layer**: a build on a host without that directory has no such unit, and `install.sh --live` removes what its
  receipt holds and the new manifest lacks. `--carry` refuses to do that silently: `--carry-unit piano-npu-dsp` carries the
  installed rows byte for byte, `--drop piano-npu-dsp` removes them on purpose.

The `piano-ane-helper` unit builds and installs the DSP skeleton `libpiano_npu_skel.so` in `/private/var/piano/npu-dsp`,
while `piano-fastrpc-tools` builds `/usr/local/lib/libcdsprpc.dylib` (`libcdsprpc.so` symlink), the six Qualcomm BSD-3 headers and `fastrpc_import.h` in
`/usr/local/include/piano-fastrpc/`, and diagnostics in `/usr/local/libexec/piano-fastrpc/`, alongside `/usr/local/lib/piano-dsp` (`root:admin 0775`) for third-party / [DirectInfer](directmetal-directinfer.md) DSP libraries.
See [ANE](drivers/ane.md) and [CDSP](drivers/cdsp.md) for the service layout.

Host tests: `test-stage.py` part 7c (a stand-in set made in the test's temporary directory; the real bytes are never read).

### The Face ID add-on: unit `recognizeme` (2026-12-27; host-tested, not installed by a layer yet)

RecognizeMe-piano is a separate project: its source is GPL-3.0-only and its two models are for non-commercial research only. None of
its files enter this repository. An owner builds it elsewhere and names the result; without that, nothing changes.

- **Source**: `--recognizeme-dir DIR` or `PIANO_RECOGNIZEME_DIR=DIR`, a directory outside this repository with `RecognizeMe.app`,
  `RecognizeMe.prefPane` and `ryo.RecognizeMe.agent.plist`. Both bundles must pass `codesign --verify --deep --strict`.
- **Stages**: `/Applications/RecognizeMe.app`, `/Library/PreferencePanes/RecognizeMe.prefPane` and the Aqua agent in
  `/Library/LaunchAgents`, root:wheel. macOS announces that agent once and lists it in Login Items.
- **Trust**: the CDHash of every Mach-O, nested frameworks and XPC services included, goes into the trust cache, except the app's
  main executable, which is recorded as `untrusted_cdhashes`. A trusted one is a platform binary, and `tccd` then refuses its Camera
  prompt (`Platform binary prompting is 'Deny'`, measured on pad2). `PianoCameraCapture` has the same rule.
- **Links**: a framework's own relative links are kept. `install.sh` takes a relative target only there, and only without `..`.
- **A later layer** needs the same option, `--carry-unit recognizeme` or `--drop recognizeme`.

`piano-camera-default --set-front` chooses the front camera for `ryo.RecognizeMe` too; the login step only sets the default. Host tests: `test-stage.py` part 7d, on a synthetic app.

### Historical staging measurements (2026-11-11)

Measured on a copy of `out/turnip-a830/stage` (23:29, 12 s):

- input identity `8f3331104e03c970`, output `2b6eb91fab2d8a9f`;
- 9 files;
- 3 CDHashes added: pianousb-shell `83876bc9…`, piano-rotated `c401d51b…`, piano-torch `f386f217…`;
- trust cache 5 → 6 modules;
- the boot job: `sleep 0; sh /private/var/settime.sh; sh /private/var/piano/userland/install.sh --boot`.

The second run printed `up to date ... seed identity 2b6eb91fab2d8a9f unchanged`.

The trust cache modules:

| Fact | State | Source |
|---|---|---|
| The boot loads the payload's trust cache modules from the device tree's `chosen/memory-map` `TrustCache` range. Module 0 is static (a failure panics), module 1 the second static, the others engineering (only when the runtime allows them) | verified (source) | k27 `bsd/kern/kern_trustcache.c` `load_static_trust_cache` |
| On piano every module loads: `attempting to load 5 external trust cache modules`, `loaded external trust cache module: 0` … `4`, and never `skipping engineering trust cache module`, in 37 native boots | verified (logs) | `logs/native-runs/*/xnu-console.txt` |
| A sixth module (ours first, the Turnip module second, the OS's after) is therefore loaded the same way | inferred; needs-boot (U1) | — |

### GPU files and startup jobs in fresh seeds

Seed mode can place GPU bundle files at their final `/Library/GPUBundles` paths before packing. WindowServer may load Metal
before the independent boot installer runs; replacing the executable later with `install -S` leaves that process using its old
mapping. The staged and final copies share APFS extents, and `userland.json` lists these files under `seed_early_files`. A delta
bundle preserves omitted backend files. Other userland files still use the boot installer; live layers keep the existing rollback
behavior. The tablet's own installer (`tooling/installer/userland_seed.py`) puts every file and link of the package in place in a new
Data volume. The links matter as much: `/private/var/ngpu/addons/<name>.bundle/Contents/MacOS` holds nothing else, and without them
WindowServer finds no Metal device, waits 30 s and aborts until `install.sh --boot` reaches those rows, its last (W-464). The three startup plists, PianoHelper and the recovery shell are placed the same way, because launchd reads the plists
before any installer runs. The RAM image's final GPU path and trust cache must be verified together before submission.

## 3a. Background items and first login

**Every startup task is a child of one of two helpers** ([startup-jobs.md](startup-jobs.md)): no Login Items row, no banner. Piano
Monitor keeps one login item, its own menu-bar app; the first-login worker registers only that, and the bundle
has no agent any more. The text below describes the registrations of Step 87 and earlier.

Piano Monitor owns its menu-bar login item and the Aqua agents in its signed
`Contents/Library/LaunchAgents` directory. The system first-login job consumes
one request per account. The installer queues the factory owner and other local login
accounts at install or boot. When that account's GUI domain is ready,
the helper runs the bundle executable as the user. It registers the requested services
with Service Management and opens the menu-bar app once. Completion survives reboot.
A request whose registration or first open fails is moved from `pending/<uid>` to
`failed/<uid>`, a small file with the time, the exit code and the requested items, and
the job exits 0 after one `logger -t piano-first-login` line. launchd runs the job again
only for a new `pending/` entry, which the next install or boot writes, not every
`ThrottleInterval` (15 s) for good. `--check` keeps reporting that account as
`registration pending`, the line the installer waits for and then accepts as a warning.

A service that was never registered has no Background Task Management record, so its status reads
`notFound` (3), not `notRegistered` (0). The helper registers from either state, reads the status once
per item, and never unregisters a service that reads `notFound`.
Every bundled agent plist declares `AssociatedBundleIdentifiers` as exactly the app's
`CFBundleIdentifier`; the host guard checks all nine source plists and the copies in the built bundle.
Older images omitted that documented in-bundle association, so Service Management could refuse the
registration before BTM created a record and status stayed `notFound`. Every status and registration
attempt now writes a public unified-log line: `status <label>: <n>`, `register <label>: ok`, or
`register <label>: error <domain> <code>`. These lines distinguish a returned Service Management
error from a status that remains 3; the host fix still needs the tablet read-back before it is called
live-verified.
The app's **Launch at login** toggle controls the menu-bar item independently of the agents. Apple documents the per-user registration and subsequent launches in [SMAppService.register()](https://developer.apple.com/documentation/servicemanagement/smappservice/register%28%29).

The two loose jobs end in `-loginwindow`. Rotation and the cover-aware keyboard
need their own LoginWindow instances before a user's Service Management domain exists.
The other jobs require the user's preferences, Finder, wallpaper store, or login event.
The root keyboard feature setup and other boot policies use their existing system daemons.
A script job names its executable script directly when its shebang selects the required
interpreter. The retired Core Image experiment is bundled and off by default.

The boot and live installers also retire the checksummed loose Aqua wrappers
from the final14 overlay before queuing Service Management registration. A
loaded wrapper is identified by its launchd plist path so a bundled service
with the same label can keep running. Edited wrappers remain in place and
cause the installer check to report the conflict.
Before registration, the installer also retires a stale
`/Users/<console user>/Applications/PianoMonitor.app` only when its bundle identifier is ours. It moves
the copy to a dated, non-`.app`-suffixed backup under `/private/var/piano/` and records the original,
backup and exact restoring `mv` command in `retired-user-apps.tsv` in the installer state. Another
bundle at that path is left alone. `--check` reports our stale copy without moving it.

For an existing installation, prepare the complete replacement from its checksummed staging copy on the host:

```sh
python3 tooling/userland/login-items/prepare.py INSTALLED-STAGING OUTPUT --installed-trust INSTALLED-TRUSTCACHE
```

For a release carried forward as an overlay, prepare the login layer from the composed
stage. Replacing `install.sh` alone leaves the old launch-agent rows in the manifest
and omits the first-login job. The prepared stage drops those rows, adds the typed
first-login and LoginWindow jobs, and uses the existing sealed Monitor bundle when
it matches the release's resources. The output manifest keeps the installed login profile.

In the transferred OUTPUT directory run `sudo sh live-apply-item.sh` or
`sudo sh live-revert-item.sh`. Both use the install lock, verify the staging identity,
and finish with the installer check. Keep the saved `userland.btm-before` directory.
Revert needs the GUI domain of each account already enrolled. It restores the prior
manifest and payloads. For the kext12 overlay it also teaches the prior installer's
path validator to accept the four released job aliases. For a packaged update the
stager adds the rebuilt Monitor CDHash to the existing release trust module when
the ESP already has 40 modules.

Desktop stages require Piano Monitor, Piano Tablet Settings and the legacy Piano Tablet preference pane.
The host verifies each assembled bundle and checks every executable slice against the paired trust cache.
Changing an embedded Monitor plist with `--carry-file` reseals the app and adds the new CDHash to the cache.
To verify a live archive before using it, run
`tooling/userland/stage.py --verify-desktop-archive ARCHIVE --trust KERNEL_TRUSTCACHE`
with the cache for the intended boot. If staging added CDHashes, boot the paired cache before applying the live update.

A live install processes the login queue immediately for accounts with an Aqua session. A new or updated
bundle opens in that session when launch at login is enabled, and an already running instance reloads.
The worker records the bundle it applied and leaves pending requests for accounts that have yet to log in.

## 4. The seed identity and the Data store (`data-store.md`)

Every restage makes a new seed identity, because APFS writes times and transaction ids. `stage.py` prints what that means:

| The tablet's store | An ESP or RAM image with `out/userland/stage`'s seed |
|---|---|
| the installed seed's, not flattened (2026-11-14: `9bd6f902…`, 200 GiB over `linux_data`, LBA 71859642, 52430401 blocks) | **kept untouched, Data volatile**. The installer installs everything at every boot, and it is all gone at the next. `build-esp.py --replace-data <8 hex>` starts the store over from this seed and **drops the owner's Data changes** |
| flattened (self-contained) | resumed. The seed is **not read**: none of these files reach Data. Use the live update (section 7) |
| blank, `data-store-replace`, `sheng-data-reset` | a new store from this seed: everything installed at its first boot, then kept |
| RAM test images (`build-ram-images.py`: another seed → `data-persist=0`) | volatile Data with the files, the store untouched: the tablet tests of section 9 |

So **the seed path serves test images and fresh stores**. The owner's existing Data gets the userland through the live update
(section 7). That update keeps the installed seed, or comes after a flatten. `build-esp.py` and `build-ram-images.py` still
refuse `data-persist=2` for a seed of another size (`data-store.md` §8). The 64 MiB test seed prints that note.

## 5. The installer on the tablet: `install.sh`

The boot job runs `sh /private/var/piano/userland/install.sh --boot` as root, at every boot from such a seed. A live update runs
the same script with `--live`, and `--check` changes nothing.

- **Files**: a staged file whose sha256 is not the manifest's (a torn copy) is not installed, and the run fails. A file is
  replaced only when its bytes differ, by `install -S`: a new file renamed over the old one, so a running program keeps its
  pages. Owner and mode are set as the manifest says, also on an unchanged file. A missing `/usr/local/bin` or
  `/usr/local/libexec` is made root:wheel 0755.
- **Jobs**:
  - A job that is on is loaded (`launchctl bootstrap system`; agents into the console user's `gui/<uid>`) when it is not loaded.
  - A loaded job whose files changed is restarted: `kickstart -k`, or bootout and bootstrap when its plist changed. A job that
    has just become off is booted out.
  - A job that is off has `Disabled` in its plist and is never loaded by the installer.
  - With nobody logged in, an agent waits for the next login window or login. Installed before loginwindow starts, the
    login-window session takes it.
- **The owner decides**:
  - `launchctl disable system/<label>` (kept in launchd's override database on Data) makes launchd refuse the installer's
    bootstrap. The installer leaves the job off and says so.
  - `launchctl enable system/<label>` (an agent: `gui/<uid>/<label>`) turns an off job on for good. The override wins over the
    plist's `Disabled`.
  - Verified on macOS 26.6 with a test agent: a plist with `Disabled` is refused by `launchctl bootstrap` and never loaded;
    without it, it loads. The override's precedence is stock launchd behaviour, needs-boot (U9).
- **Historical job experiments (2026-11-12).** The desktop test images recorded launchd overrides in a copy of the seed,
  including an `audiomxd` override in the `quiet` image. The historical record also compares those overrides with the
  kernel's deny-exec path and its respawn retries. The temporarily restored `piano-lw-quiet` job holds `audiomxd` only at the
  login window (section 1). [Desktop bring-up](attended-desktop.md#2-changes-2026-11-12-this-branch) · [Support status](STATUS.md)
- **Removal**: `/private/var/db/piano-userland/receipt.tsv` lists what the installer put in place. A file the manifest no longer
  has is removed, its job booted out, when it is unchanged since. Anything else is left (host-tested).
- **Files it did not put there** (2026-11-12, for the system layer of `data-store.md` §9): before the installer first takes over
  a file that is in place but not in its receipt (the base seed's Metal plugin, an owner's file), whether it replaces it or adopts
  the same bytes, it copies it to `/private/var/db/piano-userland/prev/<path>`. It never replaces that copy. When the manifest drops
  the file, the copy goes back instead of the file being removed. A file whose copy cannot be made is not taken over (host-tested).
- **SIGHUP is ignored**. Through the USB root shell, a restart of `pianousb-shell` ends that shell but not the installer, and
  the receipt is written before any job is touched.
- **Lines** go to stdout, which is the kernel log with `stderr-log=1`: `fd1: pid N sh: piano-userland: ...`. They also go to
  the system log (`logger -t piano-userland`) and to `/private/var/db/piano-userland/last.txt`.

## 6. The pmset defaults (`piano-pmset-defaults`)

PianoHelper runs this once per boot. The AC defaults are `sleep 0 displaysleep 15`
(no idle system sleep, display off after 15 minutes). On battery it writes one value, once per Data volume:
`powernap 0`. With Power Nap on, powerd plans an AppRefresh wake every 15 to 18 minutes for a tablet asleep on battery
([sleep-wake-audit.md](drivers/sleep-wake-audit.md), "A night on battery"). A 1 in powerd's files is no sign
of a choice: System Settings writes macOS's defaults for the battery along with any other value. Afterwards the owner's choice stands:
`sudo pmset -b powernap 1` switches it back on for good. No other battery setting is written.
Older battery records describe applied values and cannot restore earlier choices; where there is one, nothing is seeded.

`/private/var/db/piano-userland/pmset-defaults` records `battery applied powernap 0` and
`ac applied sleep 0 displaysleep 15` (or `ac skipped ...`), plus the preferences hash after a write. A settled run writes
nothing. An update writes only changed AC timers.

- **Already set by the owner**: the AC dictionary in `/Library/Preferences/com.apple.PowerManagement*.plist` holds a
  `System Sleep Timer` or `Display Sleep Timer` other than the value this script wrote for it. Such a source is never touched,
  then or later. That includes a change the owner makes after a partial run (host-tested).
  Verified on a Mac (macOS 26.6): powerd keeps the settings in those files, with exactly those key names per source.
- **Missing AC profile**. The helper tries again at the next boot. Battery publication and physical charger
  attachment are separate from availability of an AC preference in `pmset -g custom`.
- **A key not listed for the source** is left out and named. Applying each key on its own means one unsupported key cannot fail
  the rest; a key pmset refuses is left out of the state line and tried again at the next boot.
- The daily line arms the cover and power-key sleep policy. Suspend-to-idle, timer wake and simulated lid and power-key
  events passed in RAM qualification. The physical cover and key actions remain on the attended checklist.
  [Sleep status](STATUS.md) · [RAM qualification](results-2026-11-27.md#ram-qualification)

## 6a. Keep awake on the debug link (`piano-keepawake`, 2026-11-29)

A root LaunchDaemon (`RunAtLoad`, restarted on failure). It holds `PreventUserIdleSystemSleep` only while all three conditions hold:

- **External power.** `IOPSGetProvidingPowerSourceType` answers `AC Power`. `Battery Power`, `UPS Power`, or no answer from powerd
  counts as no external power.
- **The USB debug link.** `PianoUsbNet`'s `IOLinkStatus` (the standard `IONetworkController` property) is valid and active.
  `PianoUsbNet` is the provider of the Ethernet interface that `piano-usb-net=1` publishes. The link comes up when the Mac selects
  the NCM data interface. It goes down at a disconnect, a bus reset, or when the Mac leaves the interface. A charger or a boot
  without `piano-usb-net` counts as no link.
- **A debug session (2026-12-27).** A Mac brings the link up by itself, so the link alone only says that the tablet is plugged into
  one. A session (`DebugSession.h`) is an established TCP connection on the link's addresses, at least 8 unicast packets in within
  10 s (a command shorter than the check period), or input or output on the USB console's terminal. It lasts 30 min after the last
  of these, and from the moment the cable or the power comes. A sign that cannot be read counts as seen.

Otherwise it holds nothing, so macOS's own idle sleep applies, by the owner's timers (`piano-pmset-defaults` seeds only the idle
timers on external power; a timer the owner set there now counts on a Mac's cable as well).
`PreventUserIdleSystemSleep` only stops idle sleep. The cover, the power key and `pmset sleepnow` still put the tablet to sleep,
and the assertion has no effect in dark wake (IOPMLib.h). It never takes `PreventSystemSleep`, which keeps a requested sleep in
dark wake on AC. The daemon evaluates at start, on every IOPS power-source notification and every 10 s.

Two files change the rule. Neither is installed by the unit:

| File | Effect |
|---|---|
| `/private/var/piano/keepawake.force` | the four assertions of `caffeinate -dims`, always, on battery too (the old behaviour; `pmset sleepnow` on AC then stays in dark wake) |
| `/private/var/piano/keepawake.display` | adds `PreventUserIdleDisplaySleep` while a debug session holds, for example for a webcam-watched session |

It replaces a job installed by hand on 2026-11-17 and never in the manifest:
`/Library/LaunchDaemons/com.unixnu.piano.keepawake.plist`, running `/usr/bin/caffeinate -dims` with `RunAtLoad` and `KeepAlive`.
After its own first evaluation, so a debug session keeps an assertion throughout, the daemon retires that job once:

1. It checks that the file is that job: a regular file of at most 64 KiB whose `Label` is `com.unixnu.piano.keepawake` and whose
   program is `/usr/bin/caffeinate`. Anything else is left alone and logged.
2. It copies the file to `/private/var/db/piano-keepawake/legacy/com.unixnu.piano.keepawake.plist` and reads the copy back.
3. It runs `launchctl bootout system/com.unixnu.piano.keepawake`, then checks that `launchctl print` fails. If the job is still
   loaded, the file stays and the daemon retries every 60 s.
4. It removes the file and adds a line to `/private/var/db/piano-keepawake/legacy.txt`. With that line there, a job file that is back
   is the owner's and stays.

State: `/private/var/db/piano-keepawake/status` (`power=`, `usb_link=`, `session=`, `mode=`, `held=`, `legacy=`), rewritten on every change.
`piano-keepawake --check` prints the inputs, the decision, the old job's state and that file, and changes nothing. Lines go to the
system log (`log show --predicate 'process == "piano-keepawake"'`). Host tests:
[`tests/run-keepawake-host.sh`](../tooling/native/piano-keepawake/tests/run-keepawake-host.sh) cover the rule for every
combination of inputs and the legacy retirement against a `launchctl` stand-in. They also run the daemon with simulated power
and link states and real IOPM assertions, checked in `pmset -g assertions`.

## 6b. Cover and power-button choices (`piano-power-settings`, 2026-11-29; host-tested, not run on the tablet)

Source `tooling/native/piano-power-settings/`; the policy is `docs/policy.md` section 13.

| Piece | What it does |
|---|---|
| `piano-power-settings --run` (root LaunchDaemon, RunAtLoad, KeepAlive, Mach service `com.unixnu.piano.power-settings`) | Reads `/Library/Preferences/com.unixnu.piano.plist` at start and when it changes (a vnode watch and the `com.unixnu.piano.power-settings.changed` notification; a once-a-minute retry only while PianoPolicy's sysctls are missing), writes `machdep.piano_policy_lid_sleep_batt` and `_powerkey_action` when they differ, and serves PianoPolicy's display-off requests (`pmset displaysleepnow`, then `machdep.piano_policy_display_sleep_served`). A choice the plist does not hold is not imposed: the cover sysctl and the brightness mode stay as the boot arguments, the driver or a tool left them (their own defaults: battery sleep, automatic); only the power key's default (display off) is written. An invalid value counts as no choice, logged |
| Mach service (XPC, `get` and `set KEY VALUE`) | Peers with euid 0 or in the admin group only; unknown keys, values and operations are refused with a message; `set` writes its one key into the plist atomically (everything else kept, root:wheel 0644) and applies at once. The UI never writes the plist or a sysctl |
| `piano-power-settings --check` / `--get` / `--set KEY VALUE` | read-only check of plist, effective settings, sysctls (exit 1 on a mismatch) and counters; the settings; set (root) |
| Piano Monitor > 所有设置 > 合盖与电源键, 电池与性能, 显示与手电筒 (English: All Settings > Cover & Power Key, Battery & Speed, Display & Flashlight) | The settings view. It talks only to the daemon's Mach service, never writes the plist or a sysctl directly |

Host tests: `tooling/native/piano-power-settings/tests/run-power-settings-host.sh` (model and plist, the installed build, the daemon as a launchd
job of the test user with sysctl and pmset stand-ins: defaults, hand edits, bad values, retries, the service, a refused peer, the counter,
SIGTERM).

## 6c. Spotlight indexing on by default (`piano-spotlight-index`, 2026-12-02; host-tested, not run on the tablet yet)

Source `tooling/userland/piano-spotlight-index.sh`, job `com.unixnu.piano-spotlight-index` (LaunchDaemon, one run a boot).
The VM-era seed staging (`stage-piano.sh --disable-job`, an input artifact, not this repository) put `com.apple.metadata.mds`,
`.index` and `.scan` into the seed's launchd override database, so no indexer ever runs and `mdutil -s /` reports
"Indexing disabled." (boot-time.md section 4; the 2026-11-29 results). This unit is the first-boot undo, and since 2026-12-09 it is only
that:

1. `launchctl enable system/<label>` for the three indexer labels — this clears the seed's disable in the override database
   (a persistent write, the same mechanism the seed used, in the opposite direction; the unit never issues a `disable`), then
2. `launchctl bootstrap system <job file>` for one whose job file exists in `/System/Library/LaunchDaemons` and which launchd
   has not loaded (a missing job file is skipped with a log line).

**It writes nothing else (defaults audit rows A20 and B1, 2026-12-09).** Until then a third step ran `mdutil -i on` for each of `/`
and `/System/Volumes/Data` whose `mdutil -s` did not say "Indexing enabled", at every boot on AC. That turned the owner's own
`mdutil -i off` back on at the next boot (System Settings' Spotlight switch writes the same flag), and a battery boot left the
still-off volumes in `/private/var/db/piano-userland/spotlight-index/init.deferred` for the next AC run or the battery saver.
Whether a volume is indexed is macOS's and the owner's: on a system the earlier unit already turned on, the flag stays as it is;
on a fresh Data store it is whatever macOS and the seed leave. A deferred-init marker of an earlier version is dropped at the
unit's next run, never acted on.

The remaining two steps are the image's undo, not a setting: once the seed no longer disables the indexers (the seed is an input
artifact, not this repository) the unit becomes a one-shot migration and retires. Its kill switch is
`/private/var/db/piano-userland/spotlight-index/off`. Use `--status` to read its state (`mdutil -s` of both volumes is a read there).
Host tests in `tooling/userland/test-spotlight-index.py`: the seed's state on AC (the jobs enabled and loaded, no `mdutil -i`),
idempotence, the owner's `mdutil -i off` on both volumes standing across boot runs on AC and on battery, an indexing volume never
turned off, a missing job file, `--status`, the kill switch, the stale deferred-init marker, and the limits — never a disable,
never `mdutil -i` (on or off), never a read of the power source.

The `piano-spotlight-scope` first-boot job locates the boot plist under
`/private/var/db/Spotlight-V100/CopiedVolumes/<root volume UUID>/` and the Data plist under
`/System/Volumes/Data/.Spotlight-V100/`. The boot store covers `/System/Applications`. The Data store
covers `/Applications` and owner homes. The 04:49 device 2 capture supplies both complete test fixtures.
Apply checks both plists against their captured layouts, including the volume roles, default configuration
type, and UUID-keyed store with its root path and read/write policy. It appends missing absolute paths to
each top-level `Exclusions` array. Existing privacy entries keep their order. Both original files are saved
in one snapshot under `/private/var/piano/live-backups`. A completed snapshot ends first-boot edits,
including after a manual revert.

Both captured `ConfigurationModificationVersion` strings identify the OS build. Each
`ConfigurationModificationDate` matches the corresponding store's `PolicyDate` for `mdutil`.
The `mdutil(1)` manual and Apple's Search Privacy instructions give no rule for updating those keys
on a direct edit. Apply preserves their bytes. [Apple’s Search Privacy guide](https://support.apple.com/en-ie/guide/mac-help/mchl1bb43b84/27/mac/27)

For manual use, keep `live-apply-item.sh`, `live-revert-item.sh` and `piano-spotlight-plist.pl`
together. The editor uses the system Perl and its `XML::Parser` module. Save the snapshot path on the
last line of a successful apply. On the first live run, read both arrays immediately and again after
the next mds rewrite, using `plutil -extract Exclusions json -o - "$plist"` as root for each file.
The boot array should retain `/Users`, `/Applications`, `/private/var`, `/Volumes`, `/System/Volumes/Data`,
`/private/var/ngpu` and `/private/var/piano`. Data should retain `/private/var`, `/.Spotlight-V100`
and `/.fseventsd`. Both should still include any previously private paths.

## 6d. The safe desktop-UX daemons (`piano-desktop-ux`, 2026-12-02; host-tested, not run on the tablet yet)

Source `tooling/userland/piano-desktop-ux.sh`, job `com.unixnu.piano-desktop-ux` (LaunchDaemon, one run a boot). The 2026-12-02
Apple-ecosystem audit (Gates 5/6) found that none of the five desktop-UX jobs below was ever *disabled by our policy* — the
boot-quiet buckets do not list them, `install.sh` does not turn them off, no `k27-deny-exec` default names them — they were
simply unlaunched on piano. The unit gives them the stock-Mac treatment, once per boot: `launchctl bootstrap` for a job whose job
file exists and which launchd has not loaded. The GUI agents belong to the account (uid 501, `PIANO_DESKTOP_UX_UID` overrides):
launchd loads them at its login, and the unit only when that GUI domain already exists. The job files carry no `Disabled` key, so a
label in launchd's disabled list was switched off by somebody (`launchctl disable`): it stays off and unloaded. Until 2026-12-27 every
boot ran `launchctl enable` for the five labels, which undid such a choice. A missing job file is skipped with a log line. Each entry in the unit names its
launchd label and its plist file separately (`label:plist-stem`), so print addresses the label and bootstrap the exact
plist path even where the two differ (WindowManager; the 2026-12-02 Codex pass also moved Game Mode's agent to the gui domain
where it lives).

| Label (domain) | Plist file | What it serves |
|---|---|---|
| `com.apple.GameController.gamecontrollerd` (system) | `com.apple.GameController.gamecontrollerd.plist` | USB/BT gamepads (`GCController`); BT pads wait for Bluetooth bring-up |
| `com.apple.GamePolicyAgent` (gui/501) | `com.apple.GamePolicyAgent.plist` | Game Mode (a gui LaunchAgent, not a system daemon) |
| `com.apple.WindowManager.agent` (gui/501) | `com.apple.WindowManager.plist` | Stage Manager / Spaces (the live label and the plist file name differ) |
| `com.apple.usernoted` (gui/501) | `com.apple.usernoted.plist` | Notification Center |
| `com.apple.chronod` (gui/501) | `com.apple.chronod.plist` | Focus modes and the widgets core (owner policy keeps it on, like weatherd) |

All five are event-driven user-facing services with no idle timer of their own. The genuinely noisy, broken or useless jobs keep
their suppression, before and after: `passd` (piano-passd-policy), `mobileactivationd` (force-enabled bootout), the labels the boot
quiet policy still holds. Battery history uses the stock power log services.
Fresh desktop seeds drop inherited disables for `com.apple.PerfPowerServices` and
`com.apple.PerfPowerServicesExtended`. On retained Data, PianoHelper runs `piano-battery-history`
once to retire the old desktop set or the disabled pair. An isolated disable stays in place.
The receipt in `/private/var/db/piano-userland/battery-history/restored` lists the released
labels. Later launchd choices stand. The boot-quiet test now pins all five labels
(and the three Spotlight indexers) in its must-keep set, so a future policy edit that plans one fails the host tests.
Kill switch: `/private/var/db/piano-userland/desktop-ux/off`; `--status` reads without changing anything. Host tests:
`tooling/userland/test-desktop-ux.py` (stub `launchctl`: the fresh run with and without a GUI session, idempotence, a missing job
file, another uid, `--status`, a disabled job, the kill switch, and the limits — never an enable, disable or bootout) and
`tests/desktop4/run-desktop4-host.sh`.

## 7. Live update

The installed line has used both ESP-only and layer updates. An ESP-only update leaves the layer in place. Use the
daily rollback guidance when an update also changes Data-side files or requires new CDHashes.
[November 26 results](results-2026-11-26.md) · [Daily update and rollback](install-esp-v3.md#daily-update-and-rollback)

### 7.1 What can change without a reboot

| Fact | State | Source |
|---|---|---|
| The static and engineering trust cache modules are read once, at boot, from the payload's range in the device tree (§3) | verified (source) | `kern_trustcache.c` `load_static_trust_cache` |
| A trust cache loaded at run time must be an Image4 object (payload and manifest), validated by AppleImage4 through AMFI's `TrustCache.load`. The static, engineering and legacy types are refused at run time; the typed ones also need the caller's `com.apple.private.pmap.load-trust-cache` entitlement; no trust cache is ever unloaded (`xnu_unload_trust_cache`: not supported) | verified (source) | `load_trust_cache_with_type`, `xnu_load_trust_cache` |
| A bare module (`load_legacy_trust_cache`) is accepted only where the runtime allows legacy caches, which is bridgeOS | verified (source) | `trust_cache_runtime_init`, `XNU_HAS_LEGACY_TRUST_CACHE_LOADING` |
| `sysctl security.codesigning.trustcaches.{num_static,num_engineering,num_loadable}` count them | verified (source) | the same file |
| The kernel reports `AMFI: developer mode is force enabled on this platform` | verified (logs) | native runs |
| Ad hoc signed code outside the trust cache runs on stock macOS (every self-built tool does); natively, on this AMFI configuration | needs-boot (L1) | — |

So **no CDHash can be added to the running kernel** without an Apple-signed Image4 payload or a kernel change (the collection is
not changed here). What a live update can do:

| Change | Live (no reboot) |
|---|---|
| scripts and job files (no CDHash: the policy agent, the pmset defaults, every plist) | yes |
| a Mach-O whose CDHash the boot's trust cache already has (unchanged, or trusted ahead by an ESP) | yes |
| a Mach-O with a new CDHash | only if L1 shows untrusted ad hoc code runs. Then it runs as ordinary (non-platform) code, which is enough for these tools but not for code loaded into a platform process, such as the Metal plugin. Otherwise: **a new ESP with a trust cache that has it, and a reboot** |

The ESP step keeps the seed identity rules. The trust cache is its own payload file (`EFI/UniXNU/Payloads/kernel.macho.trustcache`).
An ESP can therefore change it and keep the **installed seed**: the same identity, so the store resumes and the owner's Data is
kept. `stage.py --live` writes exactly that trust cache: the installed one plus a module of the new CDHashes. It is a superset,
so `build-esp.py`'s missing-CDHash check (`data-store.md` §4) stays quiet. After a flatten, any seed may go with it.

### 7.2 The bundle: `stage.py --live DIR [--installed-trust FILE] [--gpu-bundle BUNDLE]`

The same build and staging tree as section 3, without a seed. `--gpu-bundle out/turnip-a830/pure-direct/NativeAdrenoMetal6.bundle` adds the Metal
plugin as one more unit, `gpu-nativeadrenometal6`, with every file of the bundle at `/Library/GPUBundles/NativeAdrenoMetal6.bundle/...`,
root:wheel, its Mach-Os trusted. That is the system layer of `data-store.md` §9. `live.json` records the sha256 of the trust cache it
was made against, which `build-esp.py --layer DIR` checks.

**Carried addons (`--carry STAGING`, 2026-11-29).** Some installed units are not built from `configs/userland.toml`: the Metal
plugin in its app2 layout (`gpu-nativeadrenometal`), the signed camera apps (`piano-camera-apps`), the `PianoMicNS` HAL plug-in
(`audio-pianomicns`) and the v13.1 diagnostics (`piano-v131-diagnostics`). The Bluetooth runtime of earlier kits
(`piano-bluetooth-path1`) is retired: a layer never carries it, and `install.sh --live` removes it. The manifest lists them as `addons`. A layer without them
makes `install.sh --live` remove them, since they are in its receipt but not in the new manifest. The v10 daily update did that, and
they were restored by hand. `--live` therefore refuses a manifest with `addons` unless it gets `--carry` or an explicit `--no-carry`.
`--carry` takes a copy of the installed `/private/var/piano/userland`, checks it against its `SHA256SUMS` and copies each addon's
manifest rows and staged files unchanged. `install.sh` then finds the same bytes in place and writes nothing. Any other installed unit
that the plan lacks is refused unless `--drop UNIT` names it. A plan unit with an addon's name, such as `PIANO_CAMERA_PACKAGE`'s
`piano-camera-apps`, replaces the carried rows. Carried Mach-Os keep their installed trust: their CDHashes are recorded in `live.json`
and never added. `--carry-unit UNIT` carries one more installed unit. `--exclude UNIT` leaves a manifest unit out of the build.
Host tests: `test-stage.py` part 7b.

- `DIR/staging/`;
- `DIR/userland-update.tar`: deterministic, root:wheel, time 0, the same bytes on every run (host-tested);
- `DIR/apply-update.sh`;
- `DIR/live.json`.

The trust check compares each Mach-O's CDHash with the installed ESP's trust cache. That is `--installed-trust`, or the
`inputs.trust` of the ESP record that `PIANO_INSTALLED_SEED=<record>.json` names. Each one is listed as live, or as **NOT in the
installed trust cache**. When any is new, the command also writes `DIR/kernel.macho.trustcache` and prints the `build-esp.py`
line with the installed seed.

`apply-update.sh` runs on the tablet, as root. It:

1. checks the archive's sha256 (written into the script);
2. unpacks it to `/private/var/piano/userland.new` and verifies `SHA256SUMS`;
3. verifies the current staging directory, keeps it as `userland.prev` and moves the new one into place. Reapplying the same
   verified archive keeps `userland.prev`;
4. runs `install.sh --live` under `nohup`, detached, with its log in `/private/var/db/piano-userland/live.log`.

### 7.3 Transports

- **The USB network** (`piano-usb-net=1`, `drivers/usb-device-debug.md` §14): the preferred path for files. On the Mac,
  `python3 -m http.server 8000 --bind <the Mac's address on the link>` in `out/userland/live`. After macOS has been up for two
  minutes and `configd` has taken over the link, run on the tablet
  `curl -O http://<that address>:8000/userland-update.tar -O http://<that address>:8000/apply-update.sh`. Or scp, once Remote
  Login is on. Retry an interrupted transfer and verify the archive SHA-256 before proceeding.
- **The user pipe shell** (`piano-usb-shell=1`, `pianousb-shell`, `usb-console.py --port 1`): commands. Files go through it only
  as a base64 here-document in lines under the terminal's 1024-byte line limit. `usb-console.py` has no file mode yet, so this
  is still to build (section 7.6).

### 7.4 The procedure

The commands in steps 1–3 record the original 27.0.1 layer procedure. Use the current 27.3 ESP and install references for
the installed line. The ordering still applies when the layer requires new CDHashes.
[Daily update and rollback](install-esp-v3.md#daily-update-and-rollback) · [27.3 line](k273-line.md#current-line-2026-11-27)

1. Run `python3 tooling/userland/stage.py --live out/userland/live --installed-trust <the installed ESP's trust cache>`. That is
   the pinned base's, `"$(python3 tooling/persist/base-seed.py path trust)"` (`data-store.md` §9). Add `--gpu-bundle
   out/turnip-a830/pure-direct/NativeAdrenoMetal6.bundle` when the plugin changed.
2. If the report lists Mach-Os that are not in the installed trust cache, and L1 said untrusted code is refused:
   1. Build the ESP with `python3 tooling/persist/build-esp.py --profile daily --default macos --layer out/userland/live ...`
      (the daily profile takes the pinned base's seed; `--layer` its trust cache, which build-esp.py checks was made against
      the base's).
   2. Install it (`USING.md` §5) and reboot. The old files keep working (their modules are kept), and the new CDHashes are
      trusted from this boot on.
   3. Then go on to step 3. This order leaves no moment with an installed binary the kernel does not trust.
3. Transport (7.3), then on the tablet run `sudo sh apply-update.sh`, then `cat /private/var/db/piano-userland/live.log`, then
   `sudo sh /private/var/piano/userland/install.sh --check`.
4. Rollback: `cd /private/var/piano && sudo mv userland userland.bad && sudo mv userland.prev userland && sudo sh
   userland/install.sh --live`. To a kit from before the two startup helpers (Step 3.6.94 and earlier), first apply the predecessor
   with the current installer, from `/private/var/piano` (it moves the startup jobs back, docs/startup-jobs.md; they start at the
   next boot): `sudo env PIANO_USERLAND_STAGE=/private/var/piano/userland.prev sh userland/install.sh --live`. After it succeeds,
   move `userland` to `userland.bad` and `userland.prev` to `userland`. If the live apply is interrupted, repeat it before changing
   the stage paths. A release kit's `rollback-userland/PAD/apply-update.sh` does all of this.
   Files the bad update added are removed through the receipt. If restoring a saved original
   fails its SHA-256 check, the original and its receipt stay available for recovery. The first update has no
   `userland.prev`; it is undone by the empty layer instead: `python3 tooling/userland/stage.py --manifest
   configs/userland-none.toml --live out/layer-none` on the Mac, then its two files to the tablet and `sudo sh apply-update.sh` as
   in step 3. Its install.sh takes every unit out (jobs booted out, the files it installed removed when unchanged, every file it
   had taken over put back from `/private/var/db/piano-userland/prev/`), which gives the base's Metal plugin back byte for byte
   (host-tested: `test-stage.py` part 7).

**A plugin change takes effect at the next boot (measured on pad1, 2026-12-23 22:00).** A live replace of the Metal plugin
(`install -S` into `/private/var/ngpu/app-library`) is not visible through the bindfs view
`/System/Volumes/Preboot/Cryptexes/App/System/Library/Frameworks/NativeAdrenoMetal.bundle` until that view is remounted or the
tablet reboots: after the replace, `/private/var/ngpu/app-library` held the new file (`c727b8f4`) while the view still served the
old one (`466a9dcb`), and a kickstarted WindowServer then failed with "mapped file is not a platform binary" on the stale view
(its CDHash was not in the running trust cache). Never restart WindowServer to pick up a plugin; install it, then reboot.
Since W-563 the installer exchanges the whole folder, so the view keeps the complete old plugin until then
([startup-jobs.md](startup-jobs.md#the-graphics-driver-in-the-same-view-w-563)).

**The release's rollback apply-update.sh (host-tested).** It installs the archived files first and publishes their stage last, so a
cut on the way boots the current kit, which completes itself. The stage always ends equal to the files in place: after a failed
`install.sh --live` the installer runs once more, and if the archived files are still not all in place the stage stays and its own
files go back. The last line of `live.log` keeps its prefix `apply-update.sh: startup handoff complete` and adds the live status and the stage sum,
for example `(live: ok; files and stage both 6c49068a; ...)`. The script waits up to 300 s (`PIANO_USERLAND_LOCK_WAIT`) for an
install lock another install holds (the boot job's `install.sh --boot`), naming the holder, and only then stops with one line,
nothing changed. At a login window the console belongs to a system account (uid 88, `_windowserver`, when the compositor is not
up): `install.sh` treats any console uid below 501 as nobody logged in and defers the agents to the next login window or login
(`... nobody is logged in: the next login window or login loads it (deferred: console uid 88)`), never `gui/88`.

### 7.5 Historical first-install rehearsal (2026-11-12)

The early 27.0.1 profile lacked both USB transports and the installed shell. The rehearsal called for the owner to apply the
first layer from Terminal. The current daily build has the USB console, root shell and SSH over the cable. [Support status](STATUS.md)

1. Build an ESP with the installed seed, the trust cache of 7.4 step 2, and the daily profile's arguments plus
   `piano-usb-net=1`. It changes only arguments and the trust cache: the same seed, so no Data consequence. Or, without a new ESP,
   a RAM boot of the installed payload plus `piano-usb-net=1` with `PIANO_DATA_PERSIST=2` (`persistent-boot.md` §11.6).
2. After its boot, with the owner logged in, run in Terminal: `curl` the two files (7.3), then `sudo sh apply-update.sh`. The
   Mac can type the commands (`piano-input.py`, since the daily profile has `piano-usb-hid=1`). The owner types the password
   (`piano-input.py type --secret`).
3. From then on `pianousb-shell` is on Data. An ESP with `piano-usb-shell=1` gives the root shell for later updates, without
   the owner at the keyboard.

The alternative is a fresh Data from `out/userland/stage`'s seed (`build-esp.py --replace-data <installed 8 hex>`): everything is
installed at its first boot, and the owner's Data changes are lost. It is not recommended.

### 7.6 Historical transport work list (2026-11-12)

- A host step that pushes the bundle through the user pipe (`usb-console.py --port 1` with a file mode, and the here-document
  above), with a read-back of the sha256.
- A host step that runs 7.4 end to end over NCM.

### 7.7 The full userland in one command (2026-12-09; host-tested, not run on the tablet)

Since r5u9r every daily userland set was an older package with rows replaced one by one (`pad_userland.merge_stage`), so no
exercised full build of this repository's userland existed. `tooling/userland/full-userland.py` builds it:

```sh
python3 tooling/userland/full-userland.py build --carry <a copy of the installed staging directory> \
    --installed-trust <the installed ESP's kernel.macho.trustcache> --irlib <the installed PianoRemote's irlib.bin> --out out/full-userland/r5u9z
python3 tooling/userland/full-userland.py diff --old <the same staging directory> --old-trust <the same trust cache> --new out/full-userland/r5u9z --md delta.md
python3 tooling/userland/full-userland.py verify ...   # the same inputs as build, into an empty --out: two clean builds must be identical
```

`build` runs `stage.py --live` over all of `configs/userland.toml` with the manifest's `addons` carried byte for byte, drops the
installer's row-merge unit (`pad-install`) on purpose, and merges the new CDHashes into the installed full trust cache with
`--trust-rekey-release` (module 0 only: modules 1..39 byte for byte, no hash dropped, a deterministic new identity; the
reproducible release module of section 3 refuses a module a set re-keyed before). It refuses a worktree with uncommitted changes to
tracked files (copy rows read the worktree), a missing or stub `out/ir/irlib.bin` (PianoRemote's library cannot be regenerated byte
for byte: `build-irlib.py --full` downloads unpinned artifacts; the pin is the installed file's sha256), and a non-empty `--out`.
It writes `full-userland.json` (every row: unit, mode, owner, sha256, CDHashes and whether the trust cache has them) and
`manifest.canonical.tsv`. `diff` names every row only in one set or different (bytes, CDHash, mode, owner, unit, on) and why
(relicense header, plist serialization, a Mach-O rebuilt after source commits, a row-merge row with no recipe).
Guard: `tooling/userland/test-full-userland.py` (the build part runs with `FULL_USERLAND_CARRY` / `FULL_USERLAND_TRUST`).

## 8. Historical host-test record (2026-11-11/12)

```sh
python3 tooling/userland/test-stage.py            # 125 checks, about 2 minutes (hdiutil, the real units' builds)
python3 tooling/userland/test-stage.py --quick    # parts 1-3 (no k27 tree, no disk images): seconds
python3 package/PianoAuto/tests/run-host-tests.py # (piano-rotated's own, run by its build)
```

The parts:

1. The manifest and every refusal.
2. `install.sh` under `/bin/sh` and `/bin/dash`, on a scratch root with launchctl and logger stand-ins:
   - the first install, and a second run that touches nothing;
   - `--check` and tampering, a torn staged file;
   - a changed program (kickstart), a changed job file (bootout and bootstrap), a loaded job turned off and on again;
   - the owner's disable, an off job, nobody logged in;
   - the receipt's removals.
3. `piano-pmset-defaults.sh` with a pmset stand-in that writes powerd's settings file:
   - the first boot sets the AC timers and Power Nap on battery, and the second writes nothing,
   - Power Nap on battery: off once whatever powerd's files say, and the owner's after that;
   - a key this model lacks, a key pmset refuses (the next boot writes it alone);
   - the AC profile appearing later,
   - the owner's timers first;
   - the owner's change after a partial run;
   - an update from the display timers before 2026-12-09 (2 and 10) changes only the unclaimed AC display timer.
     The helper folds the old appended state file to one line per key.
   `piano-keyboard-type.sh` with the real `defaults` (under `/tmp`): the four keys into an absent file, nothing on a second run,
   the owner's other keyboards and an owner's own type for the cover kept, a non-dictionary `keyboardtype` refused.
4. `add_trust`.
5. `cdhash` against codesign's CDHash.
6. The seed, on a 64 MiB bare APFS container image made with `hdiutil create -layout NONE -fs APFS -volname Data`, converted to
   raw and packed:
   - the files, modes and sha256s on the volume;
   - a stale file removed;
   - the boot command placed after `settime.sh` and before an endless loop;
   - `Disabled` in the off job, the trust cache, the record;
   - up to date on the second run, `--force`, `--out` refused, `--on`/`--off`;
   - `install.sh` run from the output seed's staging directory (end to end).
7. `--live`:
   - the trust report and its ESP trust cache;
   - the archive's determinism and `SHA256SUMS`;
   - `configs/userland.toml` itself: all three Mach-Os thin arm64 with CDHashes, reproducible, installed on a scratch root with
     the four daemons and the agent loaded, the still picture in `/usr/local/share/piano/wallpaper`, and `--check` clean;
   - the same with a plugin bundle over a base's plugin, then the empty layer (`configs/userland-none.toml`): every unit out,
     every job booted out, the base's plugin back byte for byte.

## 9. Historical tablet test list (2026-11-11/12, volatile RAM boots)

Build, on the Mac, from a checkout with these commits:

```sh
PIANO_GPU=2 PIANO_VMM_PRESENT=0 K273_KERNEL=<prepared kernel-k273-...-native.macho> tooling/k273/build-k273-image.sh  # KC and Turnip stage; root-layout caveat in k273-line.md §4
python3 tooling/userland/test-stage.py && python3 tooling/userland/stage.py   # out/userland/stage (prints its identity)
PIANO_SEED=out/userland/stage/scratch-data.img PIANO_TRUST=out/userland/stage/kernel.macho.trustcache PIANO_GPU=2 PIANO_VMM_PRESENT=0 \
  PIANO_RESET_AFTER=1200 PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-usb-hid=1 piano-usb-shell=1 piano-power=1 piano-policy=1 stderr-log=1" \
  K273_KERNEL=<prepared kernel-k273-...-native.macho> tooling/k273/build-k273-image.sh                       # image U (out/ram; 27.3 only)
tooling/native/native-loop.sh out/ram/boot-piano-macos-ram-A-bundled.img
python3 tooling/native/usb-console.py --port 1                                # the root shell, from U2 on
```

The image's seed is not the installed one, so `build-ram-images.py` gives it `data-persist=0`. Data is volatile: the files are
installed at each boot of the image and gone afterwards.

| # | Step (root shell unless said) | Pass | On failure |
|---|---|---|---|
| U1 | boot; `grep -E 'trust cache module|piano-userland' logs/native-runs/<ts>-loop/xnu-console.txt` | `attempting to load 6 external trust cache modules`, `loaded ... module: 0` to `5`; `piano-userland: /usr/local/libexec/pianousb-shell: installed ...` for the 9 files; `com.unixnu.pianousb-shell: loaded in system` (and policy-agent, pmset-defaults); `--boot done: ok` | no `piano-userland` lines: the boot job did not run it (`stderr-log=1`? `/private/var/db/piano-userland/last.txt` from the shell, if there is one); a module not loaded: report, and keep the trust cache to 5 modules |
| U2 | `usb-console.py --port 1` | `pianousb-shell: a new shell on the tablet`: the chain seed → boot job → installer → launchd → trust cache → AMFI works | no prompt: `/var/log/pianousb-shell.log`; from the GUI (HID keyboard, Terminal): `launchctl print system/com.unixnu.pianousb-shell` |
| U3 | `launchctl list \| grep com.unixnu`; `ls -l /usr/local/bin /usr/local/libexec /Library/LaunchDaemons/com.unixnu.* /Library/LaunchAgents/com.unixnu.*`; `cat /private/var/db/piano-userland/last.txt` | pianousb-shell and piano-policy-agent with a PID, piano-pmset-defaults `-  0`; every file root wheel, 755/644 | a job missing: `launchctl print system/<label>` (its last exit reason) |
| U4 | `sysctl security.codesigning.trustcaches`; `piano-torch status; echo $?`; `codesign -dv /usr/local/libexec/pianousb-shell 2>&1 \| grep CDHash` | static + engineering = 6; `piano-torch: no PianoTorch service (boot with piano-torch=2)`, status 2 (it ran); the CDHash is the record's | `Killed: 9` on piano-torch: AMFI refused it in spite of the trust cache (report the console's AMFI lines) |
| U5 | `log show --last 10m --predicate 'process == "logger"' \| grep piano-policy-agent`; `sysctl machdep.piano_policy_lpm`; `notifyutil -s com.apple.system.lowpowermode 1; notifyutil -p com.apple.system.lowpowermode; sleep 1; sysctl machdep.piano_policy_lpm`; then the same with 0 | `started (pid N)`, `Low Power Mode 0: machdep.piano_policy_lpm=0`; after the post `machdep.piano_policy_lpm: 1` and `Low Power Mode 1: ...=1`; the console's `PianoPolicy: ... profile Power Saver (Low Power Mode)` (level 1: logged only) | no `started`: the job (U3); the sysctl unchanged: the notify name's state (`notifyutil -g com.apple.system.lowpowermode`) |
| U6 | after logging in: `launchctl print gui/$(stat -f %u /dev/console)/com.unixnu.piano-rotated \| grep -E 'state\|last exit'`; `launchctl asuser $(stat -f %u /dev/console) /usr/local/libexec/piano-rotated --probe` | the agent loaded, not running, last exit 0 (inert without `piano-rotate`); `--probe` prints its level-0 line, the displays, the setter, `canChangeOrientation` and changes nothing | not loaded: the login-window race (section 5); `--probe` killed: as U4 |
| U7 | `cat /private/var/db/piano-userland/pmset-defaults`; `pmset -g custom`; the logger lines of piano-pmset-defaults | `battery applied powernap 0`, `ac applied sleep 0 displaysleep 15`; AC Power shows sleep 0, displaysleep 15, Battery Power powernap 0, and the other battery preferences are unchanged | `skipped ... the owner's ...` on a fresh volatile Data: powerd wrote timers by itself; note which keys (`plutil -p /Library/Preferences/com.apple.PowerManagement*.plist`) |
| U8 | `sh /private/var/piano/userland/install.sh --live`; `... --check; echo $?`; `cd /private/var/piano/userland && shasum -a 256 -c -s SHA256SUMS; echo $?` | `--live done: ok (changed:)`; `--check` status 0; SHA256SUMS 0 | a difference: the line names the file |
| U9 | `launchctl disable system/com.unixnu.piano-policy-agent; launchctl bootout system/com.unixnu.piano-policy-agent; sh .../install.sh --live`, then `launchctl enable ...` and `install.sh --live` again | `turned off by the owner (launchctl disable): left off`, then `loaded in system` | — |
| U10 | (before the pmset defaults go to the daily profile) `pmset displaysleepnow`; 5 s; `python3 tooling/native/piano-input.py key shift` from the Mac | the panel goes dark and comes back with the login window or the desktop | it stays dark: keep the unit off for the daily profile (`stage.py --off piano-pmset-defaults`) and file it against NativeGopDisplay (`drivers/backlight.md` §5) |

Image L: the same build with `piano-usb-net=1` added to `PIANO_EXTRA_ARGS`, once U passed and the NCM link of
`usb-device-debug.md` §14.5 is up (Internet Sharing, or self-assigned addresses).

| # | Step | Pass | On failure |
|---|---|---|---|
| L1 | Mac: `printf 'int main(void){return 42;}\n' \| xcrun clang -arch arm64 -mmacosx-version-min=14.0 -x c - -o out/userland/adhoc-probe` and serve `out/userland`; tablet: `curl -o /private/tmp/adhoc-probe http://<mac>:8000/adhoc-probe && chmod 755 /private/tmp/adhoc-probe && /private/tmp/adhoc-probe; echo $?` | **42**: untrusted ad hoc code runs. Live updates of these tools need no ESP step (section 7.1). Write the result into this page | `Killed: 9`: they need the ESP step (7.4 step 2); keep that order |
| L2 | Mac: `stage.py --off piano-pmset-defaults --live out/userland/live --installed-trust out/userland/stage/kernel.macho.trustcache`, serve `out/userland/live`; tablet: `cd /private/tmp && curl -O .../userland-update.tar -O .../apply-update.sh && sh apply-update.sh; sleep 5; cat /private/var/db/piano-userland/live.log; sh /private/var/piano/userland/install.sh --check` | the report says every CDHash is live (this image's trust cache has them); `com.unixnu.piano-pmset-defaults: off now: booted out of system`; `--live done: ok`; `--check` status 0 | `not the archive this script was made for`: the transfer (compare `shasum -a 256`) |
| L3 | rollback (7.4 step 4) | `userland.prev` back in place, `com.unixnu.piano-pmset-defaults: loaded in system` | — |

Then the owner's system: section 7.5, with the owner present.

## 10. Historical design risks (2026-11-11/12)

1. **The seed boot job runs the installer as root.** On legacy seeds the installer runs after `settime.sh` and before later
   commands. On desktop seeds without that job, `stage.py` installs a `RunAtLoad` bootstrap and checks its root:wheel ownership
   and mode on the copied APFS image. This path requires noninteractive sudo on the build host.
2. **A new seed identity per staging run**: a daily ESP built from `out/userland/stage` would run the owner's Data volatile (or,
   with `--replace-data`, drop it). Section 4; `stage.py` prints it, and `build-esp.py` prints its own loud note. Use 7.5 for the
   owner's system.
3. **Trust cache module 0 is ours.** A malformed module 0 panics the boot, a risk the GPU staging already carries. `trust_bundle`
   sorts and formats it the same way, and U1 checks the sixth module loads.
4. **Platform binaries.** Our three Mach-Os are in the trust cache, so the kernel treats them as platform code. They link only
   system frameworks. A future unit that loads a non-system library would be refused by library validation.
5. **Disabled and the override database**: stock launchd semantics, verified for `Disabled` on macOS 26.6, the override's
   precedence needs-boot (U9).
6. **pmset**:
   - "Set by the owner" is inferred from powerd's settings file. If powerd writes timers by itself on a fresh Data, the defaults
     are skipped, which is conservative (U7 shows it).
   - Battery timers follow macOS and the owner. Display wake natively is U10.
7. **Agents and the login window**: an agent installed after loginwindow started reaches only the next login window or login.
   The installer runs early in the boot job, which in the native boots starts well before WindowServer, so this is a corner case.
8. **The live path has no host step for the user pipe yet** (7.6). Its first use on the owner's system needs the owner's password
   (7.5).
9. **The planned `piano-wifi`** can be staged once its source and file entry are added and `status = "planned"` is removed.

## 11. Files

- `configs/userland.toml`;
- `tooling/userland/stage.py`, `install.sh`, `piano-pmset-defaults.sh`, `com.unixnu.piano-pmset-defaults.plist`,
  `piano-keyboard-type.sh`, `com.unixnu.piano-keyboard-type.plist`, `test-stage.py`;
- `tooling/userland/startup-jobs/LaunchDaemons/com.unixnu.piano-policy-agent.plist` (a view job);
- `tooling/native/pianousb-shell/pianousb-shell.c` (the boot-argument check), `com.unixnu.pianousb-shell.plist`;
- for test seeds, outside the manifest: `tooling/k27/stage-boot-run.py` (a copy of a staged seed with `--file`, `--boot-run` and
  `--disable-job` added; the trust cache unchanged) and `tooling/k27/cpu-reports.sh` (the CPU-resource reports and the busiest
  processes to the console, `power.md` §6.5).

The outputs are `out/userland/{build,stage,live}` (ignored).

### Camera approval in volatile test seeds

With `PAD_USERLAND=1` and `PIANO_CAMERA_PACKAGE` selecting a final verified package
from the current worktree, `PIANO_CAMERA_APPROVAL` can select a private directory
captured immediately after genuine system-extension approval. This opt-in needs
`sysext-db.xml`, `sysext-staged-tree.txt`, `sysext-changed-files.txt`,
`sysext-marker.txt` and `sysext-before.txt`; incomplete or unfamiliar state is
refused. The complete database and signed staged bundle are seeded together,
with hash/version/UUID fields derived from the final signed package. The origin
apps are also present before daemon startup. Host staging persists and reads
back root:wheel ownership on the copied APFS seed using noninteractive sudo.

The database is not managed by the live userland installer; this option is
refused for `--live`. It preserves B-TC signing and the existing CSR policy.
Camera TCC consent remains a separate interactive step. A successful host audit
is not evidence that the provider started on a tablet boot.

Run `python3 tooling/camera/extension/test-bake-sysext.py` for synthetic contract
checks. With `--capture CAPTURE --package PACKAGE --record AUDIT`, the same check
verifies the genuine capture against the final signatures and records every
preserved and derived field. `piano-camera-runtime PID EXPECTED_CDHASH` reads
`CS_OPS_CDHASH` from the live extension process, independently of disk codesign
metadata.
