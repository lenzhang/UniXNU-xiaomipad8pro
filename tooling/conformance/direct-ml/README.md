# Direct ML comparison

Run in this directory with Python 3.9 or newer. The host commands need only the standard library. The suite has no transport, remote target, package installation or model fetch. Keep plans, source trees, fixtures and results outside version control.

## Host

```sh
nice -n 19 make check
python3 -B runner.py list > "$WORK/inventory.json"
python3 -B runner.py oracle mlx.conv2d > "$WORK/conv.json"
python3 -B runner.py compare mlx.conv2d "$WORK/conv.json"
```

The last command illustrates the JSON interface. Replace the `outputs` object with measured named arrays for an offline numerical check. Comparing the oracle to itself checks serialization only. A comparison exits 1 on a difference. Host tests also run real isolated fixture methods, including an abrupt exit without a report, and compare injected bad numbers and saved-format ledger rows. All `test-*.py` scripts match the existing host self-test rule.

`cases.py` is the executable manifest. It emits 70 **local** rows, including 17 distinct PyTorch operations across 20 inputs, one SGD update, six Vision requests and two model consumers. 61 rows have scalar CPU outputs. Vision, decode and the full-sized GEMM need actual paired CPU runs. The 19 reference changes map to one or more rows in [UPSTREAM.md](UPSTREAM.md). These are fresh inputs. No sister operation list or exact benchmark invocation was available. The historical estimates of roughly 480 system operations and 75 tokens/s do not provide case IDs.

## Collect authorized local MLX tests

```sh
python3 -B runner.py list --plan "$WORK/plan.json" > "$WORK/inventory.json"
```

A plan can contain just `sources` for discovery. Each entry names a real local test directory or test executable. For example, replace the paths and revision strings with the actual sources.

```json
{
  "sources": {
    "python": {
      "collector": "pytest",
      "path": "/local/mlx/python/tests",
      "revision": "source commit or distribution version",
      "seed": 0
    },
    "native": {
      "collector": "doctest",
      "path": "/local/build/mlx_tests",
      "revision": "source commit or distribution version",
      "fixtures": ["/local/mlx/tests"],
      "seed": 0
    }
  }
}
```

* Use a trusted test directory from a checkout or installed distribution. Collection imports the test modules and runs their hooks. Supply its actual collector. Pytest expands parameterized node IDs and fixture names. Use `unittest` for unittest suites, including methods created during import. Embedded subtests remain part of their parent assertion. Missing dependencies, collection failures, exclusions and ambiguous IDs appear in the inventory. A package without tests cannot supply an upstream score.
* Native discovery uses doctest XML or Catch2 v3 XML (`catch2`). Give each binary its own source entry. Link [select.cpp](select.cpp) as a test translation unit in each upstream executable for paired runs. It selects MLX's default device and seeds MLX in the test process. The runner checks the selection acknowledgement and the XML test identity. A stock binary can export names. Its exit status alone cannot certify GPU execution. Sections and parameter combinations expanded inside one native test stay together.
* Give `fixtures` any additional local files or directories needed for replay. SHA-256 covers relative names and file content, including the binary for native cases. Git internals and Python/pytest caches are excluded. Each row points to its source's file table. Use stable input trees and write results elsewhere. Source revisions are operator declarations alongside these hashes. Parameters and diagnostics may include fixture data, so keep the JSON private.
* No test ID is inferred from a source filename. Run with the same Python environment, inventory, tool files and plan. The collector owns skips and original assertions. Upstream passes certify those assertions in both processes. Arbitrary upstream methods expose no common tensor interface. The independent tensor checks below have a separate denominator.

## Local run on Piano, int only

Supply Python, installed framework packages and the matching native executable on the same system. The earlier shell-only conformance environment cannot run Python workloads. Build the native conformance helper with `make` in a disposable copy using the matching macOS SDK. This also builds the suite's own `surface.metallib`. The Core ML fixture is an eight-element affine model. Where coremltools and the local compiler are already available, generate it outside git.

```sh
python3 -B affine.py "$WORK/affine.mlmodel"
xcrun coremlcompiler compile "$WORK/affine.mlmodel" "$WORK"
```

