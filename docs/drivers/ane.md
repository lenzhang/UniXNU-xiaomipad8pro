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

A call that matches one of the 22 method rows, with inline structures, is forwarded while a helper is attached:

1. the kext snapshots the call (scalars, the inline input up to `0xc50` bytes, sizes, the async reference words) into
   a request with a 10 s deadline and wakes the helper; the caller sleeps interruptibly;
2. the helper takes it with `WaitRequest`, may read and write the caller's memory under the bound rules (section 4),
   and answers with `Complete`;
3. the caller wakes with the helper's status and outputs, or with `kIOReturnUnsupported` on its deadline, the helper's
   death or a malformed Complete, or `kIOReturnAborted` when it was itself aborted.

Every way out has a deadline: helper death (the sweep wakes every caller), helper hang (the call's deadline), a full
table (64 requests: refused at once), the caller's abort (the request is cancelled and the helper told). A call that
races the helper's exit gets the no-helper reply.

Each control call is admitted for its connection's generation and counted until it returned, its side effects
included. The helper's exit (close or death) sweeps the table, then waits for those calls before the next helper may
attach; every state change in the core checks the call's generation again under the lock. An old connection's call
therefore cannot complete, unmap or lock anything of a later helper (ids and tokens are predictable), and a mapping
that finishes after the sweep is released, never installed (`kIOReturnNotAttached` / `kIOReturnNotFound`).

Async calls (direct selector 2 carries a wake port): a successful Complete keeps the request "async pending" (the
deadline argument, 0 = 60 s, at most 600 s); `AsyncNotify` sends completions to the client's wake port; the deadline or
the helper's death sends the abort completion set with `SetAbortCompletion`, or only releases the reference when none
was set. `kPianoAneAsyncFinal` as Complete's deadline makes the reply final: the reference is released at once with no
message (the reference driver answers the direct request in the call). The kext owns the wake port's send right only
after a successful return and releases it exactly once; on an error return IPC destroys it.

The completion target is an address the client jumps to, so the helper never chooses it: AsyncNotify's and
SetAbortCompletion's callback and refcon are accepted only when each appears as a u64 at a 4-aligned offset in the same
client's own selector-0 inputs (the open call, `0x88` bytes; up to 64 distinct ones kept per client, an identical
reopen adds nothing, past 64 the oldest goes; dropped at close), in the request's own inline input or CopyIn
evidence (kept while the request is async pending; it grants no access after Complete), or in its async reference
words; otherwise
`kIOReturnNotPermitted` (`refused_async_target`).

## 3. The control ABI (`PianoAneControl.h`, version 1)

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
ignored). A refused bound rule returns `kIOReturnNotPermitted`, an id that is not in flight `kIOReturnNotFound`.

## 4. Bounds: what the kext lets the helper touch

The kext touches a calling process's memory only for that process's in-flight request, in the task that issued it,
and only where the request's own bytes point. The evidence is always the kext's own snapshot (the inline input taken
at the call, and CopyIn results it keeps), never memory the caller could change afterwards.

| Primitive | Rule |
|---|---|
| CopyIn, CopyOut, MapCallerRange | `[address, address + length)` lies inside a range named by the evidence: a u64 base and a u64 length at a 4-aligned offset (overflow-safe; length 0 refused) |
| CopyIn at a named address | a u64 equal to the address at a 4-aligned offset allows up to 64 KiB from it (CopyIn only) |
| CopyIn / CopyOut size | at most 1 MiB per call |
| MapCallerRange | at most 1 GiB, read-only; only the caller's pages wholly inside the range are mapped (wired while mapped), a partly covered first or last page is a private zero-filled page with just the range's bytes, copied at map time; the helper gets the address of the range's first byte and the range's length |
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

- `machdep.piano_ane_state` (root, text, one `key=value` per line): helper pid and generation, forwarding, ready,
  ane-type, `helper_detaching` and `helper_ops` (control calls still running), every counter, refusals by reason, the last refusal (selector, path, reason), `platform_name_added`,
  `ane_entry_created` and one `publish_row_N` line per publish row (published / pre-existing).
- `machdep.piano_ane_trace` (root, binary, version 2): the last 128 calls (pid, process, path, selector, sizes, status,
  reason, request id, client id, wait, the first 256 input bytes); decode with
  `package/PianoAne/tests/read_trace.py`.
- Console lines: `PianoAne: helper attached pid=N generation=G`, `helper detached pid=N reason=R`,
  `platform-name published` / `kept (already present)` / `removed`, `ane-type published type=0x.. arch=..` /
  `removed (reason)`, `first forwarded call path=P sel=S pid=N`, `deadline request=I sel=S pid=N (K more suppressed)`.

## 7. Tests

Host (`bash package/PianoAne/tests/run-ane-host.sh`, also in CI): the core under ASan+UBSan and under TSan (state
machine, deadlines, queue full, helper death with callers, async pending and live mappings, client close, every bound
rule with its overflow, straddle and TOCTOU cases, the evidence budget, surfaces and locks, the async target rule, the
final reply, the deadline timer's arm order, accesses racing Complete / deadline / close (the caller waits; its maps
are torn down before it returns), an old connection's calls after a replacement, the caller-map page layout (every
byte the helper can read is a named one or zero), WaitRequest buffers that fit only some records, six callers against
two helpers with a reaper), the no-helper replies against a verbatim copy of the
proof kext's, the open rules, the property and publish tables (order, pre-existing values, every failure point), the
trace decoder, `tests/ane-control-probe.c` built for arm64e and arm64 (and its self-test run), and
`tests/ane-proof-probe.m` built.

Tablet (root, the transport's own test, independent of the real helper):

```
ane-control-probe hello
ane-control-probe stats
ane-control-probe ready 0x220 h16 60        # rows appear, then go; watch the console lines and piano_ane_state
ane-control-probe serve-refuse 120          # every forwarded call printed, its named ranges read, then refused
ane-control-probe die-mid-request 60        # the helper-death sweep: the caller returns, nothing is left
ane-control-probe open ANEDriver 1          # status and user-client class
ane-proof-probe admission                   # as the user, while ready and after: MobileGestalt's answer, Core ML devices
sandbox-exec -p '(version 1)(allow default)(deny iokit-open-user-client)(allow iokit-open-user-client (iokit-user-client-class "H11ANEInDirectPathClient" "H1xANELoadBalancerDirectPathClient"))' ane-control-probe open ANEDriver 1
```

Only the tablet can settle: the runtime `ane0` entry being seen by MobileGestalt (`platform_name_added`,
`ane_entry_created`, the gestalt answer while ready and after the helper exits), `lookupSurface` for a surface the
caller holds (MapSurface status and `rule_lookup_failed`), async completion delivery to a wake port passed with no
reference (`async_sent`, the client's callback firing), and mapping a 25 MB program buffer (MapCallerRange status,
length and `edges outside=N nonzero=0` in `serve-refuse`).
