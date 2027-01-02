# PianoAne: the neural-engine interface and its transport

PianoAne presents the IOKit interface macOS's neural-engine clients open (`ANEDriver`, `H11ANEIn` and their user
clients) and forwards each matched call to ONE root user-space helper through a control service,
`PianoAneControl`. The helper does the work (on the Hexagon NPU through PianoFastrpc, or anything else); the kext
only moves bytes under fixed bounds and never interprets a request. The helper can be replaced without a new kernel
or trust-cache entry.

The kext is always linked (`configs/k27-native-kexts.txt`) and has no boot argument. Without a helper it behaves
exactly as the proof kext did: no `ane-type` in the device tree, so no client is offered an engine, and every call gets
the proof's recorded reply (`PianoAneAbi.h` `recordAndReply`, byte for byte, host-tested for all 22 method rows).

Sources: `package/PianoAne/` (`PianoAne.cpp` the IOKit glue, `PianoAneTransport.h` the header-only core with no IOKit
types, `PianoAneControl.h` the wire header, `PianoAneAbi.h` the method rows and open rules, `PianoAneProperties.h` the
property and publish tables, `PianoAneTrace.{h,cpp}` the call trace). Descriptor: `tooling/k27/kext/PianoAne.json`.
Build: `tooling/k27/build-native-piano-ane.sh` (host suite, objects, import check).

## 1. Services, user clients and open rules

| Service (personality) | Provider | User clients |
|---|---|---|
| `ANEDriver` | `IOResources` | `H1xANELoadBalancerDirectPathClient` for the direct types, else `H11ANEInUserClient` / `H11ANEInDirectPathClient` |
| `H11ANEIn` | `IOResources` | `H11ANEInUserClient`, `H11ANEInDirectPathClient` |
| `PianoAneControl` | `IOResources` | `PianoAneControlUserClient` (root, one at a time) |

The class names are the ones the 27.3 sandbox profiles allow (`appsandbox-common.sb`: `H11ANEInDirectPathClient`,
`H1xANELoadBalancerDirectPathClient`; `aned`: `H11ANEInUserClient`). The profiles' `iokit-user-client-class` filter
matches superclasses too, so the hierarchy follows the reference: `H1xANELoadBalancerDirectPathClient` derives from
`H11ANEInDirectPathClient`, which derives from `H11ANEInUserClient` (checked on a Mac with the reference driver:
`ane-control-probe open ANEDriver 1` reports `H1xANELoadBalancerDirectPathClient`, conforming to
`H11ANEInDirectPathClient`).

Open types follow the reference's measured answers (`PianoAneAbi.h` `openDecision`): without the neural-engine
entitlement `ANEDriver` opens types 1 and 4 (the direct path) and refuses the others with `kIOReturnUnsupported`
(`0xe00002c7`); `H11ANEIn` refuses every type; with it, `ANEDriver` type 6 is refused with `kIOReturnInternalError`
and the rest open. IOKit's own entitlement check (`IOUserClientEntitlements`) is off: the rule above is the only one.
No user client takes IOKit's default locking: calls run concurrently, the core serialises under its own lock.

## 2. Forwarding

A call that matches one of the 22 method rows, with inline structures, is forwarded while a helper is attached AND
ready (SetReady 1), the state in which an engine is offered (section 5). A helper that is attached and not ready
changes nothing for any client: every call gets the no-helper reply from the kext itself, whatever the helper does
(it may be stopped, die, or be replaced), and a request's shared events are not looked at. After SetReady 0 new calls
get the no-helper reply again; calls already in the table still finish. The control service's personality says so with
`ForwardsWhenReady` = true: a helper that must stay without effect reads the key before it opens the service (on a
kext without it, attaching alone forwards every call). A forwarded call:

1. the kext snapshots the call (scalars, the inline input up to `0xc50` bytes, sizes, the async reference words) into
   a request with a 10 s deadline and wakes the helper; the caller sleeps interruptibly;
2. the helper takes it with `WaitRequest`, may read and write the caller's memory under the bound rules (section 4),
   and answers with `Complete`;
3. the caller wakes with the helper's status and outputs, or with `kIOReturnUnsupported` on its deadline, the helper's
   death or a malformed Complete, or `kIOReturnAborted` when it was itself aborted.

