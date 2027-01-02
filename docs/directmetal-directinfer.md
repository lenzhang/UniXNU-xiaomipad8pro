<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# DirectMetal Pack and DirectInfer OS Contract

The main build consumes the verified prebuilt GPU userland pack from [DirectMetal](https://github.com/lenzhang/DirectMetal), while OS-level Hexagon NPU and FastRPC drivers build natively from this repository and expose a stable public userland contract for [DirectInfer](https://github.com/lenzhang/DirectInfer) and unmodified `llama.cpp`.
Kernel extensions and ABI headers remain under `package/`. A KC build needs neither an enhancement pack nor a source submodule.

[feeds.toml](../feeds.toml) pins the public `DirectMetal` release, both SHA-256 digests (`pack_sha256` and `manifest_sha256`) and the kernel user-client ABI.

* **DirectMetal** (`feeds.toml` pack `directmetal`) requires A830 user-client ABI 6. It supplies the signed
  `NativeAdrenoMetal6.bundle`, its Direct and compiler libraries and 15 Metal shader libraries.
* **Built-in OS NPU & FastRPC (`piano-ane-helper` and `piano-fastrpc-tools`)** build from source in `tooling/native/npu`
  and `tooling/native/fastrpc` as part of base userland (`configs/userland.toml`). They stage:
  * Core ML / Apple Neural Engine bridge: `/usr/local/libexec/{piano-aned-helper,piano-ane-cpu,piano-ane-dsp}` and
    `/private/var/piano/npu-dsp/libpiano_npu_skel.so` (PianoAne control ABI 2).
  * Public FastRPC C/C++ contract: `/usr/local/lib/libcdsprpc.dylib`, `/usr/local/lib/libcdsprpc.so -> libcdsprpc.dylib`,
    the six BSD-3 Qualcomm headers in `/usr/local/include/piano-fastrpc/` (`remote.h`, `remote64.h`, `rpcmem.h`,
    `dspqueue.h`, `AEEStdDef.h`, `AEEStdErr.h`) and our `fastrpc_import.h` ([read-only imports](drivers/cdsp.md)), `/usr/local/libexec/piano-fastrpc/{piano-fastrpc-hello,piano-fastrpc-dspqueue}`,
    and `/usr/local/lib/piano-dsp` (`root:admin`, `0775`) for application DSP skeletons ([cdsp.md](drivers/cdsp.md)).
* **DirectInfer** ([github.com/lenzhang/DirectInfer](https://github.com/lenzhang/DirectInfer)) is a standalone inference
  engine and `llama.cpp` Hexagon HTP integration repository that links/dlopens `/usr/local/lib/libcdsprpc.so`, compiles
  against `/usr/local/include/piano-fastrpc`, and places DSP skeletons in `/usr/local/lib/piano-dsp`. Passing the legacy
  `--pack directinfer` flag to `piano-update` prints a retirement notice and exits cleanly without modifying the system.

## Stage on the host

From the repository root, use Python 3.11 or newer. The staging commands fetch the pinned `DirectMetal` pack as needed
and build the NPU and FastRPC userland units natively.

```sh
python3 tooling/build/fetch-enhancement-packs.py
bash tooling/pipeline/bundle.sh out/metal
python3 tooling/userland/stage.py --live out/userland/live
```

For offline use set `PIANO_PACKS_DIR` to a directory containing `directmetal-<version>-arm64e.tar.gz` and
`directmetal.manifest.json`, either together or under `directmetal/`. The fetcher checks the supplied files and the local
cache before downloading a missing or invalid file. Use `--cache-dir DIR` to change the default `out/packs`, or
`--pack directmetal` explicitly. The fetcher checks both digests, the manifest, every member, the release guard and the
local ABI headers before publishing `<cache>/directmetal/verified/`.

On macOS `bundle.sh` checks the signature with `codesign --verify --deep --strict`, checks paths and stages the selected
bundle under `pure-direct/` with the libraries, shaders and checksums alongside it.

Use `--dist DIR` on the fetcher or `--enhancement-packs` on the maintenance packer to copy the verified `DirectMetal`
archive and manifest for distribution. Release CI uses `INCLUDE_ENHANCEMENT_PACKS=1`. The standalone
`pack-enhancement-packs.py` remains for packaging compatibility tests.

## Change DirectMetal on the tablet

A newer driver comes with a full system update. WindowServer loads only a driver whose CDHashes are in the trust cache beside the
kernel, which a full update writes. `--pack` takes a pack that is in there, such as the system's own, and refuses any other before it
changes a file. Legacy `.tar.zst` needs `zstd`.

```sh
sudo piano-update install --pack directmetal --from ./packs --manifest-sha256 "$METAL_SHA256"
```

`./packs` holds the archive and its manifest. Manifests are unsigned: take `METAL_SHA256` from the feed's `manifest_sha256` or a
release's `SHA256SUMS`. `--dry-run` only checks. Restart afterwards: until then every program, new ones too, keeps the
whole old driver. The pack stays until the next full update.

## No desktop after a pack

`v1.3.1` and older do not check. A DirectMetal of another version than the one the system came with (1.3.0 on `v1.2.x`, 1.3.7 on `v1.3.1`) takes the desktop away at the next restart. A full
update to a newer version repairs it and keeps your data, without the desktop too: use the maintenance installer (boot menu) or a
computer ([README](../README.en.md)). Over SSH, this puts the own driver back:

```sh
sudo rm /private/var/piano/userland/manifest.packs.tsv
sudo sh /private/var/piano/userland/install.sh --live && sudo shutdown -r now
```
