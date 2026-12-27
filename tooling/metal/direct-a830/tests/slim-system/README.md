# What Apple's shaders use that the translator refused

What `../../air/0083-*.patch` must do. `../../air/slim-system/UPSTREAM.md` says where the cases come from.

| File | What it checks |
|---|---|
| `tables.metal`, `caller.metal`, `held.rs` | Addresses held by constant tables: nested, null, named by a function constant, merged with other pointers, in a linked function, and what stays refused |
| `lists_textures.rs`, `lists_buffers.rs` | A list of textures or buffers that is an argument or the function's own, whichever a kept, selected or merged pointer says |
| `arrays.metal` | The same from Metal source, for the whole compiler (`tools/run-corpus.py`) |
| `products.metal`, `products.rs` | The tensor calls of the 26.2, 27.0 and 27.3 deployment targets give the same product |
| `constants.metal`, `constants.rs` | File-scope constants worked out from function constants, set and unset |
| `waits.metal`, `waits.rs` | An atomic wait ends once the value has changed |
| `compare.metal`, `kernels.metal`, `machine.c` | Depth comparison in a kernel and in an argument buffer, atomic functions of textures, and derivatives in a kernel, down to the machine code |
| `stencil.metal` | A fragment function that writes stencil, for the whole compiler (`tools/run-corpus.py`) |
| `half3.c` | A control: a word read from a vector of three halves, and the half after it, through Mesa's `nir_opt_deref` |

`bash host.sh` runs the `.rs` files on the production patch series with the suites of the parts the
patch touches and the golden output table. The results are computed in the tests from
the tables' own numbers and compared with what the SPIR-V interpreter reads back, on profiles with and
without device addresses. It needs the offline translator objects, the pinned nightly, the Metal compiler
and `llvm-as`, and no GPU. Without 0083 in the recipe it fails.

`machine.c` needs a built driver: compile it with the flags of `piano-direct-batch-compile`, link it to
`libpiano_a830_direct.dylib` and pass it `compare.metallib` and `kernels.air`. It opens no device. The Metal
compiler takes derivatives in no kernel, though system shaders have them, so `kernels.air` is made with

    xcrun metal -std=metal4.0 -S -emit-llvm kernels.metal -o kernels.ll
    sed -E 's/air\.(fast_)?fabs\.f32/air.dfdx.f32/g; s/air\.(fast_)?rint\.f32/air.dfdy.f32/g' kernels.ll > slope.ll
    xcrun metal-as slope.ll -o kernels.air

`half3.c` needs a built Mesa tree: compile it with the flags of `piano-mesa-backport-tests` and link it to
the same NIR, compiler and util archives. The donor's fix to `opt_load_vec_deref` is not taken. Its
`nir_bitcast_vector` of 48 bits to words trips an assertion that Direct's release build does not have, and
without it reads the right two halves.
