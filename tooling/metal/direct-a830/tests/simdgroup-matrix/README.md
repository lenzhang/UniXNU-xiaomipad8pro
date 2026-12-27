# CPU checks for Direct AIR matrix and numeric lowering

Run `bash tooling/metal/direct-a830/tests/simdgroup-matrix/host.sh` from the Piano checkout on a Mac with the offline Direct translator object store, Cargo cache and pinned nightly, Metal compiler, LLVM assembler and the external build volume. This stages the production patch order in a fresh directory and adds a child module to the staged Rust tests only. It removes that directory on exit. It never runs `regenerate.sh` or `mac-reference.mm`, which require a GPU.

The inputs in 0068's `cases.ref` go to a C++20 scalar oracle under ASan and UBSan. The oracle ignores the output records. The Rust test compares its results with the saved bytes and runs freshly compiled `forms.metal` through the production AIR translator and CPU SPIR-V interpreter. Both the 32-lane and 64-lane profiles run in forward and reverse order. Every output byte, including padding, must match. Half products round at each step when all types are half. Mixed products retain the float sum. BF16 products round once after eight fused float steps in increasing inner index order.

`probes.metal` exposes both cells of each lane with stride 11 and a nonzero origin. For a negative control, change only the two output indices of `pairs` in a disposable copy from `2*t` to `2*(t^1)`. The `lane_pairs` test must fail. Other probes cover a 2×3 filter over a 4×8 plane, first-index argmax ties and shuffle edges, scalar reads across private complex products, and separately rounded versus fused results. For the precise cancellation input the separate result is zero and the fused result is −2⁻⁴⁶. Compare NaNs by class and infinities by sign in precise mode. Use exact finite dyadic controls in fast mode.

`windows.ll` is synthetic interpreter input only. Its negative intermediate GEPs make no in-bounds promise. The short final allocation tests use the argument-buffer helpers from 0068. Never dispatch these boundary probes on hardware.

## Reduced W-223 checks

* Face rectangles, animals and human rectangles use three distinct 128-channel signals for the shared detector bias fault. Objectness and instance mask exercise 8 and 16 channels. Each four-half read must return its own four values, including the last group.
* Person segmentation checks the linked nearest pixel-coordinate path for the half-texel addition and models columns 66–97 at width 2016 with a low reciprocal. A whole-pixel control must shift at least one column.

The interpreter has no combined sampler or native Sin, Exp or Pow model. For those kernels the checks cover emitted instructions and independent scalar arithmetic only. For later device comparison use inputs (3,1), (3,2), (2,3) for `functions`, checking sin(x), exp(x), pow(x,y) and four times the power. Precise sin and exp allow 4 float ULP, pow 16 ULP. Record any non-exact integer power separately. Fast finite tolerance is absolute or relative error at most 0.0001. The six reductions do not execute Vision. Full application outputs, Dawn runs, GPU recovery counters and model timing require separate integration evidence.

## Runtime transpose and subgroup boundaries

The Direct staging list must include `0079-translator-runtime-matrix-transpose.patch`
for the AIR 2.7 case. Compile `transpose.metal` for both deployment targets.
The input is a 10-row half plane with pitch 13 or 16. Half words 0 and 1
hold ±1 (negative means transpose load or store respectively), words 2 and 3
hold the unsigned pitch and column offset. Every lane sees the same flags.
The first output tile starts at column 1 of row 3 with pitch 11. The second,
at half word 128, is always row-major. Require identical half bits in both
tiles and intact padding. This also exercises a constant store sharing its
declaration with a runtime store.

`rect_mma` runs two independent zero-padded 5×13 by 13×7 products in one
64-thread workgroup. `reductions` tests min, max, sum and exclusive sum
on 45 and 64 threads. The last 13 lanes of the shorter dispatch have
negative inputs. All of these cases use exactly representable values.

## Integration inputs

Run `python3 -B dawn.py` here for a tab-separated stream of case name, kernel,
input bytes, initial output bytes and expected output bytes (hex, little-endian).
This reproduces the 8×8 f16-input/f32-result configuration of Dawn's
`SubgroupMatrixTests.cpp` MatrixMultiply and MixedPrecisionPreservesF32Precision.
Each input holds two 64-cell half matrices. The output holds 64 floats.
The reference compares raw bits. The test uses independently written
`dawn.metal` kernels with the same layouts and arithmetic. It does not run
Tint, enumerate configurations, or test the Dawn API. For end-to-end results
join the original D1 and D2 names to the actual Dawn runner output.

`python3 -B layers.py REFERENCE CAPTURE --backend LABEL` reads W-223 dumps
in place. Each root contains network directories with `dump-layerN` subdirectories.
Use the original `in0.WxHxC.n1.s1.f32` and `cpu.*.f32` files in REFERENCE,
and the matching input plus `gpu.*.f32` in CAPTURE. Use a backend label
supported by the dispatch record. The script cannot detect CPU substitution.
Pass the same directory twice to score its saved results. No tensor is exported.
The JSON lines give input and CPU digests, width/height/channels, wrong count,
first wrong flat index (channel, row, column order), peak absolute error and
peak relative error over nonzero references. Relative error is diagnostic.
Use the replay's per-layer absolute tolerance of 0.004 times CPU peak magnitude.
Nonfinite outputs count as wrong. Exit 0 means parity, 1 a difference and
2 incomplete or unmatched data. Check model and dispatch identity separately.
