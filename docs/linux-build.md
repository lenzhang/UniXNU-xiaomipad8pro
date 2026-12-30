<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Building on a Linux computer

`tooling/pipeline/build-linux` compiles the kernel, the native kexts and the kernel collection on a Linux computer, in a
container. The result is the same `out/ready/<sha>/` folder and manifest as a build made on the Mac alone with `tooling/pipeline/build`.

**State on 2026-12-27:** one x86_64 Linux computer (`leopc`: Ubuntu 24.04 in WSL 2, 32 threads, 30 GB visible).

- Ran at commit `79758c4eb`: `--setup`, every kext builder with its host tests, the kernel (36 to 38 seconds) and the whole collection:
  130 members, including `FairPlayIOKit`. The collection `out/k27/kc-k27-native.bin` is 109510656 bytes, SHA-256
  `e0ae2566597cc93776956c90a2dbba7f2f528af35e20429cac773cbdfdefa659`. A first run takes about 15 minutes; with everything cached it
  took 36 s. It was built without the owner's private settings. The Mac half's 8 suites passed at the same commit.
- Ran: every stage of the [volumes, trust cache and ESP](#volumes-trust-cache-and-esp) with the earlier trial collection (without
  `FairPlayIOKit`); not yet repeated with the 130-member collection.
- Ran under an arm64 emulator: the container image (from `8c601555e`; two stand-in headers changed since) and one kext, PianoIR. Its
  objects were the same bytes as on x86_64.
- On 2026-12-28 the collection of `79758c4eb`, the first one tried on a tablet, did not start: the boot loader refuses a collection whose
  kernel is not marked for the kernel's pointer signing, and upstream clang marks every object as a user program's. `linux/apple-tool` now
  marks kernel objects as Apple's clang does, and `check-kc-output.py` applies the loader's rule to every collection.
- Not run: a start on a tablet with that correction, an install without a Mac from end to end, and `--on` and
  `--take` with that computer. `--on` needs an SSH login that ends in a
  Linux shell; a login that ends in the Windows command prompt does not work.
- `OSMemberFunctionCast` of a virtual function: upstream clang lacks `__builtin_load_member_function_pointer`, so it gives a thunk.
  k27 0211 makes `OSMetaClassBase::_ptmf2ptf` resolve the thunk to the object's vtable entry, host-tested with Apple clang and
  upstream clang (`tooling/k27/test-k27-osmemberfunctioncast.py`); `IOServicePM`'s overridden `powerChangeDone` comparison is
  expected to match the Apple-clang kernel. Not yet verified on a tablet.

## Who does what

| Part | Where | Why |
| --- | --- | --- |
| Kernel, kexts and their host tests, collection | Linux | Open-source clang 21, Apple's open-source linker (cctools-port) and Python. No `kmutil`, no `codesign` |
| Host tests that need Apple's frameworks or run a driver's AArch64 instructions; all of the GPU driver's | Mac | `tooling/pipeline/linux/mac-suites.sh` |
| GPU userland (Metal driver bundle) | Mac | Stages the [verified DirectMetal pack](directmetal-directinfer.md) and checks its signature with `codesign` |
| Tablet kits, manifest | Mac | Read the state of the installed tablets. Seconds |

The Linux computer needs no `/dev/kvm` for this. One definition ([Dockerfile](../tooling/pipeline/linux/Dockerfile)) makes the container
image for x86_64 and for arm64: Ubuntu's packages exist for both, and Apple's open-source linker tools are built from source in it.

## What the repository has ready made

`prebuilt/mac/` holds 15 shader libraries (`.metallib`) from the DirectMetal pack for compatibility and the camera
extension, signed ad hoc. [Its README](../prebuilt/mac/README.md) says what may go there and what may not.

```sh
python3 tooling/release/mac-prebuilt.py status --in-repo   # any computer: 0 fresh, 1 stale, 2 a file is damaged or not allowed
python3 tooling/release/mac-prebuilt.py cut --in-repo      # Mac: make all of it again after a source changed
```

