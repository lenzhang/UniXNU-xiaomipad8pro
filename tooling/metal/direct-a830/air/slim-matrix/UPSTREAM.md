# Matrix products at constant distances

`../0080-translator-matrix-products-at-constant-distances.patch` modifies steelbrain/metal2vulkan
`624bab3918de5b978e1101517abca2b4fa426565` after the Direct AIR patches through 0079. The translator
credits Anees Iqbal and is licensed under GPL-2.0-or-later OR LGPL-3.0-or-later. Keep its LICENSE
files with the source, as `../UPSTREAM.md` says. The upstream file headers are unchanged.

The exchange order comes from yzddmr6/onepluspad-2pro-macos
`a8dc2dbb5804fc3a634fbdd0be5451e03640b1f3`, `multiplyAccumulate` in its Metal compiler's
`matrix.cpp` (the same file at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`), Copyright (c) 2026
yzddMr6 and contributors, BSD-2-Clause-Patent (`LICENSE.onepluspad-2pro-macos`): A's row comes from
the lanes at distances 1 and 8, exchange `n` reads row `row ^ n` of B from the lane at distance
`(n & 3) << 1 | (n & 4) << 2`, and A's row is put in the same order by selections on
`row ^ column`.

Written new for the translator's Rust, and different from that file:

- Fused steps, each rounded where the types need it, in the order of `row ^ n` only for calls that
  may be reassociated. Other calls put both matrices in the order of the inner index.
- Cells are put in order while they are gathered, two, then four, then eight, with fewer selections.
- Where some lanes may not take part, every cell comes straight from the lane that owns it, and the
  cells of absent lanes are zero.
- The tier without subgroups keeps its reads by address.

`../../tile_shuffle.h` recognizes the constant distances where a guard hides them. It is project code.