Every way out has an end: helper death (the sweep wakes every caller), helper hang (the call's deadline), a full
table (64 requests: refused at once), the caller's abort (the request is cancelled and the helper told). A call held
for its shared events has no deadline while held (below). A call that races the helper's exit gets the no-helper
reply.

Each control call is admitted for its connection's generation and counted until it returned, its side effects
included. The helper's exit (close or death) sweeps the table, then waits for those calls before the next helper may
attach; every state change in the core checks the call's generation again under the lock. An old connection's call
therefore cannot complete, unmap or lock anything of a later helper (ids and tokens are predictable), and a mapping
that finishes after the sweep is released, never installed (`kIOReturnNotAttached` / `kIOReturnNotFound`).

Async calls (direct selector 2 carries a wake port): a successful Complete keeps the request "async pending" (the
deadline argument, 0 = 60 s, at most 600 s); `AsyncNotify` sends completions to the client's wake port; the deadline or
the helper's death sends the abort completion set with `SetAbortCompletion`, or only releases the reference when none
was set (a call the kext answered takes it from its announcement on, below). `kPianoAneAsyncFinal` as Complete's deadline makes the reply final: the reference is released at once with no
message (the reference driver answers the direct request in the call). The kext owns the wake port's send right only
after a successful return and releases it exactly once; on an error return IPC destroys it.

The completion target is an address the client jumps to, so the helper never chooses it: AsyncNotify's and
SetAbortCompletion's callback and refcon are accepted only when each appears as a u64 at a 4-aligned offset in the same
client's own selector-0 inputs (the open call, `0x88` bytes; up to 64 distinct ones kept per client, an identical
reopen adds nothing, past 64 the oldest goes; dropped at close), in the request's own inline input or CopyIn
evidence (kept while the request is async pending; it grants no access after Complete), or in its async reference
words; otherwise
`kIOReturnNotPermitted` (`refused_async_target`).

### Shared events (direct selector 2, the list at `+0xc30`)

Core ML's completion-handler predictions, Vision's async paths and text recognition hand the engine IOSurface shared
events: waits (the request may start only once each event reached its value) and signals (values the engine sets
as the request goes). ANEServices builds a `0x1808`-byte list (wait count, signal count, then up to 64 waits at
`+8` and 64 signals at `+0xc08`, `0x30` bytes each: port name, type, value) and stores its address at `+0xc30` of the
`0xc50` request; it frees the list when the call returns. The kext serves the list itself (the helper never sees it,
and could not reach the client's ports):

1. In the call it copies the list from the user client's task (the reference driver's task too), refuses a count
   above 64 (`kIOReturnBadArgument`) and an unreadable list (the VM status), and resolves every port name in that task
   (`IOSurfaceSharedEvent::retainFromTask`; a name that is not a shared event: `kIOReturnNotFound`, every event already
   resolved released). Each such refusal is immediate and counted as reason `bad_events`.
2. A wait whose value is reached is satisfied now; for each other one the kext registers an IOSurface notification
   (`notifyListener` on its one listener, the request id as context, outside its lock). The request is held, not
   visible to the helper, until every wait is reached. A registration failure refuses the call with its status
   (reason `no_memory`).
