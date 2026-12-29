<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# DirectMetal and DirectInfer

Each pack ships as `<name>-<version>-arm64e.tar.gz` beside `<name>.manifest.json`. The manifest records the target architecture,
required kernel interface, archive SHA-256 and each file's relative path, size and SHA-256. Both use sources in this checkout.

* **DirectMetal** carries the signed NativeAdrenoMetal bundle for Metal 3/4, its Direct library, the out-of-process compiler
  `libpiano_a830_compiler.dylib` and the 15 shaders from `prebuilt/mac/metallib`. Pass `--shaders DIR` to override shaders by name.
* **DirectInfer** carries `piano-aned-helper`, its CPU and Hexagon HMX/HVX workers for Core ML/ANE, the open DSP skeleton,
  and FastRPC libraries and tools. Optional `qwen4-infer`, `mlx` and `llama.cpp` files or directories under the input root are
  for deployable tools and configs only. Keep model weights, framework source trees and the tablet's own DSP runtime out of them.

## Build on the host

Use Python 3.11+. Supply either input, or both as shown. Omit `--version` to use `VERSION`.
Use the signed bundle from the Metal build. These commands build DirectInfer's required inputs on a Mac with Hexagon LLVM and LLD.

```sh
bash tooling/native/npu/anehelper/build-anehelper.sh out/piano-ane
bash tooling/native/npu/dsp-skel/build-skel.sh out/piano-ane/libpiano_npu_skel.so
bash tooling/native/fastrpc/build-fastrpc.sh
python3 tooling/release/pack-enhancement-packs.py --dist out/packs --version 1.0 \
  --metal out/metal/NativeAdrenoMetal6.bundle --infer out
```

A maintenance build can add `--enhancement-packs --infer out` to also pack its `--metal` input and DirectInfer.
For a draft release, set `PIANO_ENHANCEMENT_URL` and `PIANO_ENHANCEMENT_SHA256` for a tar.gz with the bundle at its root
and/or `infer/{piano-ane,fastrpc,...}`. CI checks the input digest, runs the packer and includes the products in `SHA256SUMS`.

## Install in macOS on the tablet

The pack-aware `piano-update` uses stock macOS tools, including `/usr/bin/tar`. No Python installation is needed.
New manifests specify `"archive_format": "tar.gz"`. Legacy manifests without that key describe `.tar.zst` packs.
Those require `zstd` on the tablet and can still be built with `--compression zstd` on a host with `zstd` installed.

Copy the selected archive and manifest into one local directory. These manifests are unsigned. Take the manifest digest from
a trusted release's `SHA256SUMS`, especially when the files reside on Shared. Set the variables below to the respective digests.

```sh
sudo piano-update install --pack directmetal --from ./packs --manifest-sha256 "$METAL_SHA256"
sudo piano-update install --pack directinfer --from ./packs --manifest-sha256 "$INFER_SHA256"
```

Add `--dry-run` to verify only. The updater checks the running A830 user-client ABI via `MetalPluginName` or the PianoAne
control ABI via `machdep.piano_ane_state`. A mismatch stops the install. A matching pack updates only its userland files,
without a maintenance boot, ESP, kernel or trust-cache write. Use builds already trusted by the running system for platform
processes. Reopen applications or restart affected services to load changed code. The pack stays with this userland stage
across boots. A full OS update installs its own stage, after which compatible packs can be applied again.