Before listing, add these fields to the plan. Paths are absolute on the machine executing the suite.

| Field | Meaning |
|---|---|
| `direct`, `kernel`, `compiler` | Actual paired D and K revisions and compiler build identity. Record the matching kit separately. |
| `timeout` | Per-process seconds from int's workload budget. W-224 is the reason for the watchdog. There is no retry. |
| `samples` | Number of measured synchronized FP32 products requested by int, following one warmup. Store 16 MiB per product per backend. |
| `native`, `surface`, `affine` | Native helper (defaults to the sibling `native`), absolute path to the local URL test metallib, compiled affine model directory. |
| `vision` | Object mapping `face`, `animals`, `human`, `segmentation`, `saliency`, `instances` to authorized positive control image paths. Supply the original inputs for a historical comparison. |
| `models` | Separate objects under `mlx-lm` and `llama.cpp`. Each needs `path` (local MLX model directory or GGUF file), `model`, `quantization`, `prompt_ids` (complete token ID array including any template and BOS), `tokens` (generation count), `atol` and `rtol` for the final FP32 logits. Use the intended sustained length and predeclared CPU tolerance. |

```sh
python3 -B runner.py list --plan "$WORK/plan.json" > "$WORK/inventory.json"
python3 -B runner.py run --plan "$WORK/plan.json" --inventory "$WORK/inventory.json" --output "$WORK/new-run"
```

All listed rows are selected by default. For a focused run append repeated `--id` arguments with exact local IDs or the inventory's `source::id`. The output directory must be new. A missing workload is reported explicitly. Missing inputs, an uncollected ID or a failed comparison prevent a full pass. On the first bad result, crash, hang, refusal, stale identity or disrupted ledger, the remaining rows are marked `not_run`. Keep int's external safety and kit checks active. This suite never induces a fault or changes settings.

## Evidence and interpretation

* Each CPU and GPU attempt has its own process. Metal, MPS and MPSGraph use independent scalar CPU processes. Other local libraries run their own CPU computations too. PyTorch selects MPS with CPU fallback disabled and checks result devices. MLX selects its default device. Vision sets supported compute stages, Core ML requests CPU plus the chosen GPU and Core Image uses a Metal context. CPU-only results cannot supply GPU evidence.
* The read-only `machdep.piano_gpu_frames` snapshots join PID and row serial to completed jobs. A GPU pass needs a positive delta for that process. Python operations and decode also check work after setup. The runner checks recovery, watchdog, skipped/lost jobs, ledger overflow and newly reported capacity refusals. A job count cannot identify a shader, prove every internal operation used the GPU, detect every stale kit, or attribute private traffic, spills or compiler request numbers. Verify actual installed identities separately. No sampling or fault injection.
* `inventory.json`, `results.jsonl`, `summary.json` and per-case JSON artifacts retain inputs by reference, output arrays, failures and distributions. Counts are per suite, framework and backend. `pair` summarizes comparison and is never an additional execution. Use exact indices, sizes, counts, tokens, integer results and guards. Local floating bounds are in `cases.py`. The precise float fixture uses binary64 libm rounded to FP32 and per-function ULP budgets. These are regression tolerances, not a proof over the full mathematical domain. The Vision bound is 0.004 absolute for normalized floating outputs, with exact IDs and counts. Preserve the complete pixel arrays. Compare archived intermediate layers separately with the existing p4 layer comparator when available.
* Decode consumes a fresh prompt cache after warmup, uses greedy argmax without early stopping, synchronizes every forward pass and times prompt processing separately. Each charged decode iteration samples and feeds one generated token. Compare the entire token list and the last next-token logits, stored as `cpu.f32` and `gpu.f32`. MLX uses local mlx-lm loading. llama.cpp uses the local llama-cpp-python binding with all-layer Metal offload requested. Compare only within the same model fingerprint. Report their rates separately. FP32 GEMM writes every output including warmup for full comparison. Throughput uses 2N³ FLOPs per product. Publish individual times, p05, median and p95 alongside matched clocks, thermal conditions, kit and model metadata. Targets are 286 GFLOPS at 2048³ and 75 generated tokens/s for MLX Qwen3 0.6B with detected four-bit quantization. A short smoke test cannot establish sustained speed.
