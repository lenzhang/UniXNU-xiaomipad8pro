# The shapes of MLX, PyTorch and MPS kernels

Kernels written for these tests, and what they must write, worked out in Python with inputs that make
every float operation exact.

| File | What it is |
|---|---|
| `ml.metal` | 6-bit products, products in private tiles (float, half, bfloat, complex), padded convolutions, reductions to an index, shuffles past the end, barriers, quads, float atomics, a training step, buffers inside buffers |
| `shapes.py` | What only LLVM's optimizer writes: integers of 5, 6, 24 and 40 bits, pointers that start before their buffer, private variables read as another type |
| `cases.py` | 411 cases: inputs and answers |
| `cases.rs` | The cases through the translator and the SPIR-V interpreter |
| `backend.c` | The cases through the translator, `compiler.c` and the NIR ir3 receives, on `compute_model.h`; each kernel in every form the compiler tried. Then groups past 65535 on each axis, and what large private matrices cost |
| `readback.mm` | The cases and grids of 65535 to 70001 groups on this machine's GPU: what Apple's answers are |

`bash host.sh` runs `cases.rs` on the production patch series. Meson builds and runs `backend.c` as
`ml-*`. `readback.mm` is by hand:

    python3 cases.py cases.txt && python3 shapes.py shapes.ll
    xcrun -sdk macosx metal -c ml.metal -o ml.air && xcrun -sdk macosx metallib ml.air -o ml.metallib
    xcrun -sdk macosx metal -c shapes.ll -o shapes.air && xcrun -sdk macosx metallib shapes.air -o shapes.metallib
    clang++ -std=c++20 -fobjc-arc -framework Foundation -framework Metal readback.mm -o readback
    ./readback cases.txt .
