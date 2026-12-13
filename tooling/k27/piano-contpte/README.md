# 4 KiB user leaf experiments

Run from the repository root with a staged k27 source tree. Both tests
compile optimized and ASan/UBSan host executables in temporary storage.

```sh
python3 tooling/k27/test-piano-contpte.py "$XNU"
python3 tooling/k27/test-piano-timebase.py "$XNU"
```

The sampling test counts a window at first observation, then classifies
it once at the first complete snapshot. A partial snapshot cannot hide a
later opportunity. Counters are per CPU. The deduplication state belongs
to the window and survives changes of CPU. The harness supplies this
state and serializes observations. A real implementation must tie its
lifetime to a leaf table, aligned slot and generation.

The writer experiment asks what would happen if we *only* added promotion
to a kernel with the original leaf writers. It compiles the staged
`write_pte_fast`, `pte_set_wired` and `pmap_enter_pte` bodies with 4 KiB
VM and hardware pages. Host stubs record the requested invalidation range
and emulate atomic updates. The seven inputs exercise a same-PA enter,
wiring, removal, compression, write protection, AF clear and cache attribute
change at every position. A counterexample means that the writer can
leave a hinted group inconsistent **if called without prior demotion**.
A passing test reproduces the hazard. The ordinary kernel does not promote
these user mappings.

The control replays a proposed full-group break, ordering, invalidation,
completion, make and publication sequence before repeating each operation.
The model admits only ordinary WB, OSH, user RW, non-executable, initialized
private data with matching attributes and a consecutive aligned output
range. The fixture assumes VM ownership. It checks descriptor bits, ordering
and conservative ref/mod propagation. Events are abstract. The test cannot
establish barrier effects, exclusion against reverse mappings, page-table
lifetime, ASID reuse or concurrent fault behavior. It does not call the
complete VM or the surrounding pmap routines.

The separate fault-around experiment tracks three consecutive successful
demand writes inside one map and window, then plans up to three forward neighbors.
It tests boundaries, gaps, occupied slots, short allocations, incomplete
zeroing and changed state after dropping locks. Its masks represent page
claims. There is no allocator, page insertion, permission grant or dirty
tracking in this model. A production implementation would need per-page
accounting, wakeups and recovery from partial prepare or enter failure.
In particular, `vm_fault_complete` does not feed ordinary zero-fill faults
to its page-in/cache-hit sequential detector. A shared object hint by
itself cannot establish a run of private write faults.

These tests supply no boot option or sysctl. A successful run cannot
qualify a kernel patch. The clock experiment separately replays the
staged scale, decrementer and conversion routines with simulated register
writes and the fixed CoreAudio and Swift arithmetic described in
[the boot argument notes](../../../docs/k27-userland-args.md#mach-time-on-piano).

## K-0164 production path

Run `python3 tooling/k27/test-piano-mthp64k.py "$XNU"` on a staged Native4K
tree including patches through 0164. The earlier experiments above still test
individual writers in isolation. This test extracts the actual opt-in control,
regular free queue entry, steal, removal and grab functions, VM transaction,
descriptor construction, publication, reverse lookup, range removal, split and
TLBI operand code. It models the underlying colour lists and PV operations,
lock ordering and barrier callbacks. It checks the placement of calls in the
surrounding XNU functions separately. The executable and source mutations must
both fail their checks.

The watermark fixture supplies one complete run and varies the free count
from 0 through 16,001 with and without waiters. It also crosses the count,
minimum, reserve and target near zero and `UINT32_MAX`. A 64-bit oracle
checks each admission, the `pressure` delta and the pages left on the queue.
A separate unsigned overflow sanitizer pass covers the same cases.

The default for `piano-vm-mthp64k` and `vm.piano_mthp64k` is 0. Mode 1 batches
sixteen anonymous pages. Mode 3 also hints the translations. Mode changes
affect new attempts. Full aligned removal of a hinted group increments
`unmap_fast` once. A partial removal or a protection change splits the group
first, even after switching to mode 0. Read `vm.piano_mthp64k_stats` as
cumulative event counts. Each batch represents one zero-fill decision and
sixteen resident pages. The VM zero-fill statistics count actual pages zeroed,
including allocations rolled back before publication. Preflight can expand a
missing L3 table without waiting. A failed expansion falls back to a single
page. The host tests do not establish the performance, interrupt latency or
hardware TLB behavior of either mode.

The free queue tracks occupancy even in mode 0. A bitmap preserves complete
blocks when the 32,768-entry FIFO wraps. The bulk test fills 65,540 blocks,
steals pages, and checks recovery past an ineligible block. The separate
supply test controls the number of steals so its hit ratio describes only the
injected workload. Compare deltas of `batch`, `miss`, `busy`, `pressure` and
`rollback` over matching intervals when evaluating a device trace.

The same command builds a pthread race fixture. Each transition under the free
lock checks counts and full bits against a membership model. Eight workers
contend for sibling PVHs in 512 groups. Alternating rounds give a forward
writer the owner lock first. Each group must split once and preserve all
unrelated leaves. Forced yields inside the break amplify contention. The
reported retry count is specific to these host mutexes and the artificial
delays.
