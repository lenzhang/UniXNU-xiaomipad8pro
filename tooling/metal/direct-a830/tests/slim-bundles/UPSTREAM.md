# Upstream of the in-pass indirect draws

| | |
| --- | --- |
| Project | https://github.com/yzddmr6/onepluspad-2pro-macos |
| Revision | `8ba1bacd308cd8c9f370867ffa0f331450a854c4` |
| Licence | BSD-2-Clause-Patent, Copyright (c) 2026 yzddmr6 and contributors |
| Files | `userland/metal/mesa/0026-tu-Draw-with-packets-from-memory.patch`, `tests/metal/conformance/cases/IndirectCommands.mm` |

What follows it: `render/DirectRecordedDraw.hpp` has a command's packets in memory of their own, which the draw buffer calls after
the barriers (one level below IB2, not from the primary buffer, whose calls are fetched ahead). No code was copied there.

What differs: there the application's buffer holds the packets and shaders write them. Here a record holds operands, the
packets are the driver's, and the command processor copies the operands into them.

`BundleDraws.inc` takes the scenes and, shortened, the shaders of the five `indirect-commands.*` programs. `RecordedDraws.inc`
expects the tiles of `draws-from-the-pass`. The licence text is in `tooling/conformance/direct-metal/LICENSE`.
