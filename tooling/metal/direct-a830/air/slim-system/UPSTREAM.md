# System shader operations

`../0083-translator-system-shader-pointers.patch` modifies steelbrain/metal2vulkan
`624bab3918de5b978e1101517abca2b4fa426565` after the Direct AIR patches before 0083. The translator
credits Anees Iqbal and is licensed under GPL-2.0-or-later OR LGPL-3.0-or-later. Keep its LICENSE
files with the source, as `../UPSTREAM.md` says. The upstream file headers are unchanged.

What each part must do comes from yzddmr6/onepluspad-2pro-macos
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`, Copyright (c) 2026 yzddMr6 and contributors,
BSD-2-Clause-Patent (`LICENSE.onepluspad-2pro-macos`):

- `1266c4ef`: a constant table may hold the addresses of others.
- `133f2910`: a pointer kept in private memory may lead to an array of resources the function takes
  or to one it made.

No code of that compiler is copied: it is C++ over LLVM and NIR, the translator is Rust over its own
IR and SPIR-V. Its test cases are, in `../../tests/slim-system/`, rewritten for the translator's
harness. Each says which case it is.

Written new for the translator:

- An address in a constant's initializer is the byte's offset in the constant blob, and the pointer
  facts of the constants it may name follow a load of it.
- A table argument that a pointer may lead to or past is copied into private memory at the entry.
  Any other keeps its form and its code.
- A row copied whole out of a table that holds addresses is copied part by part: an address has
  other bytes in the constant blob than in private memory.

- A file-scope constant that names a function constant is evaluated for any value: float, vector and
  integer arithmetic, conversions and MSL's math functions, IEEE 754's answer where fast math leaves it
  open and zero for an integer quotient by zero.
- `air.init_strided_private_tensor` with its macOS 27 operands and no auxiliary plane, and `matmul2d`'s
  `_v2` and `_v3` calls that ask for no scale, no other layout and no constant operand, are the macOS 26
  forms. The operands are read from the public headers of the macOS 27.3 SDK.
- `atomic_wait` is a load repeated until its value differs; `atomic_notify` is nothing.
- A linked module may declare function constants that the function linked from it does not read.

The donor's `b41d53e2` (Mesa patch 0025, a word read from a vector of three halves) is not taken:
`../../tests/slim-system/README.md` says what was measured.
