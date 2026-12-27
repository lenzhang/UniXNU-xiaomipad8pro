# Precise float functions and divisions (patch 0081)

`air/0081-translator-precise-scalar-math.patch` changes steelbrain/metal2vulkan
`624bab3918de5b978e1101517abca2b4fa426565` (Anees Iqbal, GPL-2.0-or-later OR LGPL-3.0-or-later), with this directory's
patches through 0079 applied. Piano's changes carry the same licence.

## Adapted parts

Repository `yzddmr6/onepluspad-2pro-macos` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `userland/metal/compiler/`
(commits af204ca0 and 9fd31a65), BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. The licence text is
`LICENSES/BSD-2-Clause-Patent.txt`.

| Source | Taken into `lower/arith/libm/precise.rs` | Changed |
|---|---|---|
| `precise.cpp`, `product` | Dekker's product of twelve-bit halves | |
| `precise.cpp`, `wave`, `waveInQuadrant` | the reduction by the digits of 1/2π and the two polynomials | one path of 32-bit words for every angle; π/2 with a low part |
| `precise.cpp`, `powerOfMagnitude` | the double-length logarithm and exponential | a sum before the product with y (below); the last sum with its rest; integer tests of the special operands |
| `builtins.cpp`, `arcsine`, `inverseHyperbolicCosine` | their forms and the arc sine's polynomial | the remainder of the square root |

The source names T. J. Dekker, *A floating-point technique for extending the available precision* (1971), M. H. Payne
and R. N. Hanek, *Radian reduction for trigonometric functions* (1983), and S. L. Moshier's Cephes for its polynomials.

That a division and a square root are corrected by their remainder is the source's too. The integer remainder here, which
decides every quotient and root exactly, the half division's, `exp`, `exp10`, `sinh`, `cosh`, `tanh`, `asinh`, `atanh`,
`atan` and `atan2` are Piano's own.

## What the power adds

The logarithm is held as a sum and a rest. Next to m = √2 the rest reaches a hundredth of the sum, and the product with
y then kept only the sum's own precision: measured in a host model of the donor's steps, 2,434 units of the last place at
|y log2 x| near 126. Folding the rest into the sum first leaves 5.6 at most over the test's rows.

## Bounds

MSL Table 8.1. The device's `exp2`, `log2`, `log`, `log10` and `rsqrt`, every fast function and every half function stay
the device's instructions, as in the source.
