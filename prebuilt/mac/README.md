<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Ready-made outputs that only a Mac can make

Everything here is made from this repository's own sources by `tooling/release/mac-prebuilt.py cut --in-repo`. Do not edit it by hand.
`manifest.json` has the SHA-256 of every source and every file and the versions of the tools. Two cuts with the same tools give the same
bytes, whatever folder the checkout is in. `mac-prebuilt.py status --in-repo` checks the folder on any computer.

| Folder | Made from | Licence |
| --- | --- | --- |
| `metallib/` | the 14 `.metal` files and `generic_private.ll` below `tooling/metal/direct-a830/`, by `metal`, `llvm-as` and `metallib` | MIT |
| `camera/` | `tooling/camera/extension/PianoCameraExtension.m` and its headers, by `clang` and `codesign -s -` | as `tooling/camera/extension/NOTICE` |
| `iig/` | our own `.iig` files; there are none today, so there is no such folder | |

**The camera extension here cannot be installed as it is.** Its signature is ad hoc: no certificate, no team, and its group and Mach
service have no team prefix. `package-camera.py --adhoc` wraps these exact bytes in `PianoCamera.app` and `PianoCameraCapture.app`,
also ad hoc with no Team ID (with no `PIANO_CAMERA_TEAM`, plain `package-camera.py` does the same); `stage.py` trusts the host and
extension CDHashes. `sysextd` accepts an ad-hoc extension when the ADT sets `CSR_ALLOW_UNTRUSTED_KEXTS` (`lp-sip0` bit 0; see
`docs/drivers/camera.md`). A team-signed package is still what `PIANO_CAMERA_TEAM` and the owner's Apple Development identity make.

## What may not be here

- Anything of Apple's: SDK, KDK or IPSW files, and what `iig` makes of the kernel's `.iig` files. Those are Apple's sources (APSL), and
  the output repeats their text and licence header. They stay in the private inputs store (`pins/linux-inputs.lock`).
- Firmware, benchmark programs, certificates, a Team ID, a name, an address, a home folder's path.
- `.air` files: `metal` writes the source's full path into them. `metallib` drops it.

`cut` and `status` look inside every file for these and refuse it: git and `scripts/ci/privacy-scan.py` do not look inside binaries.

## What still needs a Mac

| Part | Why |
| --- | --- |
| The kernel's `iig` outputs and the SDK headers | Apple's; packed once with `build-linux --pack` |
| GPU userland: Metal bundle, Direct library | arm64e programs linked with Apple's frameworks, `codesign`, and a test on the Mac's GPU. Most of the code is Mesa's and the shader translator's, so it is not vendored; its shaders are here |
| Camera package (`PianoCamera.app`, `PianoCameraCapture.app`) | the two apps compiled by `package-camera.py`; `--adhoc` needs no team, `PIANO_CAMERA_TEAM` signs with a developer's team |
| Host tests that need Apple's frameworks | `tooling/pipeline/linux/mac-suites.sh` |
