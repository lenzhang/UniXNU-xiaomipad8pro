# Direct system shader coverage

From `tooling/metal/direct-a830`, use a read-only, authorized system extraction.
Supply the same root and option directory to inventory and both runs. Use separate,
private output directories outside that tree. Keep each Meson batch executable
beside its own `libpiano_a830_direct.dylib`.

```sh
nice -n 19 tools/corpus/inventory.py --root "$SYSTEM" --out inventory.json
nice -n 19 tools/run-corpus.py --root "$SYSTEM" --manifest inventory.json --driver "$OLD" --out before
nice -n 19 tools/run-corpus.py --root "$SYSTEM" --manifest inventory.json --driver "$NEW" --out after
nice -n 19 tools/compare-corpus.py before after --all
```

The runner scans by default. A frozen manifest makes changed inputs fail before
compilation. Compare prints the differing sets and withholds deltas if the two
manifests differ. Use `tools/compare-corpus.py before` for an offline recount.
Keep the whole output directory. Reusing a destination replaces the previous
run. Older six-column tables alone lack directory ordinals and option identity.

## Inputs

* Discovery walks regular `.metallib` paths and decoded ARM64e dyld shared caches
  supported by the sweep reader. It stays below the supplied root, skips links and
  other mounts, and keeps each cache offset. Extraction for the driver lasts only
  for the run. Supply decoded caches in the tree if they are part of the workload.
* Each relative path and optional offset has its own SHA-256 and ordered directory,
  even for repeated content. Universal files use the newest AIR slice. Check the
  system version, extraction completeness and cache coverage separately. Discovery
  cannot identify files omitted from a first extraction.
* `--libraries tools/corpus/libraries.txt` selects the historical subset, including
  its explicit no-stage assertions. Positional names also narrow the scope.
* Defaults use declared typed zeroes with index 125 set to one where declared.
  `--options DIR` selects the directory of `NAME.options.tsv` files, defaulting
  to this directory. Each line is a symbol, label and constant recipe separated
  by tabs. The third column contains comma-separated `name-or-index:type:hex`
  items or is empty. Each set is a separate alternate, including repeated labels.
  The manifest records those inputs. The driver does not export a per-function
  list of resolved default values. For basename collisions use the manifest's
  unique table ID as NAME.

## Reading a run

* `manifest.json` freezes selection, relative identities, recipes and the RT
  rule. `run.json` identifies the batch executable and adjacent engine by digest,
  records the manifest digest, each shard's status and wall time, expected and
  observed rows and first failure per table. Row intervals measure time between
  receipt of flushed lines in a shard, starting at its header. They include
  scheduling and driver overhead. Wall times of concurrent shards overlap.
* `summary.json` counts library states and unresolved directory entries separately.
  Default raw counts cover enumerated entries. Eligible means vertex, fragment
  or kernel. Only an OK row with stage statistics passes. Unqualified, visible
  and extern entries are non-stages. Other skips never pass. Option totals stand
  alone. The non-RT filter excludes eligible entries whose relative path or symbol
  matches the case-insensitive expression stored in `rt_pattern`. This naming
  convention is a proxy until reference membership is available.
* `results.jsonl` preserves each expected occurrence including zero-based ordinal,
  stage, specialization, variants, timing and failure. The six-column TSVs are
  rechecked against the directory on comparison. Incomplete observations live
  under `incomplete/`. A successful run indicates reconciliation. Compile refusals
  still count against coverage. A lost success fails comparison. Statistics retain
  the existing 2% reporting threshold.
* Run `nice -n 19 tools/test-corpus.py` for the offline tests. The existing Meson
  shader-corpus test also passes the native driver and both project libraries.
  Keep generated inventories and results local. Publish counts and digests only.
