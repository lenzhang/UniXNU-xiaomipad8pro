# Origin of the regression questions

Original Piano test code and synthetic vectors under MIT. No donor source, inputs, test bodies or assertions are redistributed. The OnePlus Pad 2 Pro macOS project at `8ba1bacd308cd8c9f370867ffa0f331450a854c4` documents its approach in `docs/METAL.en.md` and `docs/ARCHITECTURE.en.md`. Its BSD-2-Clause-Patent matrix tests and compiler were consulted for semantics. The reference changes below describe mechanisms. The runnable local IDs are independent of upstream MLX discovery.

| Reference | Local rows | Observation |
|---|---|---|
| 2b4e88cb | Metal.narrow6, mlx.qmm6 | Signed five-bit field, both wraps, signs, packed products. The emitted IR width requires separate compiler inspection. |
| a8dc2dbb | Metal.tile.0 through .3, Metal.half_mad | Two cells from every lane, runtime load/store transpose, padded pitch and stepped half rounding. |
| 9b393735 | Metal.signed_window, mlx.conv2d, torch.conv2d | Every signed border window and guard. |
| 18df9066 | mlx.private_mm, torch.matmul | All 32-term dot products. |
| 76852541 | Metal.bitcast, mlx.bf16, mlx.qmv4 | Private integer payloads, BF16 ties and affine row products. |
| 19692ca8 | Metal.extrema, mlx.extrema, torch.argmax | Duplicate extrema on either side of a 32-lane boundary, exact first winners. |
| af204ca0 | Metal.precise | Seventeen non-fast scalar outputs including large-angle reduction and near-one acosh. |
| b929f529 | Metal.complex64, mlx.complex64 | Private vector components and complete complex products. |
| 9fd31a65 | mlx.gradient | Exact power and derivative. |
| e33d049b | Metal.groups.*, torch.softmax.* | Exact dispatch group indices and every softmax row around the 16-bit boundary. |
| 133f2910 | MPS.topk, MPSGraph.topk, Metal.sample | Distinct value and index destinations, argument-buffer resource arrays. |
| 1fb2dee9 | Metal.subgroups | Independent 32-lane sums and a partial tail. |
| 3e33463b | MPSGraph.sort | Graph sort and argsort with MPSNDArray readback. |
| 93957e5a | MPSGraph.literal, Metal.no_copy | Offset graph constant, precise no-copy alias range and one release. |
| 96a13357 | Metal.stitch, MPSGraph.chain | Function constant and renamed stitchable export in an executable DAG. |
| a2860bf4 | Metal.surface_url, CoreML.affine | Scheme-less local URL, IOSurface alias and prediction. |
| b41d53e2 | Metal.half3word | Word load and third half of two triples. |
| 1266c4ef | Metal.constants | Offset constant tables in a specialized kernel. |
| cb23dd67 | Metal.sample | Render-only usage, resource ID and readback of both colors. |

W-159 informs the matrix rows. W-223 supplies the six Vision request types. W-224 motivates Metal.private960 with 98,304 threads and 240 scalar words per thread. W-225 motivates Metal.retire and the passive recovery accounting on every pair. The existing installed controls and W-223 layer data remain separate evidence.
