# Precise float functions and divisions

Checks patch `air/0081-translator-precise-scalar-math.patch` by the final ir3 the Direct compiler emits, on a Mac and
with no device.

    bash host.sh OUT WORK

`OUT` is `build.sh`'s output directory, `WORK` a directory of this run's own. `DYLIB=...` names another build of
`libpiano_a830_direct.dylib`: with one that lacks 0081 the run fails.

| File | What it does |
|---|---|
| `reference.py` | writes `vectors.tsv`: operands, the answer rounded once, the nearest double to it, the answer with denormals read as zeros, Metal's bound. Integers and `decimal` at 90 digits; it has none of the routines' polynomials, tables or reductions |
| `probes.metal` | a kernel per function on `float` (`f_`) and `float4` (`v_`), the gradient of a power, `sincos`, `half` division, and the functions by their `fast::` and `precise::` names |
| `capture.c` | compiles each kernel as the engine does and keeps its SPIR-V and final ir3 |
| `ir3.hpp` | runs that ir3, branches included |
| `judge.hpp` | the distance of an answer in units of the last place, with special values and signs counted apart |
| `host.cpp` | runs every kernel over every row and prints the table |
| `readback.mm` | the same rows and judgement on a GPU: `readback vectors.tsv MODE.metallib OUTDIR` |

`host.sh` compiles the kernels five times. The flags say what stays precise:

| Mode | Flags | Must be within the bounds |
|---|---|---|
| precise | `-fno-fast-math -ffp-contract=off` | everything |
| contract | `-fno-fast-math -ffp-contract=fast` | everything |
| arcp | `-fno-fast-math -ffp-contract=off -freciprocal-math` | everything but the divisions |
| noarcp | `-ffast-math -fno-reciprocal-math` | the divisions |
| fast | `-ffast-math` | the `precise::` kernels |

## What the host run can say

The device's reciprocal, square root, `exp2`, `log2`, sine and cosine are models in `ir3.hpp`: each row runs with the float
below the true value, the nearest and the float above, with and without the denormal flush the A8xx always applies. The
integer and float operations around them are exact. So the run proves the routines for any unit within one place, and
nothing about the unit itself. `exp2`, `log`, `log2`, `log10` and `rsqrt` stay the device's instruction and are only
reported: a readback has to judge them.

A division, a square root and a power that is a `float` have one right answer, which the run asks for bit by bit. Metal
itself promises 16 units for `pow`.

## On the tablet

Build `readback.mm` for the device (`clang++ -std=c++20 -fobjc-arc -framework Foundation -framework Metal`), copy it with
`vectors.tsv` and the five `.metallib` files, and run each. It writes one line per operand and prints the table, then
each kernel's time over 2^20 rows. Compare the `f_` and `v_` times of `fast` with those of the build before 0081: their
ir3 is the same, so a difference is noise.
