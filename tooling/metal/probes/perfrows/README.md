# perfrows: known-positive rows of the per-pass GPU profile

Three rows, each its own render pass, one command buffer per frame. With the GPU profile armed (see
`tooling/metal/direct-a830/render/DirectPerfProfile.hpp`), each pass's line names its fragment function and
`tooling/metal/direct-a830/tools/analyze-gpu-profile.py --rows FILE` checks each row against its signature
(`ROW_SIGNATURES` there). The signatures are shares of work-rate ceilings per GPU clock that these rows measured on pad1
(12-24): FS instructions 400/clk, RB pixels 34.5/clk, TP L1 requests 31/clk. The busy counters are not used: they are
summed over their block's instances and read 96-100 % per instance in every row.

| row | pass | signature (share of each ceiling) | measured 12-24, four captures |
|---|---|---|---|
| fill | 2048x2048 RGBA8, 16 blended full-screen layers, constant colour | px 90-120 %, instr <= 15 %, tex <= 5 % | px 99.9-110.7 %, instr 5.9-6.9 %, tex 0 % |
| tex | 1024x1024, 24 bilinear taps close together from a 2048x2048 RGBA8 image | tex 90-110 %, px <= 15 %, instr <= 30 % | tex 99.1-101.1 %, px 4.7-4.8 %, instr 13.5-13.8 % |
| alu | 1024x1024, 3 x 2048 dependent full-precision FMAs per pixel | instr 90-110 %, px <= 5 %, tex <= 5 % | instr 99.9 %, px 0.4 %, tex 0 % |

The fill row's pixel rate per clock is higher when DCVS lowers the GPU clock (up to 46.8/clk at 600 MHz), hence its
wider range. With `set=sp`, `ras` or `cp` the ceilings that set lacks are skipped and each row's set metrics are printed:
a counter of those sets is trusted only after it moves on these rows as its name says.

Build: `build.sh OUT` (one self-contained arm64 binary). Host smoke test: `test-perfrows.sh`.
On the tablet (as the login user, profile armed for program `perfrows`): `./perfrows --frames 30`.
