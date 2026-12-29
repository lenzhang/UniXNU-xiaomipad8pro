<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# DirectMetal and DirectInfer

The main build consumes verified prebuilt userland from [DirectMetal](https://github.com/lenzhang/DirectMetal) and [DirectInfer](https://github.com/lenzhang/DirectInfer).
Kernel extensions and ABI headers remain under `package/`. A KC build needs neither an enhancement pack nor a source submodule.

[feeds.toml](../feeds.toml) pins the public v1.0.0-rc releases, both SHA-256 digests for each pack and the kernel interfaces.

* **DirectMetal** requires A830 user-client ABI 6. It supplies the signed `NativeAdrenoMetal6.bundle`, its Direct and
  compiler libraries and 15 Metal shader libraries.
* **DirectInfer** requires PianoAne control ABI 2. It supplies `piano-aned-helper`, `piano-ane-cpu`, `piano-ane-dsp`,
  `libpiano_npu_skel.so`, `libcdsprpc.dylib`, `piano-fastrpc-hello` and `piano-fastrpc-dspqueue`.
  The tablet's own DSP runtime and model weights stay separate.

## Stage on the host

From the repository root, use Python 3.11 or newer. The staging commands fetch their own packs as needed.

```sh
python3 tooling/build/fetch-enhancement-packs.py
bash tooling/pipeline/bundle.sh out/metal
python3 tooling/userland/stage.py --live out/userland/live
```

For offline use set `PIANO_PACKS_DIR` to a directory containing each `<name>-<version>-arm64e.tar.gz` and
`<name>.manifest.json` pair, either together or under `<name>/`. The fetcher checks the supplied files and the local
cache before downloading a missing or invalid file. Use `--cache-dir DIR` to change the default `out/packs`, or
`--pack directmetal` or `--pack directinfer` to select one. The fetcher checks both digests, the manifest, every member,
the release guard and the local ABI headers before publishing `<cache>/<name>/verified/`.

On macOS `bundle.sh` checks the signature with `codesign --verify --deep --strict`, checks paths and stages the selected
bundle under `pure-direct/` with the libraries, shaders and checksums alongside it. The userland stager installs
the two DirectInfer units, `piano-ane-helper` and `piano-fastrpc-tools`.

Use `--dist DIR` on the fetcher or `--enhancement-packs` on the maintenance packer to copy the original verified
archives and manifests for distribution. Release CI uses `INCLUDE_ENHANCEMENT_PACKS=1`. The standalone
`pack-enhancement-packs.py` remains for packaging compatibility tests.

## Install in macOS on the tablet

The pack-aware `piano-update` uses stock macOS tools, including `/usr/bin/tar`. No Python installation is needed.
New manifests specify `"archive_format": "tar.gz"`. Legacy manifests without that key describe `.tar.zst` packs.
Those require `zstd` on the tablet and can still be built with `--compression zstd` on a host with `zstd` installed.

Copy the selected archive and manifest into one local directory. These manifests are unsigned. Take the manifest digest from
the trusted feed's `manifest_sha256` or a trusted release's `SHA256SUMS`, especially when the files reside on Shared. Set the variables below to the respective digests.

```sh
sudo piano-update install --pack directmetal --from ./packs --manifest-sha256 "$METAL_SHA256"
sudo piano-update install --pack directinfer --from ./packs --manifest-sha256 "$INFER_SHA256"
```

Add `--dry-run` to verify only. The updater checks the running A830 user-client ABI via `MetalPluginName` or the PianoAne
control ABI via `machdep.piano_ane_state`. A mismatch stops the install. A matching pack updates only its userland files,
without a maintenance boot, ESP, kernel or trust-cache write. Use builds already trusted by the running system for platform
processes. Reopen applications or restart affected services to load changed code. The pack stays with this userland stage
across boots. A full OS update installs its own stage, after which compatible packs can be applied again.
