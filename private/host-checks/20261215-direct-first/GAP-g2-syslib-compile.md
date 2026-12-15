# GAP-g2 system metallib compile inventory

The arm64 Direct host run covered all 26 input libraries from the prior inventory.
The batch driver compiled each vertex or fragment on its own under the neutral
single-sample graphics profile, then passed the SPIR-V to Direct's NIR and ir3
compiler. Compute used the existing linked AIR entry with a 32×1×1 threadgroup,
A830 ray tracing enabled, and an empty linked-functions list. Both paths received
typed zeros for declared indexed function constants. The pinned metal2vulkan
revision is `624bab3918de5b978e1101517abca2b4fa426565`, with the Direct build patches.

## Initial per-library counts

The run produced **2,972 OK, 745 FAIL, and 6,711 SKIP** across 10,428 rows.
SKIP comprises 6,702 visible entries and 9 containers that yielded no parsable AIR.
The 745 failures include 651 reported by the AIR translation entry and 94 by
SPIR-V-to-NIR lowering.

| Library | Functions | OK | FAIL | SKIP | Reason for SKIP |
| --- | ---: | ---: | ---: | ---: | --- |
| SkyLightShaders | 33 | 30 | 3 | 0 | |
| QuartzCore-default | 0 | 0 | 0 | 1 | Fat archive |
| CoreImage | 0 | 0 | 0 | 1 | Fat archive |
| CoreImage-CIPortraitBlurStitchableV2 | 35 | 0 | 0 | 35 | Visible entries |
| CoreImage-CIPortraitBlurStitchableV3 | 7 | 0 | 0 | 7 | Visible entries |
| CoreImage-ci_filters | 0 | 0 | 0 | 1 | MTLB 2.9 container refused |
| CoreImage-ci_filters_stitchable | 566 | 0 | 0 | 566 | Visible entries |
| CoreImage-ci_raw | 0 | 0 | 0 | 1 | MTLB 2.9 container refused |
| CoreImage-ci_raw_stitchable | 212 | 0 | 0 | 212 | Visible entries |
| CoreImage-ci_stdlib | 0 | 0 | 0 | 1 | MTLB 2.9 container refused |
| CoreImage-ci_stdlib_h | 0 | 0 | 0 | 1 | MTLB 2.9 container refused |
| CoreImage-ci_stdlib_stitchable | 232 | 0 | 0 | 232 | Visible entries |
| CoreImage-ci_stdlib_stitchable_h | 232 | 0 | 0 | 232 | Visible entries |
| CoreImage-ci_ubershader | 90 | 0 | 90 | 0 | |
| CoreImage-ci_uberwrapper | 973 | 0 | 0 | 973 | Visible entries |
| CoreImage-ci_uberwrapper_bin | 0 | 0 | 0 | 1 | Fat archive |
| CoreImage-coreui_archive_bin | 0 | 0 | 0 | 1 | Fat archive |
| CoreImage-default | 60 | 56 | 4 | 0 | |
| CoreImage-ubershader_archive_bin | 0 | 0 | 0 | 1 | Fat archive |
| MPSCore-default | 4,470 | 50 | 6 | 4,414 | Visible entries |
| MPSFunctions-default | 31 | 0 | 0 | 31 | Visible entries |
| MPSImage-default | 1,837 | 1,699 | 138 | 0 | |
| MPSMatrix-default | 159 | 159 | 0 | 0 | |
| MPSNDArray-default | 522 | 174 | 348 | 0 | |
| MPSNeuralNetwork-default | 894 | 738 | 156 | 0 | |
| MPSRayIntersector-default | 66 | 66 | 0 | 0 | |
| **Total** | **10,419** | **2,972** | **745** | **6,711** | **6,702 functions and 9 files** |

QuartzCore's 188,434,960-byte `default.metallib` starts with `cafebabe`. The
inventory loader tries an MTLB metallib or bare AIR and fails before enumerating
entries (`tooling/metal/direct-a830/render/air.rs:29`). The count for this library
is therefore one container SKIP and zero enumerated functions.

## Ranked real product causes

Ranked by the number of SkyLight and QuartzCore functions blocked, then by
total functions blocked. The ranking covers 533 compiler refusals. Paths
beginning with `crates/` refer to the pinned Direct translator sources.

