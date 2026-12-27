# Runtime transpose for AIR 2.7

`0079-translator-runtime-matrix-transpose.patch` modifies steelbrain/metal2vulkan
`624bab3918de5b978e1101517abca2b4fa426565` after the Direct AIR patches. The
translator credits Anees Iqbal and is licensed under GPL-2.0-or-later OR
LGPL-3.0-or-later. Keep its LICENSE, LICENSE-GPL-2.0, LICENSE-GPL-3.0 and
LICENSE-LGPL-3.0 with the source. The upstream file headers are unchanged.

Piano adds the runtime selection of extent, stride and origin in
`metal2vulkan-air/src/canon/legacy_matrix.rs` and updates the associated
comments and translator test. The mapping follows the two AIR forms emitted
by compiling `../tests/simdgroup-matrix/transpose.metal`. No sister compiler
code is included.