The shaders' input is `feeds.toml`: a commit that pins another DirectMetal release needs `cut --in-repo` too, or
`tooling/release/test-mac-prebuilt.py` is red from then on.

`build-linux` checks the folder first and refuses a damaged one. The kernel, kexts and collection use neither the shaders nor the
extension; those are for the GPU userland and the camera package, which a Mac still finishes. `build-linux` would take `iig` outputs from
`prebuilt/mac/iig` in place of `iig.tar`, if they covered every `.iig` file of the kernel. They do not: the kernel's 19 `.iig` files are
Apple's, and `iig` copies their text and licence header into its output. **`iig.tar` from the private store is still needed.**

## Apple's files

The build reads SDK headers, Kernel Debug Kit headers, Apple's kernel collection and the output of Xcode's DriverKit generator `iig`.
They come from the owner's private inputs store. The repository has only their digests: `pins/inputs.lock` and
`pins/linux-inputs.lock`. Nobody may publish them, and the container image contains none of them.

Apple's Xcode licence allows its software only on Apple-branded computers. Copying SDK headers to a PC is therefore the owner's
decision. The lane cannot work without them.

## First run

On the Mac, once, and again when `build-linux` says that an `.iig` file changed:

```sh
tooling/pipeline/build-linux --pack /path/to/inputs-store
```

On the Linux computer (Ubuntu 24.04 or later, 16 GB of memory, 40 GB free on the disk, about 32 GB of it for the volumes):

```sh
sudo apt install docker.io git python3
sudo usermod -aG docker $USER        # then log out and in
git clone <your copy of this repository> piano && cd piano
tooling/pipeline/build-linux --check                 # lists everything that is missing
tooling/pipeline/build-linux --setup /path/to/inputs-store    # a folder, or the address inputs-serve prints
tooling/pipeline/build-linux --check                 # must now say: ready: piano-build:<16 digits>
tooling/pipeline/build-linux
```

`PIANO_OWNER` before `--setup` names the owner's private folder, as for the development bootstrap. Without it the collection has no
private firmware settings and the Mac refuses it, because its inputs differ. It also lacks one of the 153 feature markers, the one of
`mic-ns.bin`.

The last line must be `built <folder> (kernel <UUID>, <seconds> s)`. The folder holds:

| Path | Content |
| --- | --- |
| `kernel/` | `K.macho` and its records |
| `out/k27/` | `kc-k27-native.bin`, its native list, the kext descriptors |
| `out/firmware/` | the firmware the collection pins. It can hold the owner's settings: keep the folder private |
| `build.json`, `SHA256SUMS` | commit, input digests, checksums |

A failure ends with `red ...` and names the log.

## Every later build

From the Mac, with SSH access to the Linux computer:

```sh
tooling/pipeline/build-linux --on HOST:FOLDER [REV]
```

This sends the commit, builds there, builds the GPU userland on the Mac at the same time, copies the folder back, checks every
checksum and input digest, and runs the normal `build`. `--take FOLDER` does the second half for a folder copied by hand.

## Same bytes?

No. Linux uses another compiler and linker version, so a Linux kernel or kext differs from a Mac one in code and size. Two Linux
builds of one commit have identical kext objects; the kernel holds its build time, so it and the collection differ in 20 bytes. The
collection's `kc-provenance.json` and the Linux folder's `build.json` say which computer built it.
The tablet's smoke test decides whether a Linux build may be installed. Never mix the kernel of one build with the kexts of another.

## Volumes, trust cache and ESP

`tooling/linux-build/build_linux.py` makes the system volumes, the trust cache and the boot files on Linux. It starts from a collection
made by `build-linux`:

