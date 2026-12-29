# Development on a second Mac or tablet

**A second Mac can bootstrap and build a driver today.** A full release also needs the private site,
the installed predecessor and the trunk pipeline. The tablet can receive a signed local package
after a host installs maintenance support. A native tablet build still has a compiler licensing
blocker and has never been measured. The procedure below separates these claims.

## Prepare the inputs once

Use a trusted development Mac with the original inputs. Set `PIANO_PIPELINE_CONFIG` to its local
site TOML if it is outside the main checkout's `private/pipeline/`. Export `PIANO_GPU_FW` (the
owner's firmware directory with qcom, novatek, nanosic, foursemi and npu) and `PIANO_V110`
(the unpacked Ubuntu release). Use only material you can transfer between these machines.
The existing site supplies the kernel, SDK, DTB and the base kit's real IR library. A bootstrapped
machine can pack again from its generated site. Set `IR_LIB` for a separate full resource.

```sh
tooling/pipeline/inputs-pack "$STORE"
tooling/pipeline/inputs-serve "$STORE" "$PORT"
```

Use a private directory outside Git for STORE. A directly attached disk needs only the first command.
For another computer, choose an unused port and keep the second command running. In a separate
terminal on the receiving machine, forward that port through the development Mac's SSH alias.

```sh
ssh -N -L "$PORT:127.0.0.1:$PORT" "$DEVELOPMENT_MAC"
```

The server listens only on loopback. Use the forwarded loopback HTTP URL as `PIANO_STORE`.
The server provides GET for pinned digests only. It has no directory listing, uploads, or client authentication.
Keep the listener on a trusted computer. Stop it after the transfer.

[The lock](../pins/inputs.lock) contains 25 logical names, lengths and SHA-256 digests.
The supplier normalizes relative file names and contents for trees, including the original baseline's
symlinks. It publishes matching bytes and writes a candidate lock in STORE. If anything changed,
check provenance, review the metadata diff, commit the accepted lock through private Gitea and repack.
The receiver trusts its checked-out lock. It checks each blob before extraction and the complete set
before replacing the previous inputs. A different lock gets a separate directory. Firmware, Apple
files, copied SDKs, completed kits, owner state and credentials never belong in any Git repository.

## Bootstrap a development machine

