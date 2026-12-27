# Direct Metal conformance on Piano

The pinned index has **236 identities**. Only **232 ordinary cases** have
Metal implementations here. Four recovery contracts run in the host model.
No selector or build option adds their kernels to the executable.

## Host checks

From `tooling/conformance/direct-metal` run

```sh
nice -n 19 make -j2 check
nice -n 19 make syntax
nice -n 19 make shaders
nice -n 19 python3 -B index.py --owner core
```

The first command checks the pinned allocation, source registrations, pixel
and arithmetic oracles, child reports, selector exclusions, offline model
and ledger. The next two check Objective-C++ with the macOS SDK and the
shader literals with the host declarations. They do not open Metal. After
composition, `nice -n 19 make workflow` tests the suite registry, result
parser and filter functions in isolation from target code.

`CASES.tsv` preserves donor locations, time limits and the original triage
column. A row assigned to `cases` goes to `core` for implementation.
`index.py --owner core` emits the 81 ordinary IDs in registration order for
the harness's existing `--cases` input. The ordinary source order is file
then line, independent of linker order. The compiled list is checked again
when int selects the workload.

## Int procedure after composition

Use the existing conformance workspace and a fresh run directory for a
changed pair. Put the actual userland and kernel revisions in
`$CONFORMANCE_WORK/pair.json` next to `bin/`, e.g.
`{"D":"<userland commit>","K":"<kernel commit>"}`. Replace both placeholders.
Keep the same paired kit and executable on resume. From `tooling/conformance`
the int commands are

```sh
recipes/suites.sh build direct-metal
recipes/suites.sh stage direct-metal
python3 conformance.py run --suite suites/direct-metal.json --target "$TARGET" \
    --run-dir "$RUN" --bin-root "$CONFORMANCE_WORK/bin"
```

For one case append e.g. `--filter=capability.dynamic-libraries`. A filtered
run leaves every other ordinary row unrun. The default night sweep runs
Direct Metal first, without an external oracle. Use the normal harness for
transport, session access where needed, and candidate redirection. No
alternate driver loader is included.

The parent takes one exact ID via `--run ID` and gives its child the donor
limit in seconds. The matrix harness supplies that single ID through its
existing single-shard filter substitution. Each peer must complete its own
side of the Mach-port exchange. The outer watchdog allows the largest
case (240 seconds) plus the existing 60-second harness margin. An absent
or duplicate child receipt, wrong output, unexpected refusal, crash,
timeout, unavailable result, skip, GUI loss or GPU event stops the sweep.
Preserve the run directory. Do not continue past a defect in the same run.

## Evidence and import

The composed runner writes the ledger automatically. To check saved evidence
again on the host, with no device access, run from `tooling/conformance`

```sh
nice -n 19 python3 -B direct-metal/index.py --compiled-list "$RUN/list/list.out"
nice -n 19 python3 -B direct-metal/ledger.py "$RUN"
```

Keep `run.json`, `list-actual.txt`, `list/list.out`, `results.jsonl` and each
`shards/sNNNNN/{meta.json,sNNNNN.out}`. Import compares the original output,
return status, watchdog, owners, limits and observations with each result.
Extra metadata is welcome. Missing evidence or a missing revision prevents
a clean verdict. Only the full ordinary selection accounts for 232 attempted
cases. A stopped run still shows every identity.

| Field | Interpretation |
| --- | --- |
| `support` | Last relevant optional answer, `yes` or `no`. `probe` is optional creation without a query. `unqueried` carries no feature claim. |
| `disposition` | `success` means the ordinary case exercised its expectations. A documented negative branch yields `expected-unsupported`. A refusal of required or advertised work yields `unexpected-refusal`. |
| Other ordinary outcomes | `fail`, `crash`, `timeout`, `skip`, `unavailable`, `unrun` stay distinct. Only success and verified expected unsupported allow the next ordinary case. |
| `execution=offline` | `offline-pass` or `offline-fail` for each portable contract. The model uses synthetic logical time. It supplies no hardware recovery evidence. |

`ledger.jsonl` holds all 236 ordered dispositions with source and owner.
`ledger.json` records the pair, program digest, selection, distribution,
input errors and failure owners. Report ordinary successes out of 232 with
support and offline results separate. Retain exact errors in the local
workspace and redact private details before sharing. See `UPSTREAM`,
`LICENSE` and `NOTICE` for provenance and distribution terms.