```sh
sudo apt install qemu-system-x86 busybox-static gcc-13 make mtools cpio libelf1t64 curl
sudo usermod -aG kvm $USER           # then log out and in
UNIXNU_RESEARCH=~/piano-dev/linux/sources python3 tooling/linux-build/build_linux.py build --stage all \
  --inputs /path/to/inputs --output /path/to/out --collection /path/to/out/k27/kc-k27-native.bin \
  --panel boe --unique-chip-id <16 hex digits> --trust-bundle /path/to/base.trustcache
```

The inputs folder holds three disk images of the 27.3 IPSW, decrypted with `apple_aea.py`, in `apple/<build>/` where `<build>` is the
selected macOS build (`tooling/repro/pins.json`, or the document `K273_PINS` names): `OS.dmg` (the largest), `SystemOS.cryptex.dmg`
and `App.cryptex.dmg`. They are checked against that build's member pins (`decrypted.sha256` where the member is encrypted) before
the `apfs` and `trust` stages plan. `--dry-run` prints every command and runs nothing.

- `preflight` lists missing programs, KVM, disk space and inputs. A disposable virtual machine writes the APFS volumes, so `/dev/kvm` is
  needed. The virtual machine's kernel comes from Ubuntu's archive and is checked against `pins/linux-build.lock.toml`.
- `adt` makes the device tree in the container. `--panel boe|csot` names the panel variant.
- `apfs` makes the SystemOS and Data volumes and the root image ([apfs_vm.py](../tooling/linux-build/apfs_vm.py)).
- `trust` scans every Mach-O file of the volumes and writes the trust cache ([trust_gate.py](../tooling/linux-build/trust_gate.py)). An
  unsigned ARM64 program stops it.
- `esp` puts the collection, the device tree and the trust cache into a FAT image.

`--account RECIPE.toml` gives the new Data volume its first account, an administrator, and marks the setup as done
([account_seed.py](../tooling/userland/account-setup/account_seed.py)). Without it Setup Assistant runs at the first start. Everything but
`user` and `password` is optional; the default is Simplified Chinese, `zh_CN`, the region's time zone and no automatic login:

```toml
[settings]
user = "me"
password = "..."
language = "en"
locale = "en_US"
time_zone = "America/New_York"
auto_login = false
```

The file holds a password: give it mode 0600 and keep it out of the repository, logs and the ESP. The plan names only its path, and
`data.img` holds only a salted verifier and gets mode 0600.

On 2026-12-27 each stage ran by its own name (`--stage preflight`, `adt`, `apfs`, `trust`, `esp`), without `--account`, with the
trial collection (without `FairPlayIOKit`), in about 7 minutes:
`apfs` and `trust` took 3 minutes each. `apfsck` found no fault in the SystemOS and Data volumes, and the trust cache covers 15793 Mach-O
slices with none missing. The output needs 32 GB on the disk. Nothing made this way has been started on a tablet.

### Single tools

These come from Snapdragon8Elite-Hackintosh (MIT). They are plain Python and need no container. The stages above do not call them.

| Tool in `tooling/linux-build/` | What it does |
| --- | --- |
| `sign_macho_4k.py` | Signs a Mach-O file ad hoc with 4 KiB pages, checks a signature, prints the CDHash |
| `extract-macos-sdk.py` | Takes the macOS SDK out of a Command Line Tools `.pkg`: a local file, or Apple's public download with `--fetch-apple-cdn` |
| `standalone_trust.py` | Makes a base trust bundle from the three trust caches of the 27.3 IPSW and your own programs. `--trust-bundle` takes it |
| `gpt-layout.py` | Reads a partition table and plans the sizes. It writes nothing to the disk |
| `deploy-esp-multiboot.py` | Copies the boot files and the menu to a mounted ESP, keeps a backup and reads everything back |

Tests: `python3 tooling/linux-build/tests/test_linux_build_phase1.py`, `…_phase2.py`, `…_helpers.py` and `python3 tooling/pipeline/linux/test-linux.py`.
Origins and licences: [NOTICE](../tooling/linux-build/NOTICE.md) and the root [NOTICE](../NOTICE.md).
