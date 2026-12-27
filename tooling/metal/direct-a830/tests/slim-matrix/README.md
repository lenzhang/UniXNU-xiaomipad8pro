# General 8x8 simdgroup products

A product of two `simdgroup_matrix<T, 8, 8>` values that no specialized GEMM names. The 32 threads
of a simdgroup hold a matrix together, two cells each, and read the others' cells from lanes at
constant distances (`matrix.rs` in `air/0080-*.patch`, `tile_shuffle.h`).

| File | What it checks |
|---|---|
| `products.metal` | The kernels, compiled strict and with fast math, for AIR 2.7 and 2.8 |
| `products.rs` | Every kernel through the translator and the SPIR-V interpreter, against products computed cell by cell |
| `distances.c` | NIR turns a shuffle at a constant distance into one exchange, guarded or not |
| `isa.c`, `isa.py` | What ir3 emits for each kernel: exchanges, selections, loops, scratch, registers, waves |

`bash host.sh` runs `products.rs` with the matrix and simdgroup suites and the golden output table on
the production patch series. It needs the offline translator objects, the pinned nightly, the Metal
compiler and `llvm-as`, and no GPU. Meson runs `distances.c` as `tile-shuffle-distances` and `isa.py`
as `matrix-product-isa`.

Products whose sum may be reordered (fast math) add in row `r` the terms `k = r ^ 0, r ^ 1, ... r ^ 7`
on a subgroup. Strict ones add them with `k` increasing. Threadgroups that do not fill whole waves use
threadgroup memory instead, always with `k` increasing. The tests hold each to its own order.

Nothing here runs on a GPU. `products.metal` is also the input for a timing on the tablet.