1. **Framebuffer-fetch ordering — 3 SkyLight fragments.**
   `InPlaceAlphaUnpremultiply`, `InPlaceSover`, and
   `InPlaceColorOrClampEDR` read color attachment 0. The translator requires
   rasterization-order color attachment access or fragment pixel interlock
   (`crates/metal2vulkan/src/lower/fragment/color.rs:274`), and the Direct
   graphics profile advertises neither (`tooling/metal/direct-a830/gfx/air.rs:87`).
2. **Compute texel-gather offset limits — 134 kernels.**
   MPSImage accounts for 130 and CoreImage-default for 4. The initial compute
   profile set ordinary texel offset limits and left the gather range at zero
   (`tooling/metal/direct-a830/air/air.rs`). Sampling lowering compared gather
   operands against that range
   (`crates/metal2vulkan/src/lower/sampler/select.rs:871`).
3. **Unsupported sampler lowering — 122 kernels.**
   MPSNeuralNetwork accounts for 121 and MPSCore for 1. Diagnostics report
   `Lowering(Sampler)` with the AIR function, block and instruction. The
   translator uses that diagnostic for multiple sampler operations and handle
   forms (`crates/metal2vulkan/src/lower/sampler/select.rs:29`,
   `crates/metal2vulkan/src/lower/sampler/mod.rs:179`, and
   `crates/metal2vulkan/src/memory/handles.rs:293`). The TSVs identify the
   instruction sites. The diagnostic alone leaves the specific refusal
   branch unresolved.
4. **Unsupported Direct compute push-data reads — 94 kernels.**
   MPSNDArray accounts for 60, MPSNeuralNetwork for 28, and MPSImage for 6.
   Direct accepts its resident-table root and reads that fit its reflected
   push-word layout. Other loads trigger the SPIR-V-to-NIR refusal
   (`tooling/metal/direct-a830/compiler.c:1154` and `compiler.c:1520`).
5. **Direct compute buffer ABI — 90 CoreImage `ci_ubershader` kernels.**
   Every diagnostic names buffer slot 1. The ABI admits Psb buffers and
   read-only storage descriptors that have a declared binding
   (`tooling/metal/direct-a830/air/air.rs:537`).
6. **Tensor intrinsic declaration signature — 61 MPSNDArray kernels.**
   The AIR decoder rejects 40 declarations of
   `air.init_strided_private_tensor.i32.global` and 21 of its `.local`
   form. The binder declares the signatures in
   `crates/metal2vulkan-air/src/intrinsics/objects.rs:209`. The decoder
   emits `DeclaredSignatureMismatch` at
   `crates/metal2vulkan-air/src/bitcode/function.rs:1452`.
7. **Static initializer evaluation — 11 MPSNDArray kernels.**
   The AIR constant evaluator refuses initializer instructions it cannot
   evaluate (`crates/metal2vulkan-air/src/canon/static_init.rs:107` and
   `crates/metal2vulkan-air/src/error.rs:635`).
8. **Unknown AIR intrinsics — 7 kernels.**
   Five MPSCore scans use `air.atomic.global.notify.one.simdgroup.i32`,
   one MPSImage kernel uses `air.block_read_texture_2d_array.v4f32`, and
   one MPSNDArray kernel uses `air.unpack.uint4x4.v4f16`. The lowering
   selector refuses an unresolved intrinsic
   (`crates/metal2vulkan/src/lower/select.rs:979`).
9. **Unsupported texture lowering — 7 MPSNeuralNetwork kernels.**
   The diagnostic reports `Lowering(Texture)` at the AIR instruction.
   The texture and handle paths use this diagnostic for unsupported forms
   (`crates/metal2vulkan/src/lower/texture/mod.rs:181` and
   `crates/metal2vulkan/src/memory/handles.rs:274`).
10. **Per-thread private storage limit — 3 MPSNDArray kernels.**
    Each needs 92,936 bytes against a profile limit of 16,384 bytes
    (`crates/metal2vulkan/src/lower/select.rs:1148`).
11. **Coherent memory support — 1 MPSNDArray kernel.**
    The memory-model selector requires `VulkanMemoryModel`
    (`crates/metal2vulkan/src/lower/sync/memory_model.rs:207`).

