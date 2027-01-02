# Piano 启动选项与启动磁盘

The firmware picker presents detected boot targets and 选项 across a black screen. The macOS Startup Disk utility shows installed boot targets with a startup-mode control and restart confirmation. HyperOS uses the existing Android bootflag. Host previews can show all four OSes.

## Part A · UEFI startup picker

### Layout and interaction

| Element | Design |
| --- | --- |
| Canvas | Pure black `#000000`. The 1600×1068 design grid scales uniformly to the 3200×2136 GOP framebuffer. Other sizes get black letterboxing as needed. |
| Volumes | macOS, HyperOS, Ubuntu, Windows and 选项 float in a centered row against black. Each icon measures about 140 px along its longest side on the 1600×1068 grid. The row centers the detected OSes and always includes 选项. |
| Focus | A rounded `#1C1C1E` highlight with a 1 px `#3A3A3C` rim wraps the selected icon and its `#F5F5F7` label. Unselected icons and their `#8E8E93` labels sit directly on black. In the submenu, the highlight wraps the selected option label. |
| Countdown | The picker caps a positive config timeout at 9 seconds and displays one digit. A negative timeout waits for input when a physical input device is present. The one-pixel progress line tracks elapsed time supplied by the caller. Expiration dispatches the selected OS once. A mapped key or button event cancels the timer for the rest of the session. |
| Input | The bottom line reads “方向键 / 音量键 选择 · 回车 / 电源键 确认”. Left, Up and Volume Up choose the previous item. Right, Down and Volume Down choose the next item. Enter, Space and Power confirm. The submenu offers 安装与修复 (Install or Repair), 关机, 重启 and 返回; an ESP made on a computer adds Fastboot. An action whose entry the ESP lacks is not shown. The hint there adds “Esc 返回”. Escape and Backspace return to the main picker from Options; on the main picker they only stop the countdown, like the first of every other key. L changes between Chinese, the menu's language at each start, and English. |
| No input | After 15 seconds without a key or a touch the menu goes back to how it opened and counts down to the system that starts by itself (3 seconds, or the ESP's own timeout). With nothing to start it ends after 30 seconds: fastboot with a cable, otherwise off. |
| Notices | One line under the countdown says why the menu is there: a system that failed twice, one that is not installed or did not start, or settings (`unixnu.toml`) that do not parse. After two failed starts of macOS with no previous version, the menu opens in Options with 安装与修复 selected. |
| Versions | Small, for a photo of the screen: the macOS version below its name, the installer's below Install or Repair, and both (`v1.3.12 → v1.3.11`) below the notice that the previous version starts. Each is read from the folder of the entry that starts (`Payloads/v-1.3.12-<8 hex digits>/`, `Installer/1.3.12-<8 hex digits>/`; the digits are left out) and drawn from baked glyphs: digits, `v`, `.`, `-`, `r`, `c`, `→`. A path without one, or with another character, shows nothing |
| Touch | One finger, lifted on the card it came down on after 50 to 750 ms. On the main page a tap starts that system at once or opens Options; in Options a tap runs the entry. A tap beside the cards, a drag or a second finger does nothing, and does not stop the countdown. On a confirmation opened from the picker (only an entry with a hand-written `confirm` text has one) the middle third of the screen confirms and the outer thirds change the choice or cancel. |

### Firmware interface

[The UEFI adapter](../firmware/bootmenu/uefi_picker_glue.c) accepts the active linear BGRX GOP mode, checks the framebuffer bounds and uses `PixelsPerScanLine * 4` for the stride. It writes B, G, R and FF directly to the framebuffer. The initial frame and Options transitions repaint the whole surface. Focus changes repaint the affected cards, and countdown updates repaint the countdown strip. The adapter and renderer allocate no memory.

Piano's AArch64 CLANGPDB build uses `-mno-implicit-float`. The renderer uses 64-bit fixed-point geometry and integer bilinear sampling. The asset baker records the original v5 host renderer's rounding at exact half-way sprite samples on the 3200×2136 mode. The default preview check compares all twelve decoded frames with the bundled v6 reference. Other GOP sizes use integer sampling with black letterboxing. [Renderer](../firmware/bootmenu/apple_picker.c) · [Preview checks](../firmware/bootmenu/verify_previews.py)

The adapter polls `gST->ConIn->ReadKeyStroke` every 10 ms with `gBS->Stall` and uses the ARM performance counter to include paint time in the countdown. A USB HID keyboard routed to `ConIn` shares `picker_event_from_uefi_key` with Piano's `KeypadDxe` Left and Right volume mapping. Keypad power generates Enter. The adapter filters repeated console confirmation across entry into Options.

The menu is drawn before the touch panel or the cover's controller is started. Its loop then takes the steps of both, and the countdown waits for neither. Touch comes from the panel itself: `ConSplitterDxe` always publishes an `EFI_ABSOLUTE_POINTER_PROTOCOL` for its virtual console, with no device behind it, so a pointer of the system is only used when the panel does not open. [What the last menu did, read from macOS](uefi-keyboard-input-analysis.md#what-the-last-menu-did-read-from-macos)

The combined picker entry point accepts a begun or ready WN8030 I2C backend and alternates ready Pogo and `ConIn` events. The freestanding core validates packed frames, tracks held keys and modifiers, and repeats only the arrows. Picker exit clears pending input and runs the board callbacks for IRQ masking, sleep/reset and bus release before returning an action. What a stop cannot verify is logged and the start goes on; only a transport that still runs, clocked and on its pads, clears the action and blocks handoff. The controller's image is the tablet's own: the installer and every update copy `MCU_Upgrade.bin` from its Android to the ESP. Without it, or when the controller does not answer, the menu runs without the cover. USB role and console routing remain to be qualified. [Keyboard architecture and handoff](uefi-keyboard-input-analysis.md) · [Pogo core](../firmware/bootmenu/pogo_uefi_kb.c)

UniXNULib maps each picker selection back to its configured entry index and uses the existing confirmation and launch paths ([PianoMenu.inc](../firmware/bootmenu/guard/PianoMenu.inc)). If the configured default is unavailable, the picker selects the first detected OS in macOS, HyperOS, Ubuntu, Windows order. With no detected OS it opens on 选项. A zero timeout boots the verified target immediately when it needs no confirmation, except for a persistent HyperOS default, which always gets 3 seconds. It is the only menu of this firmware (W-527): UniXNULib's text list and its Tools page are not compiled in. Without a console input the menu still runs by touch and countdown; without a picture to draw on, the system that starts by itself starts after the same time. Other entries of the configuration, such as diagnostics, have no place in the menu; a computer selects them as `[boot].default`. The selector still chooses its Android or UEFI leg before UniXNULib starts: a one-shot HyperOS start skips the picker, a persistent HyperOS default opens it with HyperOS preselected ([boot flag](boot-flag.md#default-android-w-425)). [Disk probe](../firmware/bootmenu/uefi_picker_disk_detect.c) · [Menu integration patch](../firmware/patches/unixnu/0004-UniXNULib-graphical-picker.patch) · [UEFI switcher notes](uefi-switch-y12t-rebase.md)

| Picker action | UniXNULib entry |
| --- | --- |
| macOS | An XNU entry with ID `macos` or `macos-*` with a nonempty kernel and its adjacent `.adt` file on the entry volume. |
| HyperOS | An entry with `type = "action"` and `action = "android"`. It verifies the one-shot flag and cold-resets into the selector. This requires the matching selector. |
| Ubuntu | A Linux or EFI entry with ID `ubuntu` and a nonempty path on the entry volume. UniXNU can also register `EFI/ubuntu/grubaa64.efi` or `EFI/ubuntu/shimaa64.efi` from a GPT EFI system partition. A generic EFI loader needs a configured Ubuntu entry to identify the OS. |
| Install or Repair | The Linux entry with ID `maint-linux` (the installer) or `installer`. It starts at once: the installer asks before it changes anything. |
| Fastboot | A bootable entry with ID `fastboot`. The k27 ESP entry reaches ABL fastboot through its minimal reset payload. |
| Shutdown, restart | Action entries with `action = "shutdown"` and `"reset"`. An `action = "tools"` entry of an older ESP is ignored, and the next installation or update removes it. |

The picker delegates Android switching to the existing bootflag action, which checks ownership before writing and verifies the result by reading the flag back. The installed k27 ESP needs an `android` action entry for the HyperOS tile to appear. [UniXNULib bootflag patch](../firmware/patches/unixnu/0003-UniXNULib-piano-boot-flag-menu-actions.patch) · [k27 ESP builder](../tooling/k273/build-k273-esp.py)

The firmware and Swift app use the [committed logos](../firmware/bootmenu/icons/). Rebuild the icons with Pillow 13 and `python3 tooling/bootmenu/bake-assets.py --sprites-only`. To also refresh the SF Pro and PingFang SC label masks, run `python3 tooling/bootmenu/bake-assets.py` on macOS with the Xcode command-line tools, PingFang SC and Pillow 13. Firmware uses indexed RGB with 8-bit alpha and decodes directly into GOP without allocating buffers. The Swift app bundles the four OS sprites as transparent PNGs. [Asset generator](../tooling/bootmenu/bake-assets.py) · [Label generator](../tooling/bootmenu/bake-labels.swift)

## Part B · macOS 启动磁盘

The SwiftUI pane runs in an AppKit window. Its title is “启动磁盘” with the subtitle “选择要用于启动平板的系统”. The macOS tile marks the running system. The HyperOS and Ubuntu tiles show “下次重启切换” or “设为默认” according to the selected mode. An installed Ubuntu is a live tile now that the SDAM codec carries Ubuntu (boot-flag protocol v2); the committed
protocol reference is [Boot flag](boot-flag.md). The control beneath the tiles displays the observed default and any pending one-shot. Only the confirmation button in the alert submits the captured selection. Cancel returns to the pane. In every macOS surface (menu bar, Settings pane, Startup Disk) the one-time choice says that only this restart changes, and the default says that the start menu will preselect the system for 3 seconds, that the volume keys, the keyboard cover's arrow keys or a tap choose another one, and that power or Enter confirms after a key.

| Mode | macOS | HyperOS | Ubuntu in test mode |
| --- | --- | --- | --- |
| 仅下次重启切换 | `once-macos` (2) | `once-android` (1) | Project a one-shot Ubuntu boot in memory |
| 设为默认启动系统 | `default-macos` (5) | `default-android` (4) | Project Ubuntu as the default in memory |

Startup Disk reads the tablet ESP through NativeUfs using the EFI partition bounds validated from the LUN 0 GPT. NativeUfs exposes the UniXNU config and file presence through a read-only data path. On hosts without that interface the app discovers internal GPT ESPs through Disk Arbitration and mounts unmounted ESPs read-only for the scan. Startup Disk checks the selected target again before submitting a restart request. The image preview uses an injected inventory. [NativeUfs ESP bridge](../package/NativeUfs/StartupDiskEsp.cpp) · [Startup Disk probe](../userland/piano-startup-disk/Sources/StartupDiskCore/BootTargetProbe.swift)

A one-shot replaces any pending one-shot and preserves the default. A persistent request changes the default and preserves a pending one-shot, which takes precedence on the very next boot. The alert calls out that precedence when the app has observed a pending request. Both the C and shell codecs use SDAM SID 0, PPID `0x071`, byte `0x49`. `0x00` is the baseline with macOS as default. Owned values use the `0xA0` pattern. Foreign or unreadable values block a change. [Bootflag codec](../firmware/selector/bootflag.h) · [Shell bridge](../tooling/switch/bootflag.sh)

The [app bundle](../userland/piano-startup-disk/Makefile) includes the repository's shell bridge. A normal launch or `--dry-run` uses `bootflag.sh --dry-run --mock-byte 0`. The shell computes an outcome from the synthetic byte without opening either backend. Swift displays the result without making a restart call. Explicit `--live` requires an existing root execution context and uses only the macOS sysctl backend. The app supplies no privilege escalation. The kext enforces `piano-bootflag-write=1`, which remains default-off. The bridge calls `/sbin/shutdown -r now` only after the shell reports successful read-back. Failure to verify a write blocks restart. If restart itself fails after verification, the pane reports that the boot choice was saved. [Swift bridge](../userland/piano-startup-disk/Sources/StartupDiskCore/BootFlagBridge.swift) · [Kernel gate](../package/PianoDwc3/PianoDwc3.cpp)

## Host build and visual review

Each UEFI scene has a native 3200×2136 PNG and a `-1600x1068.png` companion made by averaging each 2×2 pixel block. The macOS pane uses SwiftUI controls captured from an offscreen AppKit window at 2×, with HyperOS selected in dry-run mode.

The [baker](../tooling/bootmenu/bake-assets.py) maps `v4-logo-hyperos.png` to the Android boot action and the `android` sprite. Startup Disk uses the four OS icons. Default builds use the committed header and PNGs without Pillow.

Persistent boot builds, selector packing, signing and release composition verify all five sprites in the decompressed firmware. Boot records and selector sidecars identify `bundled-v4` or `private-v4` and record each sprite’s SHA-256. Maintenance releases use the bundled set. Rebuild the FD and its recipe after an artwork change.

```sh
tooling/firmware/build-fd.sh
python3 tooling/switch/check-fd-patch.py --require-picker --fd out/fd/piano-uefi-A-bundled.fd
python3 -IB tooling/bootmenu/test-picker-assets.py
```

Local builds can still select a complete set of five matching filenames with `--icon-dir` or `PIANO_PRIVATE_BOOTMENU_ICONS`. Only `--require-private-sprites` searches the Git common directory and checkout for local masters. Use Pillow 13 to build and verify an override. Its FD goes to `PIANO_PRIVATE_FD_DIR` or `out/fd/private-picker`. The `--bundled-sprites` option (also accepted under the old spelling `--allow-neutral-sprites`) ignores local overrides. Old geometric firmware needs a rebuild.

| File | State |
| --- | --- |
| `uefi-v6-macos.png` | macOS selected with six seconds showing on the timer |
| `uefi-v6-hyperos.png` | HyperOS selected after key input stops auto-boot |
| `uefi-v6-ubuntu.png` | Ubuntu selected after key input stops auto-boot |
| `uefi-v6-windows.png` | Windows selected: the tile exists only when a Windows Boot Manager was found ([windows-picker](windows-picker.md)) |
| `uefi-v6-options.png` | Options selected before opening its submenu |
| `uefi-v6-options-sub.png` | Options with 安装与修复 selected |
| `uefi-v6-options-{zh,en}.png`, `…-portrait.png` | Options of a tablet the installer set up, in both languages and orientations |
| `uefi-v6-options-all-en.png` | Options with every action of an ESP made on a computer |
| `uefi-v6-failed-{zh,en}.png`, `uefi-v6-settings-en-portrait.png` | The menu with a notice: macOS did not start twice; settings that do not parse |
| `uefi-v6-version-*.png` | The versions: start, Options, a failed start, the previous version |
| `macos-startup-disk.png` | Startup Disk with HyperOS selected and next-restart mode active |

```sh
DEST="$PWD/out/picker-previews"
make -C firmware/bootmenu clean all test
firmware/bootmenu/host_preview "$DEST"
make -C userland/piano-startup-disk test preview DEST="$DEST"
bash tooling/switch/test-bootflag-sh.sh
python3 scripts/ci/privacy-scan.py
python3 scripts/ci/test-doc-links.py
```

Open `out/switch-apple-ui/startup-disk/Piano Startup Disk.app` normally to exercise the confirmation flow on a Mac. The picker checks exercise GPT ESP discovery, the Windows Boot Manager scan and its explicit volume specifiers, all OS subsets (four and five tiles), the single-digit countdown, framebuffer guards, and mixed `ConIn` and synthetic WN8030 input with a filtered OS list. They also check teardown failures and disassemble the freestanding AArch64 objects for FP/SIMD instructions. Device input and boot handoff require separate hardware qualification. [Picker tests](../firmware/bootmenu/test/uefi_picker_test.c) · [WN8030 tests](../firmware/bootmenu/test/pogo_uefi_kb_test.c) · [Windows tile](windows-picker.md)
