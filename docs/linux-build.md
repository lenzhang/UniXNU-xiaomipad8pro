<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Building on an x86_64 Linux computer

`tooling/pipeline/build-linux` compiles the kernel, the native kexts and the kernel collection on an x86_64 Linux computer, in a
container. A Mac finishes the build in a few minutes. The result is the same `out/ready/<sha>/` folder and manifest as a build made
on the Mac alone with `tooling/pipeline/build`.

**State on 2026-12-27: written and tested on a Mac, never yet run on Linux.** The first run below is also its first real test.

## Who does what

| Part | Where | Why |
| --- | --- | --- |
| Kernel, kexts and their host tests, collection | Linux | Open-source clang 21, Apple's open-source linker (cctools-port) and Python. No `kmutil`, no `codesign` |
| Host tests that use Apple's frameworks | Mac | `tooling/pipeline/linux/mac-suites.sh` |
| GPU userland (Metal driver bundle) | Mac | Uses `metal`, `metallib`, `codesign` and a test on the Mac's GPU. Kept in a cache, rebuilt only when its inputs change |
| Tablet kits, manifest | Mac | Read the state of the installed tablets. Seconds |

The Linux computer needs no `/dev/kvm` for this.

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

On the Linux computer (Ubuntu 24.04 or later, 16 GB of memory, about 40 GB free):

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
private firmware settings and the Mac refuses it, because its inputs differ.

The last line must be `built <folder> (kernel <UUID>, <seconds> s)`. The folder holds:

| Path | Content |
| --- | --- |
| `kernel/` | `K.macho` and its records |
| `out/k27/` | `kc-k27-native.bin`, its native list, the kext descriptors |
| `out/firmware/` | the firmware the collection pins. It can hold the owner's settings: keep the folder private |
| `build.json`, `SHA256SUMS` | commit, input digests, checksums |

A failure ends with `red <sha>: <step>` and the name of the log.

## Every later build

From the Mac, with SSH access to the Linux computer:

```sh
tooling/pipeline/build-linux --on HOST:FOLDER [REV]
```

This sends the commit, builds there, builds the GPU userland on the Mac at the same time, copies the folder back, checks every
checksum and input digest, and runs the normal `build`. `--take FOLDER` does the second half for a folder copied by hand.

## Same bytes?

No. Linux uses another compiler and linker version, so a Linux kernel or kext differs from a Mac one in code and size. Two builds of
one commit are the same program, not the same file. `kc-provenance.json` and the kernel's `record.json` say which computer built it.
The tablet's smoke test decides whether a Linux build may be installed. Never mix the kernel of one build with the kexts of another.

## Volumes, trust cache and ESP

`tooling/linux-build/build_linux.py` has separate stages for the system volumes on Linux. They have host unit tests and no recorded
end-to-end run. They start from a collection made by `build-linux`:

```sh
python3 tooling/linux-build/build_linux.py build --stage all --dry-run \
  --inputs /path/to/inputs --output /path/to/out --collection /path/to/out/k27/kc-k27-native.bin \
  --panel boe --unique-chip-id <16 hex digits> --trust-bundle /path/to/base.trustcache
```

- `preflight` lists missing programs, KVM, disk space and inputs. These stages need `/dev/kvm`: a disposable virtual machine writes the
  APFS volumes.
- `adt` makes the device tree. `--panel boe|csot` names the panel variant.
- `apfs` makes the SystemOS and Data volumes and the root image ([apfs_vm.py](../tooling/linux-build/apfs_vm.py)).
- `trust` scans every Mach-O file of the volumes and writes the trust cache ([trust_gate.py](../tooling/linux-build/trust_gate.py)). An
  unsigned ARM64 program stops it.
- `esp` puts the collection, the device tree and the trust cache into a FAT image.
- `apple_aea.py` decrypts Apple's encrypted IPSW members on any computer.

Tests: `python3 tooling/linux-build/tests/test_linux_build_phase1.py`, `…_phase2.py` and `python3 tooling/pipeline/linux/test-linux.py`.
Origins and licences: [NOTICE](../tooling/linux-build/NOTICE.md) and the root [NOTICE](../NOTICE.md).
