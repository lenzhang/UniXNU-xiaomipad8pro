# Origin of `tooling/linux-build` (volumes, trust cache and ESP on Linux)

The architecture and the ported tools come from `yzddmr6/onepluspad-2pro-macos`, the proven Linux build
of the same 27.3 line. Every file here is adapted to piano paths and inputs; each file keeps its SPDX
license and an `Origin:` line naming the source file there.

| File here | Source in `onepluspad-2pro-macos` | License |
| --- | --- | --- |
| `preflight.py` | `tools/build-support/preflight.py` | BSD-2-Clause-Patent |
| `apple_aea.py` | `tools/apple_aea.py` | GPL-2.0-only |
| `trust_gate.py` | `image/trust_gate.py` | BSD-2-Clause-Patent |
| `macho_inventory.c` | `image/macho_inventory.c` | BSD-2-Clause-Patent |
| `Dockerfile` (the installer's build container) | `tools/build-support/Dockerfile` | BSD-2-Clause-Patent |
| `build_linux.py` | stage decomposition of `tools/build/` (volumes.py) and `image/` (assemble_root.py) | BSD-2-Clause-Patent |
| `apfs_vm.py` | `image/apfs_vm.py`; the seeded home and the account's overlay follow `image/data-template.sh` and `stage_data` of `image/build_volumes.py` (`8ba1bacd308cd8c9f370867ffa0f331450a854c4`) | BSD-2-Clause-Patent |
| `patches/apfsprogs-root-owner.patch` | `image/patches/apfsprogs-root-owner.patch` | GPL-2.0-only |
| `patches/linux-apfs-rw-archive-flags.patch` | `image/patches/linux-apfs-rw-archive-flags.patch` | GPL-2.0-only |
| `tests/test_linux_build_phase1.py` | new host unit tests for the ported pieces | BSD-2-Clause-Patent |
| `tests/test_linux_build_phase2.py` | new host unit tests for the Phase 2 pieces | BSD-2-Clause-Patent |
| `tests/test_linux_build_helpers.py` | new host unit tests for the helpers below | BSD-2-Clause-Patent |

## Helpers ported from `Snapdragon8Elite-Hackintosh` (MIT, v0.7.5 line)

The Linux build helpers below are adapted from `mccding/Snapdragon8Elite-Hackintosh` (MIT License,
Copyright (c) 2026 mccding and the Snapdragon8Elite-Hackintosh contributors); each file carries an
SPDX MIT header, a copyright line and an `Origin:` line. `configs/profiles/piano-120hz-v2.toml` is the
same repository's baseline boot-arguments profile for `deploy-esp-multiboot.py`.

| File here | Source in `Snapdragon8Elite-Hackintosh` | License |
| --- | --- | --- |
| `sign_macho_4k.py` | `tooling/k27/sign_macho_4k.py` | MIT |
| `extract-macos-sdk.py` | `tooling/linux/extract-macos-sdk.py` | MIT |
| `gpt-layout.py` | `tooling/linux/gpt-layout.py` | MIT |
| `deploy-esp-multiboot.py` | `tooling/linux/deploy-esp-multiboot.py` | MIT |
| `standalone_trust.py` | `tooling/k273/make-trust.py` (`--standalone`) and `tooling/k27/trust_helpers.py` (`cdhash`, `make_v2_module`, `check_v2_module`, `pack_bundle`, `unpack_bundle`) | MIT |

`apple_aea.py` itself derives from GunyahVM's macOS input code (`src/gunyahvm/macos_aea.py`); its format
and key derivation follow blacktop/ipsw's `pkg/aea` (MIT), reimplemented. `apfs_vm.py`'s one-volume-at-a
-time helper pattern follows GunyahVM's macOS assembly helper and macOS-DroidVM's make-macos-disk.py.
The pinned URLs, commits and SHA-256 values in `pins/linux-build.lock.toml` are the ones that repository
pins for the 27.3 line (apfsprogs, linux-apfs-rw and the helper-VM kernel); piano's own IPSW members
are pinned by this repository in `tooling/repro/pins.json`. The compilers' image of the kernel and the kexts is `tooling/pipeline/linux/Dockerfile`.