The other 212 failures require linked symbols, with 211 in MPSNDArray and one
in MPSImage. The batch passes an empty links list
(`tooling/metal/direct-a830/tools/direct-batch-compile.c:172`), so those rows
measure missing input to this run. The translator reports the missing symbol at
`crates/metal2vulkan-air/src/canon/mod.rs:1268`.

## Fix-image gate

- **S1.** All 13 SkyLight fragments previously refused with
  `UnmatchedVarying` now compile through ir3. The seven previously passing
  vertex functions still compile. The stage entry calls metal2vulkan
  `compile_stage` through `Device::compile_function`, then assigns locations
  within that stage (`tooling/metal/direct-a830/gfx/air.rs:673`,
  `crates/metal2vulkan/src/pipeline/compile/api.rs:197`, and
  `tooling/metal/direct-a830/render/standalone-stage.patch`).
- **S2.** All 10 SkyLight missing-constant rows now compile, including
  `UberCompositeVertex`. Across the old 1,454 missing-constant rows, 947
  compile and 507 reach a different refusal. The typed index enumerator
  and zero-value callback are in
  `tooling/metal/direct-a830/render/air.rs:68` and
  `tooling/metal/direct-a830/tools/direct-batch-compile.c:115`.
- **Visible entries.** All 6,702 now report `function-table entry, not a stage`
  from `tooling/metal/direct-a830/tools/direct-batch-compile.c:277`.
- The 1,855 historical successes still compile. The 157 legacy compute
  texture-view refusals also compile on this run. The current compute ABI
  gate checks comparison and slot limits at
  `tooling/metal/direct-a830/air/air.rs:486`.
- The updated and base arm64 `build.sh --test` runs had the same 116 passes,
  13 failures and 10 skips. The failure set included 12 tests that require
  an Apple Metal reference device and one source test blocked by the
  default `xcrun` Metal toolchain lookup. With the installed Metal toolchain
  selected for the rerun, both suites had 117 passes, the same 12 reference
  device failures, and 10 skips.

## Gather offset rerun

The merged arm64 host build uses the pinned Turnip gather limits of −32 and 31
from `src/freedreno/vulkan/tu_device.cc`. Both Direct profiles expose that range.
The `ir3-gather-offset` test compiles a Metal kernel and verifies that the
decoded `gather4r.o` reads both offset components, −8 and 7. A separate SPIR-V
probe verified that ir3 also passes −32 and 31 to the gather instruction.

The filtered batch rerun wrote the two library TSVs and their combined
`all.tsv` to `out/syslib-results/`. Rows were matched to the initial inventory
by function and stage within each library.

| Library | Functions | OK | FAIL | SKIP | Former gather-limit refusals now OK |
| --- | ---: | ---: | ---: | ---: | ---: |
| MPSImage-default | 1,837 | 1,833 | 4 | 0 | 128/130 |
| CoreImage-default | 60 | 60 | 0 | 0 | 4/4 |
| **Total** | **1,897** | **1,893** | **4** | **0** | **132/134** |

The two remaining gather kernels, `ExtractFeaturePoints` and
`ExtractFeaturePointsAndOrientationFused`, reach a dynamic offset check that
requires `Maintenance8` and `ShaderImageGatherExtended`. The other MPSImage
refusals are the unsupported block-read intrinsic and the missing
`color_conversion` link from the initial run. The six MPSImage kernels that
previously failed on compute push-data reads also compiled on the merged branch.

The arm64 host suite added one passing test and matched the merged baseline
for every existing test. With the installed Metal toolchain selected, the suite
reported 121 passes, 12 Apple reference device failures, and 10 skips.

## Re-run

Set `DIRECT_FIRST_RAW` to the extracted IPSW root. From the repository root:

```sh
DIRECT_A830_ARCH=arm64 DIRECT_FIRST_RESULTS="$PWD/out/syslib-results" \
  bash tooling/metal/direct-a830/tools/run-direct-batch-compile.sh
```

This run split the three largest pending MPS scans by entry range using a
local copy of the batch driver with the same translation code and ten-second
child timeout. The merged function names and stages matched the original 26
inventories in order. Three MPSNeuralNetwork rows that timed out under
concurrent load compiled on a quieter retry with the same timeout.
