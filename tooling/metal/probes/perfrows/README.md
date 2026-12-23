# perfrows: known-positive rows of the per-pass GPU profile

Three rows, each its own render pass, one command buffer per frame. With the GPU profile armed (see
`tooling/metal/direct-a830/render/DirectPerfProfile.hpp`), each pass's line names its fragment function and
`tooling/metal/direct-a830/tools/analyze-gpu-profile.py --rows FILE` checks which unit dominates:

| row | pass | expected signature |
|---|---|---|
| fill | 2048x2048 RGBA8, 16 blended full-screen layers, constant colour | RB busy >= 70% of cp_always and 1.5x the next unit; overdraw (rb_3d_pixels / pixels) ~16; sp_fs_instr per pixel small; tp_busy ~0 |
| tex | 1024x1024, 24 bilinear taps close together from a 2048x2048 RGBA8 image | TP busy dominant; tp_l1_miss / tp_l1_req low (neighbouring taps); sp_stall_tp high |
| alu | 1024x1024, 3 x 2048 dependent full-precision FMAs per pixel | SP busy dominant; sp_alu_cycles close to sp_busy; sp_fs_instr per pixel ~6000+; tp_busy ~0 |

Build: `build.sh OUT` (one self-contained arm64 binary). Host smoke test: `test-perfrows.sh`.
On the tablet (as the login user, profile armed for program `perfrows`): `./perfrows --frames 30`.
