# Qwen4 host inference components

Build from this directory with `make` (C++17, Clang with `_Float16`). Link
`libshortlist_mtp.a` before `libkv_pager.a` from `out/qwen4-infer` at the repo root.
Run `make test`, `make sanitize` (ASan and UBSan separately), then `make clean`.
Each suite spills roughly 1.4 GB to an unlinked temporary file during the
128K test. Tests use synthetic tensors and require no model or device.

## KV ownership and I/O

Use one inference thread. Share a `kv::WriteBudget` across pagers and keep it
alive for their lifetimes. The default limit is 20 billion host bytes per UTC
day. The host owns persistence of `usage()` across process restarts. Restore it
via the constructor. Reservations charge whole attempts, including failed
writes. When the next extent would exceed the budget, spill stops and the
remaining blocks stay in RAM. Account for that growth in the host context limit.

* Pass a temporary directory and budget to `kv::Pager`. Append one `kv::Token`
  per position with ten QSA layers. Each layer has four signed INT8 planes
  (K0, K1, V0, V1), 256 values per plane, and four FP16 scales. The model supplies
  the pooled FP16 index key for each completed group of four tokens.
* Call `spill()` between bursts. It opens no file through 32,768 tokens or
  during a transaction. Above that threshold it retains at least 2,048 hot
  tokens. Each append-only extent holds 32 blocks per layer, 320 data pages
  and 20 pages of original keys. Darwin uses `F_NOCACHE`. All offsets, transfer
  sizes and buffers are 4 KiB aligned. A short transfer throws before any
  partially written extent becomes visible.
* `select(layer, query)` ranks completed blocks by the sum of four rectified
  dot products. It omits the common normalization factor and breaks ties by
  ascending block number. `read` also supports the partial tail and returns
  its valid length. Include that tail when building a causal attention view.
* `checkpoint()` starts one transaction. `rollback(n)` retains the first n
  appended tokens. `commit()` publishes the retained path. Destruction without
  commit aborts the transaction. These operations change only cursors and
  flags. Rejected capacity is reused, so allocation tracks the high-water mark.

### Exact top-k

Each 130-byte summary stores 128 signed codes, a binary exponent and an
outward-rounded maximum residual. For step s and radius r, each coordinate
differs by at most sr/256. Multiplying by the sum of the query heads' L1
norms bounds the score error because ReLU is 1-Lipschitz. The scorer also
allows for floating-point rounding. Keep normal IEEE arithmetic enabled.

The kth largest lower bound rules out blocks whose upper bounds cannot
reach the cutoff. Recompute uncertain survivors against the original keys
with double accumulation, reading a cold FP16 page at most once per scan.
This preserves dense FP16-key selection even for close ties. Cold refinement
traffic depends on the query. Worst case it reads every key page in a layer.

| Allocation across ten layers | 128 Ki tokens | 1 Mi tokens |
| --- | ---: | ---: |
| Resident summaries, 130 B per block | 40.625 MiB | 325 MiB |
| Separate KV scales, 32 B per block | 10 MiB | 80 MiB |
| Original keys, 256 B per block, spillable | 80 MiB | 640 MiB |

One scan also uses eight scratch bytes per block in one layer, a top-k
heap and a page buffer. The index budget excludes scales, scratch and KV.

## Greedy draft and verification

Provide `mtp::FullHead` with a reader that fills one 2,048-float row from
the original weights. Keep it alive for the `Shortlist` lifetime. Pass token
IDs ranked by the host's frequency or routing policy. Packing deduplicates
IDs and takes the first 16,384 or 32,768. Each 64-weight group uses six bits
per weight and one float scale. This is a private draft layout, independent
of the model's source quantization.

The weights total 27,262,976 or 54,525,952 bytes, excluding ID maps. Only a
tile fits the cache budget. Siblings reuse 2,048-row tiles (3.25 MiB each).
A missing ID in `logit` reads its original row. Requesting more proposals
than packed rows scans the full vocabulary. A shortlist alone cannot detect
a better off-list token, so verification always uses the full head.

1. Start `mtp::run` with the exact pending seed from prefill or the last
   step. The pager contains the prefix preceding this seed. Pass child counts
   in breadth-first order. For example, `{2,2,1,1,1}` schedules eight inputs.
2. The draft callback supplies a hidden state for each expanded parent.
   The forward callback receives the whole tree once. Use each node's position
   and ancestor mask, including self, plus the committed prefix. Populate
   hidden states and KV for every node. Keep model-specific recurrent state
   local to each branch until the selected path is known.
3. Full-head verification reads each row once across the batch. The scheduler
   stages the first-choice chain, rewinds to the common prefix and appends any
   accepted sibling suffix. Consume `Step::path` in order, adopt recurrent
   state at its last node, and use `Step::next` as the next pending seed.
   Acceptance counts exclude the seed. A batch of eight can accept up to seven
   draft tokens. A failure during staging or verification leaves KV unchanged.

The callbacks are the integration boundary for the model and DeltaNet state.
Cache residency, accelerator weight traffic and end-to-end speed require
measurement with a real backend.
