# Integers of any width, and loops that ask to be unrolled

`../0082-translator-llvm-integer-operations-of-any-width.patch` modifies steelbrain/metal2vulkan
`624bab3918de5b978e1101517abca2b4fa426565` after the Direct AIR patches through 0081. The translator
credits Anees Iqbal and is licensed under GPL-2.0-or-later OR LGPL-3.0-or-later. Keep its LICENSE
files with the source, as `../UPSTREAM.md` says. The upstream file headers are unchanged.

That LLVM narrows MLX's 6-bit products to integers of five and six bits was found by
yzddmr6/onepluspad-2pro-macos `2b4e88cb`. Its fix, in the integers of its own LLVM reader, has no
counterpart here: the translator cuts and extends any width already, and only did not know the names
`llvm.smin.i5` and the like. No line of that commit is used.

The compute path of `../../compiler.c` compiles a kernel whose loops ask to be unrolled a second time
without the request and keeps the code that reaches private memory less often. Compiling both, choosing
by the accesses, and a limit on what the request may grow to follow yzddmr6/onepluspad-2pro-macos
`18df90662910bead97be1ca9920b31276260ad6a` (`userland/metal/compiler/compiler.cpp`), Copyright (c) 2026
yzddMr6 and contributors, BSD-2-Clause-Patent (`LICENSE.onepluspad-2pro-macos`). Different here:

- NIR unrolls, by the request that 0013 carries to `OpLoopMerge`, not LLVM.
- An access inside a loop counts as often as the loop runs. In the text alone a loop always looks cheaper.
- The limit is 65536 NIR instructions before folding, with the measurements it comes from beside it.