1. On an authorized Mac, install full Xcode from Apple. The reference used Xcode 27, an arm64 shell,
   the macOS SDK with Kernel.framework and the iPhoneOS SDK for XNU. Select the app with
   `sudo xcode-select -s "$XCODE_APP/Contents/Developer"`, launch it to accept the license and finish
   setup, and install the iOS platform and Metal Toolchain in Components.
   [Apple's component instructions](https://developer.apple.com/documentation/xcode/downloading-and-installing-additional-xcode-components)
   also cover command-line installation. The Command Line Tools alone lack the required SDKs.
2. Install Homebrew and enable its shell environment. Arrange access to the private Gitea through an
   SSH agent or credential helper. Use a credential-free clone URL. Copy just the trusted executable
   `tooling/pipeline/bootstrap` from main or run it in an existing clone with `.` as its argument.
3. Choose an APFS development directory outside the checkout. XNU make requires whitespace-free build
   and input paths. The default is `~/piano-dev`. Set `PIANO_DEV_HOME` before starting to change it.
   Run the launcher. Prompts are hidden. The optional variables are `PIANO_GIT`, `PIANO_STORE`
   (absolute folder or URL) and `PIANO_OWNER` (see below).

```sh
./bootstrap "$HOME/Developer/UniXNU-piano"
cd "$HOME/Developer/UniXNU-piano"
source ~/.config/piano/build.env
bash tooling/repro/check-host.sh
bash tooling/kernel/daily-kernel.sh --dry-run
```

Bootstrap installs missing Homebrew tools for Python, LLVM, GNU sed, Bison, Mesa, EFI, DTBs, archives
and IPSW work. It installs the pinned Rust nightly with rust-src, fetches the Direct Mesa and
translator commits and the required [UniXNU pins](../unixnu.lock). The first builds still need
network access for Cargo, the builders' Python virtual environments and other public source pins.
A fresh destination gets main with history, needed for the release recipes. An existing checkout
keeps its branch and files. The launcher runs PianoBacklight's host test and builds two arm64e objects.
It writes mode 0600 `build.env` and `build-site.toml` under `~/.config/piano/`, leaving the existing
`env` alone. Source `build.env` in each development shell. Use Git commits and merges on main
to exchange source. Keep caches and ready directories local.

For a complete root rebuild, follow [Building](building.md). The verified KC and base trust bundle
do not replace IPSW extraction, decryption, privileged APFS image creation or the private Data seed.
`K273_INPUTS` keeps those products outside the replaceable store. The firmware step fetches Mu and its
board dependencies. For legacy Turnip work, supply the separate Mesa, frontend and bridge inputs
documented in [the Turnip script](../tooling/metal/build-turnip-a830.sh). The trunk bundle uses Direct.

## What to supply privately

An empty owner response builds without a device kit. For a kit, supply an absolute folder or an explicit
scp source on a **development Mac**. The latter copies that directory into new private storage.
Use a curated directory. Never point the prompt at a home directory or a whole checkout.
The folder's trusted `site.toml` extends the generated site. `{owner}` expands to the local copy.
The following is a layout example. Replace UNIT with the site's existing unit label. Use its uppercase
form in the serial variable. Keep all actual values in the private file.

```toml
ledgers = "{owner}/ledgers"
env_file = "{owner}/driver.env"

[env]
PIANO_UNIT_SERIAL = "LOCAL_LEDGER_ID"
PIANO_UPDATE_SIGNING_KEY = "{owner}/signing/update.pem"

[collection_env]
PIANO_POWER_MIPPS = "require"
PIANO_POWER_MIPPS_KEYS = "{owner}/charging/mipps-keys.bin"
PIANO_AUDIO_MIC_NS = "{owner}/audio/mic-ns.bin"
PIANO_AUDIO_FLUENCE = "{owner}/audio/vendor-dsp.tgz"

[kit]
base_kit = "{owner}/base"
fastrpc_stage = "{owner}/fastrpc"
firmware_volume = "{owner}/firmware-volume"
# Optional override for the bundled OS logos
# menu_icons = "{owner}/icons"

[pads.UNIT]
id = "LOCAL_LEDGER_ID"
identity = "{owner}/identity.toml"
selector = "{owner}/selector.img"
selector_key = "{owner}/selector.pub.pem"
# Optional per-unit replacement for the installer’s macOS mask
# boot_logo = "{owner}/logo"
android_boot = "{owner}/android-boot.img"
base_wrappers = "{owner}/wrappers"
kit = "{owner}/installed-kit"
```

* Copy the complete matching installed kit, staging receipts, camera layer and
  `ledgers/LOCAL_LEDGER_ID/installed.json`. Confirm the ledger names the same EFI image and hash.
  Preserve symlinks and any referenced files when preparing the directory. A copied old ready tree
  can embed the original Mac's paths. Rebuild its successor locally. The owner directory is trusted
  separately from the shared lock. Existing kit, firmware and AVB checks still apply.
* `driver.env` is a trusted shell file for driver-only settings such as touch calibration and speaker
  files. Refer to the local folder through `PIANO_OWNER_DIR`. Omit the field when unused. Supply
  `K273_SEED`, `PIANO_BASE_SEED`, `PIANO_GPT_BACKUP`, `PIANO_PARTITION_BACKUP`,
  `PIANO_PRIVATE_FD_DIR` and `PIANO_PRIVATE_BOOTMENU_ICONS` for the corresponding image operations.
  A boot signer's `PIANO_SIGN_HOST` and `PIANO_SIGN_KEY` stay private. The selector key above is public.
  A package signer needs the separate update private key paired with the installed public key.
  Giving a tablet that signing key makes it a trusted release signer. Keep it on the Mac if that is
  inappropriate and transfer a signed file instead.
* The Mac install route also needs platform-tools on PATH (Homebrew cask android-platform-tools),
  the [trunk site's](pipeline.md) tablet tools, login material, locks and backup storage. Set
  `PIANO_PLATFORM_TOOLS` for a separate tools directory and `PIANO_INSTALL_TOOLS` for historical
  wrapper helpers. Verify the new machine's own helper paths. The old USB harness and its credentials
  are outside the blob store.

## Tablet build and local update

**Compiler status.** [Apple's Xcode and SDK agreement](https://www.apple.com/legal/sla/docs/xcode.pdf)
limits execution to Apple-branded products running macOS. The Xiaomi tablet does not meet that term.
A working macOS desktop alone provides no permission or evidence that Xcode platform setup, arm64e
host executables, signing, Metal compilation or the desktop GPU test work there. Bootstrap does not
ship Xcode or emulate the SDKs. A native trial requires separate authorization for the tools on this
hardware or a compatible licensed replacement. With authorization, use Apple's installer and component
steps above on the tablet, then the same bootstrap. No compatible alternative has been proven here.

**Capacity.** Both 16 and 24 GB models need a native shell, working virtual memory and adequate free
Data storage. The build defaults to four workers to match the trunk recipe. The eight cores also run
macOS and the display. Monitor memory pressure and swap on the 16 GB unit. The 24 GB unit has more
room for Rust, linking and the desktop. Measure elapsed time under sustained load with ventilation,
the display running and power connected. Keep the device's thermal controls enabled. Log throttling,
peak memory, swap and free space before and after the build.

| Space to budget | Evidence |
| --- | --- |
| Shared inputs | 399,025,379 bytes transferred, plus a temporary verified copy on refresh. |
| Source and build trees | About 97 MB in the main tracked build directories. The donor's XNU, Mesa and translator mirrors total about 1.04 GB. The isolated kernel estimate is 3 GB. Rust, Mesa, Xcode components and public dependencies require additional space. |
| Kits | One observed base kit occupies 13.80 GB logical, the installed predecessor 5.51 GB. Allow for the next ready kit, rollback, package archive, its blobs and the copy on Shared. |
| Full system images | The [host preflight](../tooling/repro/check-host.sh) estimates 90 GiB free for the root path including a roughly 21 GB root, 6 GiB SystemOS and intermediate images. Budget kits, compiler installations and optional caches separately. The kext cache can use 20 GB under the existing ccache default. |

**Time on eight cores.** Plan in tens of minutes for a cold local build, with downloads additional.
This is a scheduling estimate. Existing Mac kit log timestamps alone span roughly 3 to 13 minutes
across two kits, and the kernel recipe describes minutes for a clean rebuild. Neither measures
the tablet. Read the per-step seconds in the ready manifest and record wall time on the first trial.

**Needs a host once.** Provision the first signed selector, firmware and kernel supporting maintenance
request 11, the Linux entry, its verification key, the macOS updater and Shared storage. First test the
maintenance system from RAM with a Mac and confirm recovery. Follow [Tablet update](tablet-update.md)
for initial setup. Host fastboot and the USB console remain recovery tools if neither system boots.
Routine local updates instead use the boot request, the Linux installer and the macOS health record.

After the trunk and updater changes have landed and the compiler prerequisite is satisfied, use a site
with just the local unit. The last command signs the exact ready trunk build and requests a restart.

```sh
source ~/.config/piano/build.env
git pull --ff-only
time tooling/pipeline/build
tooling/pipeline/update-local
```

The package publisher signs an archive. `piano-update install --from` copies it to Shared and requests
maintenance. Linux verifies the signature, unit and pieces before installing. macOS completes the
matching userland, restarting again when required. Check `piano-update status` and the healthy version.
For a package already signed on the Mac, run `sudo piano-update install --from "$PACKAGE"` on the
provisioned tablet. No USB console or second computer is required for this handoff.

**One integration trial.** On the provisioned test unit, retain a known-good rollback and recovery Mac.
Build a harmless userland change at a named main commit from a cold cache, sign locally, disconnect USB,
install from the local file and verify the running version and healthy stage against the signed manifest.
Check the next build's predecessor selection. Maintenance changes the EFI menu and version directory,
so its resulting volume differs from the Mac kit's original image. The trunk builder currently reads
the Mac ledger. Do not declare repeated self-builds proven or substitute the candidate image hash for
an observed installation. Reconcile the actual post-update state and take the new backup required by
the updater guide before returning to a host install. Until the compiler issue is resolved, running
only the signed-file portion tests self-installation alone.

See the [source path inventory](dev-build-paths.md) for the original assumptions and line numbers.