3. An async no-wait call (scalar 0 is 0: what Apple's client sends with events) is answered at once with success and
   no outputs, as on the hardware; its header then carries `kPianoAneRequestAnswered` and the kext owns the wake port's
   reference. The rule: every call the kext answered ends with exactly one message to the client, the helper's final
   AsyncNotify or the failure message; never silence, and type 0 is never signalled without one of them following.
   So the helper is shown the call's announcement first (WaitRequest returns its header and inline bytes with
   `kPianoAneRequestAnnounce`, after notices and before any queued call; the call stays where it is) and sets the
   failure message with SetAbortCompletion (result `kIOReturnInternalError`, the completion words with state 0, to the
   target the client's open named); SetAbortCompletion is accepted for an answered call held, queued, dequeued or async
   pending. The helper completes the call with status 0 and no outputs (a final reply or outputs are refused) and
   reports its result, an error too, by its own final AsyncNotify; the kext sends no failure message after it. Every
   other end sends the failure message after the call's type 0: an error Complete, the deadline of a queued or
   dequeued call, the helper's exit or death (held, queued, dequeued), the kext's stop (its drain still sends:
   `sendAsyncResult64` needs only the wake port's right). The client's own close sends and signals nothing: its calls
   only release. Left: a helper that dies between the answer and its SetAbortCompletion leaves no failure message (a
   next helper cannot know the client's target); the call ends silently at the sweep and is counted (`events_lost`).
   A wait-mode or synchronous call with events (Apple's client sends none) is served too: its caller waits, the
   event waits included.
4. Signals: types 2 and 3 (sent, started) when the helper takes the request, before WaitRequest returns; type 0 once
   before the outcome the client hears: when a request the helper took ends (the call's return), and for an answered
   call before its one message (its final message or its failure message). Types 1, 4, 5 and above are never
   signalled (the reference signals them only for firmware chaining). A request that never ran and sends no message,
   and every request of a closed client, signals nothing.
5. No time bound while held, as on the hardware (a wait never reached holds forever): a held request ends when its
   waits are reached, at the client's close, the helper's death or the kext's stop. Held requests have two limits
   instead, from the table's size, checked in the call under the lock: all clients together at most
   `kPianoAneMaxHeld` (32), one client at most `kPianoAneMaxHeldPerClient` (16); a call that would be held beyond either
   is refused at once (`queue_full`). A call's deadline starts when it is queued: an answered one has 60 s
   (`kPianoAneDefaultAsyncMs`; ExtendDeadline adds, capped at 600 s from the queueing) until the helper's Complete,
   then ends with its failure message (queued) or is cancelled (dequeued, kind 3; its Complete ends it with the
   failure message); a waiting caller has its call's 10 s. A held waiting caller sleeps with no deadline
   (`IOLockSleep`, interruptible): its waits reached wake it to take up its deadline, a signal ends it (`caller_abort`,
   `kIOReturnAborted`), the client's close, the helper's death and the kext's stop end the request and wake it
   (`caller_abort`, `helper_died`, `kIOReturnNotAttached`). After the kext stopped a call with events is refused
   (`no_helper`).
6. Notifications cannot be cancelled: one that fires after its request ended or went on finds nothing
   (`events_callbacks_stale`). Each notification retains its event and the listener; the listener is made on first
   use (it waits for IOSurfaceRoot) and released when the kext stops.

The imports (`com.apple.iokit.IOSurface`, a library in `PianoAne.json`): `retainFromTask`, `notifyListener`,
`signalCompleted`, `getCompletedValue`, `IOSurfaceSharedEventListener::listener`; the tablet's 27.3 collection
exports all five.

## 3. The control ABI (`PianoAneControl.h`, version 2)

Version 2 serves the clients' shared events (the Answered and Announce flags, SetAbortCompletion for an answered
call, the held limits, reason `bad_events`, the `events_*` counters). One interface, no compatibility: Hello refuses any other version (`kIOReturnUnsupported`) and the
connection's every other selector then returns `kIOReturnNotAttached`; the helper refuses a kext of another version
the same way.

| Sel | Name | Scalars in | Struct in | Out |
|---|---|---|---|---|
| 0 | Hello | helper ABI version | - | kext version, max in flight, max copy, max caller map |
| 1 | SetReady | ready 0/1, ane-type | architecture (<= 15 chars + NUL) | - |
| 2 | WaitRequest | timeout ms (<= 60000) | - | RequestHeader + inline bytes (`kPianoAneWaitBytes` holds any record; a smaller buffer gets the records that fit it, else `kIOReturnNoSpace` and the record stays queued) |
| 3 | Complete | id, status, scalar count, scalar 0, async ms | the call's struct output | - |
| 4 | SetAbortCompletion | id, result [, callback, refcon] | u64 args (<= 16) | - |
| 5 | AsyncNotify | id, result, final, callback, refcon | u64 args (<= 16) | - |
| 6 | ExtendDeadline | id, extra ms | - | remaining ms |
| 7 | CopyIn | id, address, length | - | the bytes (inline or by descriptor; capacity >= length, length bytes returned) |
| 8 | CopyOut | id, address | the bytes (inline or by descriptor) | - |
| 9 | MapCallerRange | id, address, length | - | helper address, length, token |
| 10 | MapSurface | id, surface id, flags | - | helper address, length, token; SurfaceInfo |
| 11 | Unmap | token | - | - |
| 12 | SurfaceLock | token, kind, options, lock 1 / unlock 0 | - | seed |
| 13 | GetStats | - | - | Stats (every counter of `PIANO_ANE_STATS`) |

WaitRequest also returns notices: kind 2 (a client closed) and kind 3 (a call was cancelled: Complete it, the result is
ignored), and announcements (kind 1 with `kPianoAneRequestAnnounce`: set the call's failure message; the call itself
comes later). A refused bound rule returns `kIOReturnNotPermitted`, an id that is not in flight `kIOReturnNotFound`.

## 4. Bounds: what the kext lets the helper touch

The kext touches a calling process's memory only for that process's in-flight request, in the task that issued it,
and only where the request's own bytes point. The evidence is always the kext's own snapshot (the inline input taken
at the call, and CopyIn results it keeps), never memory the caller could change afterwards.

| Primitive | Rule |
|---|---|
| CopyIn, CopyOut, MapCallerRange | `[address, address + length)` lies inside a range named by the evidence: a u64 base and a u64 length at a 4-aligned offset (overflow-safe; length 0 refused) |
| CopyIn at a named address | a u64 equal to the address at a 4-aligned offset allows up to 64 KiB from it (CopyIn only) |
| CopyIn / CopyOut size | at most 1 MiB per call |
| MapCallerRange | at most 1 GiB, read-only; only the caller's pages wholly inside the range are mapped (wired while mapped), a partly covered first or last page (16 KiB, a process's page) is a private zero-filled page with just the range's bytes, copied at map time; the helper gets the address of the range's first byte and the range's length |
| MapSurface | the surface id appears as a u32 at a 4-aligned offset in the evidence; looked up in the caller's task (`IOSurfaceRoot::lookupSurface`); writable only with the flag; at most 1024 live mappings |
| SurfaceLock | on a live mapping; locks are counted per (kind, options), any number of them, up to 64 distinct (kind, options) per mapping; an unlock needs a held lock of the same kind (IOSurface validates its options); every held lock is undone at Unmap or the helper's death |
| Evidence | CopyIn results become evidence up to 4 MiB per request (one under 64 bytes is charged 64, so the budget alone bounds their number and memory); the inline input always is |

Mappings and locks belong to the request's client: at the client's close they are orphaned (still unmapped by the
helper), at the helper's death every lock is undone and every mapping released.

An access is admitted only while the request is dequeued; the request's end (Complete, its deadline, the caller's
abort, the client's close, the helper's death) closes admission in the same locked step. An access admitted before
that keeps the calling thread from returning until it ended (the thread waits, uninterruptibly, for the kext's own
bounded VM or lookup call; the helper's side of a copy is read or wired before the access, never inside it). The caller
maps of a request whose caller still waits (a successful or refused Complete, the helper's death, a map that finished
after the request ended) are unmapped by the calling thread itself before it returns; a cancelled request keeps the
maps it already had until its late Complete, Unmap or the helper's death, as specified.

## 5. The device tree and the properties

While a helper is attached and ready, `syncPublish` applies the publish table (`PianoAneProperties.h`) in order and
removes it in reverse when the helper becomes unready or exits:

| Node | Key | Value |
|---|---|---|
| root | `platform-name` | `t6050`, 32 bytes NUL-padded; never overwritten or removed when it existed before |
| `/arm-io/ane0` (created when the tree has none) | `name`, `device_type` | `ane0`, `ane` |
| `/arm-io/ane0` | `ane-type` | SetReady's value, 4 bytes, as given |

So no client can see the engine without the platform name. Both services carry the `DeviceProperties` dictionary of
`kDeviceProperties` (10 keys, among them `NumANECores` 16 and `BondedModeSupported` the number 0); the board type and
architecture follow SetReady while ready.

## 6. Readouts

- `machdep.piano_ane_state` (root, text, one `key=value` per line; the shared events: `events_requests`,
  `events_answered`, `events_announced`, `events_waits`, `events_waits_reached`, `events_signalled`,
  `events_callbacks_stale`, `events_lost` (answered calls that ended with no message), the gauge `events_waiting`,
  `refused_bad_events`; held limits count in `refused_queue_full`): helper pid and generation, forwarding, ready,
  ane-type, `helper_detaching` and `helper_ops` (control calls still running), every counter, refusals by reason, the last refusal (selector, path, reason), `platform_name_added`,
  `ane_entry_created` and one `publish_row_N` line per publish row (published / pre-existing).
- `machdep.piano_ane_trace` (root, binary, version 2): the last 128 calls (pid, process, path, selector, sizes, status,
  reason, request id, client id, wait, the first 256 input bytes); decode with
  `package/PianoAne/tests/read_trace.py`.
- Console lines: `PianoAne: helper attached pid=N generation=G`, `helper detached pid=N reason=R`,
  `helper pid=N speaks ABI V, kext 2: refused`,
  `platform-name published` / `kept (already present)` / `removed`, `ane-type published type=0x.. arch=..` /
  `removed (reason)`, `first forwarded call path=P sel=S pid=N`, `deadline request=I sel=S pid=N (K more suppressed)`.

## 7. The helper: what computes, and when an engine is offered

`piano-aned-helper` (unit `piano-ane-helper`, on by default; a task of PianoHelper; log `/private/var/log/piano-aned-helper.log`)
is the root helper behind this service, built natively from `tooling/native/npu/anehelper` and `tooling/native/npu/dsp-skel`.

| File | What it is |
|---|---|
| `/usr/local/libexec/piano-aned-helper` | reads the compiler's input graphs, Espresso networks and MIL programs, answers the calls; it computes nothing itself |
| `/usr/local/libexec/piano-ane-dsp` | its child with the one DSP session: translates a graph into a plan for the skeleton, checks it, runs it (FastRPC linked in) |
| `/usr/local/libexec/piano-ane-cpu` | its child without rights, with the system's own CPU runtime, for every program the DSP does not cover, and while the DSP child is away |
| `/private/var/piano/npu-dsp/libpiano_npu_skel.so` | the skeleton: matrix (HMX) and vector (HVX) unit operators, beside the three stock files (`cdsp.md`) |

**The gate.** The helper attaches and says SetReady 0. SetReady 1 comes only after all of this, in order:

1. the file `/private/var/db/piano-ane-disabled` does not exist (the emergency switch; it is read at each start);
2. `machdep.piano_fastrpc_ready` says `stage=8 (serving) up=1`; it is read again after 0.25 s, 0.5 s and so on up to every 8 s, for 180 s;
3. the DSP child opened the skeleton, which is the version it was built with and holds the matrix unit and its memory;
4. four proof programs (matrix unit; vector units; shapes; zeros) gave the plain CPU executor's results within 2 % of each output's size.
   The last one is depthwise and plain 3 x 3 convolutions of inputs that are all zero, cut off at zero, or zero in patches.

When one fails, the log has `not ready: REASON`, and the helper stays attached and idle until it is told to stop: no engine is
published, no call is forwarded (section 2), nothing restarts it, and every client works as on a Mac without a neural engine. Before
the proof a mark is written to the disk (`/private/var/piano/ane-store.proof`) and taken away after it. If two proofs of the same
helper never ended (the tablet went down in them), there is no third one.

**Old programs.** The helper reads a network from the input graph the daemon's compiler leaves in `/Library/Caches/com.apple.aned/tmp`
and keeps a copy in `/private/var/piano/ane-store`. The daemon's cached program outlives that folder: one that was compiled while no
helper was there could only be refused, at every load. Before SetReady 1 the helper removes such programs from the daemon's cache (no
input graph, no copy, not an ML Program, its model still on the disk), so that the next load compiles them again; the log has
`daemon cache: N old programs without the compiler's input removed, to be compiled again`. One met later is refused and removed once.

**After the gate.** Every program is run once when it is built, with made-up inputs, on the DSP and by the plain executor; when an
output differs by more than 3 %, or the program has a unit the translation does not know, or it is too large to check (20 billion
multiplications), it is the CPU child's. (Up to 10 % passes when it is at most four times what float16 itself makes of that output,
the plain executor in float16 against float32: a text detector's scores are nearly 0 and have few digits left.) A DSP call that fails or takes longer than 3 s ends the child, and the CPU answers that
same request; the first call after 30 s starts a new child, which has to pass the proof again. After 30 s without a call the child
ends, so the DSP sleeps.

An ML Program with several configurations (the text recognizers have 22, one for each width of a line) is a graph for each. The
first request of a configuration is computed by the CPU child (`because=its configuration is being translated`) while its graph is
read and built; the next ones run on the DSP. Six graphs of one program are held; the four configurations asked for last are read
again when the program is loaded the next time. An Espresso network with several configurations stays on the CPU.

**Functions and parts of an ML Program** (`W-659`, GitHub #70). A model's functions need not be named `main`: the system's text
encoder `md10-text-encoder` has `main_ctx_512` and `main_ctx_77`. The create names `<model>_<function>__Op<N>_...`; the helper takes the
model the client holds open whose name that is and whose `model.mil` has that function. Where the engine computes several parts of
one function, the compiled program has a procedure for each (`main_ctx_512_ane`, `main_ctx_512_ane0`), with one create for each part
(`Op0`, `Op2`). Each part is a function of its own in the cut, and the CPU child compiles the one it is asked for
(`e5rt_e5_compiler_options_set_mil_entry_points`, as Core ML does). A tensor that goes into a part and is a result of it too is copied
in the cut: the runtime leaves such a result at zero without an error.

**What a refused create costs.** Core ML does not remember it. Measured on a Mac (27.2.1) with the engine's loads refused inside the
client process and the real `md10-text-encoder`: one load of the model compiles it twice and asks for both parts twice, then
fails; the next load does the same. There is no way on to the CPU, because Core ML's older engine takes no model with a
function name, and no status of ours changes that (the runtime looks only at yes or no). So a refused program of this kind keeps
`ANECompilerService` at a full core for as long as its client tries: it has to be served.

A configuration's steady run time is measured on each side: the CPU child's first-load run (while its graph is read and
built) and the DSP's first run (after the background build). When both are measured and the CPU is faster by more than 10 ms and
by at least a quarter (`cpu_ms * 4 <= dsp_ms * 3`), its later requests go to the CPU child, and one log line says so:
`route id=... procedure=N name=... to=cpu cpu_ms=X dsp_ms=Y`. Otherwise, and while the CPU's time is not yet measured, the DSP
stays the default.

**Compiled graphs and packed plans on disk.** The helper keeps what it compiled from a model in `<store>/cache` (256 MiB at
most, oldest use out): `<store>/cache/<version>/<kind>-<digest>.bin`, where `<version>` is a hash of the helper build's
sources and the skeleton's ABI header (`build-anehelper.sh`; a new helper removes folders of other versions at its start)
and `<digest>` is the content digest. An ML Program's lowered graph (`AGGraph` with its float32 weights) is stored under the
SHA-256 of `model.mil`, every weight file the model names and the procedure's tensor descriptors (`anemil.c`, kind `graph`);
the next create or configuration asked for loads it without parsing the model text or converting the weights again. The
DSP child stores its compiled plan, packed float16 weights and port offsets under the graph's digest (or the SHA-256 of
the flat graph block for an Espresso graph; kind `dsp`) once `np_check` passed; a later build loads it without `np_build`
or `np_check`. Entries are written beside the final name and renamed into place, carry a SHA-256 of the payload, and a
short or corrupt entry is removed and rebuilt cleanly; both files are keyed by the build, so an old build's entry is
never read by a new one. What a cold helper does before this cache (from the source): `create` calls `ag_cut_mil`
(parses model.mil, writes the cut MIL for every procedure) and `ac_prepare`, which proves every procedure in the CPU
child (`build_mil`: one E5RT compile per configuration against the cache folder in `store/run/<hash>/cache`); the first
request's translation calls `ag_load_mil` (parses model.mil again, converts the weights to float32), then the DSP
child's `np_build` translates and packs the weights to float16 and `np_check` runs the DSP and the plain executor. The
system's own compile in the client before a create (41 s of the 42.9 s in the kit16 text-recognition measurement) does
not reach the helper and is not changed by this cache.

By hand on the tablet: `sudo /usr/local/libexec/piano-ane-dsp --probe` runs the session and its proof alone.

## 8. Tests

The helper and skeleton operator tests run on the host via `bash tooling/native/npu/anehelper/tests/run-anehelper-host.sh`,
`python3 tooling/native/npu/anegraph/tests/test_graph.py` and `python3 tooling/native/npu/dsp-skel/tests/test_skel.py`.
The skeleton's own operator code runs there on a model of the DSP's units; the model rounds as IEEE does where the vector unit has its
own format (a sum of zeros included, `dsp-skel/UPSTREAM`), and says nothing about speed.

On a tablet (macOS 27.3, 2026-12-27, `ane_sweep vision`): the proof passes 4 of 4 in 0.12 s. 36 Vision requests give 27 answers,
1 error and 8 "not offered", as on a Mac. On the DSP: the three networks of text recognition (44 ms for the detector, 69 ms for each
recognizer, whose CPU time is 37 ms), subject lifting (604 of 604 operations) and the two saliency heads; every other network names
its reason in `cpu_because`. No SMMU fault. Text recognition takes 1.8 s from the second picture on, subject lifting 0.2 s.

Host (`bash package/PianoAne/tests/run-ane-host.sh`, also in CI): the core under ASan+UBSan and under TSan (state
machine, deadlines, queue full, helper death with callers, async pending and live mappings, client close, every bound
rule with its overflow, straddle and TOCTOU cases, the evidence budget, surfaces and locks, the async target rule, the
final reply, the deadline timer's arm order, accesses racing Complete / deadline / close (the caller waits; its maps
are torn down before it returns), an old connection's calls after a replacement, the caller-map page layout (every
byte the helper can read is a named one or zero), WaitRequest buffers that fit only some records, six callers against
two helpers with a reaper; the shared events against a model of the IOSurface event: the list at 64 / 65 and forged
counts and ports, signals by type and their order before the message, waits held and released, a callback during
the registration, two waits on one event and two requests on one event, a callback after the request was taken, the
pipeline whose consumer comes first, the announcement and exactly one message per answered call (the helper's message
after success or a refusal; the failure message after an error Complete, the deadline of a queued or dequeued call,
helper death in every state, kext stop; nothing after the client's close; `events_lost`), the held limits for all
clients and for one, no time bound while held (held past the old 60 s, then run), a model as unkind as IOSurface (the
registered value passed, a failed registration that stays and fires later, the client's freed event reference
signalling ~0), and callers, helper, work loop and client closes at once), the no-helper replies against a verbatim copy of the
proof kext's, the open rules, the property and publish tables (order, pre-existing values, every failure point), the
trace decoder, `tests/ane-control-probe.c` built for arm64e and arm64 (and its self-test run), and
`tests/ane-proof-probe.m` built.

Tablet (root, the transport's own test, independent of the real helper):

```
ane-control-probe hello
ane-control-probe stats
ane-control-probe ready 0x220 h16 60        # rows appear, then go; watch the console lines and piano_ane_state
ane-control-probe serve-refuse 120          # SetReady 1 (offers an engine), then every forwarded call printed, its named ranges read, then refused
ane-control-probe die-mid-request 60        # SetReady 1, then the helper-death sweep: the caller returns, nothing is left
ane-control-probe open ANEDriver 1          # status and user-client class
ane-proof-probe admission                   # as the user, while ready and after: MobileGestalt's answer, Core ML devices
sandbox-exec -p '(version 1)(allow default)(deny iokit-open-user-client)(allow iokit-open-user-client (iokit-user-client-class "H11ANEInDirectPathClient" "H1xANELoadBalancerDirectPathClient"))' ane-control-probe open ANEDriver 1
```

Only the tablet can settle: the runtime `ane0` entry being seen by MobileGestalt (`platform_name_added`,
`ane_entry_created`, the gestalt answer while ready and after the helper exits), `lookupSurface` for a surface the
caller holds (MapSurface status and `rule_lookup_failed`), async completion delivery to a wake port passed with no
reference (`async_sent`, the client's callback firing), and mapping a 25 MB program buffer (MapCallerRange status,
length and `edges outside=N nonzero=0` in `serve-refuse`).
