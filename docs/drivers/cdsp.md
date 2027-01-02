# SM8750 CDSP and FastRPC

PianoCdsp loads the stock CDSP images at run time from the firmware partition.
The PAS 18 image lives at `0x9d200000` and its PAS 0x25 DTB at `0x9eb00000`.
PianoSensors and PianoAudio use the two camera carve-outs for ADSP buffers.
A build with `PIANO_DSP_MEMORY_CDSP_CARVEOUT=1` restores the original
ADSP layout and keeps PianoCdsp off to prevent overlapping ownership.

| RAM boot arguments | Mode |
|---|---|
| `piano-cdsp=0` | ADSP buffers use the new layout. CDSP stays off. |
| omitted (S47+: on) | CDSP PAS and GLINK, and with `piano-fastrpc=1` the FastRPC unsigned PD and user client. Read `machdep.piano_cdsp_state` and `machdep.piano_fastrpc_state`. |
| `piano-cdsp=1` | CDSP PAS and GLINK. Read `machdep.piano_cdsp_state`. |
| `piano-cdsp=1 piano-fastrpc=1 piano-fastrpc-selfpd=0` | CDSP and the FastRPC SMMU and DMA pool stages. |
| `piano-cdsp=1 piano-fastrpc=1` | FastRPC unsigned PD and user client (the default set). Read `machdep.piano_fastrpc_state`. |

Set `PIANO_CDSP_AB=1` when building a RAM image to get CDSP off and CDSP
on menu entries sharing the same kernel collection and Data seed. Use the
two 8-CPU entries for the comparison. The on entry selects the
`/chosen/piano-boot-args-cdsp` ADT tail. Both leave FastRPC disabled.

## S47+: the NPU stack defaults on for the daily line

Both kexts now enable themselves when their boot argument is absent: PianoCdsp
(`package/PianoCdsp/PianoCdspPlan.c`, the enable knob) and PianoFastrpc
(`package/PianoFastrpc/PianoFastrpcPlan.c`). `piano-cdsp=0` / `piano-fastrpc=0` still
turn the stack off; there is no new switch. The daily ESP profile carries the
arguments D1 staged on pad1 (2026-12-16, section D1) explicitly -
`piano-cdsp=1 piano-fastrpc=1 piano-fastrpc-libdir=/private/var/piano/npu-dsp`, without D1's
`piano-fastrpc-trace=1` (one console line per invoke costs NPU throughput) - through `NPU_ARGS` in `tooling/k273/m2-sleep-args.py`, so
every daily boot reads the same audited run and the kext defaults are proven by
the boot itself, not only by the argument. The regress row `npu-cdsp-fastrpc-serving`
(`tooling/regress/checks.tsv`) fails the run when the stage is down, the worker is
parked at stage 4 (above) or the OIDs are absent; the state lines pass in the D1
form (`up=1` on both kexts, FastRPC at `stage=8 (serving)`).

PianoA830 retains ownership of the host CX vote. PianoCdsp combines its MXC
request with the camera and video requests through the shared regulator helper.
It releases its MXC and NSP proxy requests at handover and sends a zero
bandwidth vote to CO0 on stop and for the length of a system sleep. While FastRPC has active client sessions and a
valid board thermal sample below the 45 / 48 / 55 C hysteresis latch
(`PianoCdspPlan.h`, `PianoCdspDdr.h`), PianoCdsp also installs an active-session
peak bandwidth overlay on the shared apps DRV-2 voter (`Sm8750RpmhCdspIcc`)
across `SH0` (`qns_llcc`, bus width 16), `MC0` (`ebi`, bus width 4) and `ACV`
(`BIT(0)`), sorted by VCD, so CPU clock throttling does not lower `SH0` or
`MC0` beneath active CDSP -> LLCC -> DDR traffic; the vote withdraws on zero
sessions, on hot latch trip (`>= 48 C`, clearing strictly below `45 C`), and on
suspend or stop while preserving all other HLOS clients' votes.

FastRPC uses compute-cb@1 with 32-bit physical DMA addresses. The VM provides
wired contiguous memory for the internal pool and for each client buffer.
If low DMA memory is unavailable, the relevant stage or allocation fails.
A request that loses its reply after being sent can still have DMA in flight.
FastRPC keeps those pages wired and stops serving user requests for that boot.

**System sleep** (W-522). A CDSP that is up and handed over stays loaded and running, as on Linux, whose remoteproc driver has no
suspend step. PianoCdsp takes its DDR and CO0 votes back before the sleep and puts them in again at the wake; an idle CDSP collapses by
itself and holds neither CX nor DDR. Open FastRPC processes outlive the sleep; a job that still runs keeps CX up until it is done. Until
2027-01-01 the driver shut the CDSP down before every sleep, and the AOP kept the votes of that moment: `cdsp` held CX at level 5 for the
whole sleep ([power.md](../power.md) §3.8). Only a CDSP that is still starting, or broken, gets the whole stop (PAS shutdown); then the
wake loads it again and FastRPC starts anew. `machdep.piano_cdsp_state`: `sleeps_up=N` and `stops=N` count the two.

The unsigned PD's shell (`fastrpc_shell_unsigned_3`) and the libc++ pair come
in place from `dsp_a` and `dsp_b` through `DspVolume` (read-only ext4,
uncompressed EROFS and FAT16/FAT32 over `NativeUfs`), so a fresh install or OTA
update serves the tablet's own stock `dsp_a:/cdsp/` files out of the box without
bundling vendor binaries. When a file is outside the `dsp_a` set (such as
`libpiano_npu_skel.so` or an application DSP library), or if neither partition
slot carries it, `PianoFastrpc` searches in four tiers:

1. `dsp_a` / `dsp_b` via `DspVolume` (`cdsp/<name>` read-only from internal UFS);
2. the directory `piano-fastrpc-libdir` names (default `/usr/lib/npu-dsp`);
3. `/private/var/piano/npu-dsp` (system NPU skeletons such as `libpiano_npu_skel.so`, `root:wheel 0755`);
4. `/usr/local/lib/piano-dsp` (`root:admin 0775`, created and maintained by userland staging in `apply-update.sh`,
   `tooling/userland/install.sh`, and `tooling/installer/userland_seed.py` so unprivileged admin tools such as
   [DirectInfer](https://github.com/lenzhang/DirectInfer) and `llama.cpp`'s Hexagon HTP backend can stage
   `libggml-htp-v79.so` or custom Hexagon `.so` skeletons without modifying system directories).

### Public `libcdsprpc` userland contract (`piano-fastrpc-tools`)

The base userland unit `piano-fastrpc-tools` (`configs/userland.toml`, built natively from `tooling/native/fastrpc`)
stages the public Darwin FastRPC runtime and headers out of the box:

- `/usr/local/lib/libcdsprpc.dylib` (signed `arm64` Darwin FastRPC library, install name `@rpath/libcdsprpc.dylib`)
- `/usr/local/lib/libcdsprpc.so -> libcdsprpc.dylib` (relative symlink in `/usr/local/lib` so unmodified Linux/Android
  callers such as `llama.cpp` calling `dlopen("libcdsprpc.so", ...)` resolve via `dyld`'s default fallback search path)
- `/usr/local/include/piano-fastrpc/{remote.h,remote64.h,rpcmem.h,dspqueue.h,AEEStdDef.h,AEEStdErr.h}` (the six
  BSD-3-Clause Qualcomm FastRPC public headers), and `fastrpc_import.h` there (our own, BSD-2-Clause-Patent: read-only
  imports, below)
- `/usr/local/libexec/piano-fastrpc/{piano-fastrpc-hello,piano-fastrpc-dspqueue}` (on-device round-trip and packet-queue probes)
- `/usr/local/lib/piano-dsp` (`root:admin`, mode `0775`, application DSP skeleton directory)

That copy is installed after the driver has started. A shell that is still
missing after the bring-up's 30 tries no longer ends the driver for the rest
of the boot: the worker keeps stages 1-3 (the edge, the bypass streams, the
pool) and parks. `machdep.piano_fastrpc_state` then shows `stage=-4 (unsigned
PD shell) error=2 up=0 retries=0`, and its text says that a client's open
retries. Each open of the user client asks for one more run of stages 4-8 and
waits for its outcome (`retries` counts them). A shell that is there brings
the PD up and the open succeeds. A shell that is still missing parks again
and the open answers not-ready. Any other failure is final, as before. Host
tests: `shell_sources` in `package/PianoFastrpc/tests/fastrpc_host.cpp`.
Tablet gate: open.

The user client offers selectors 0 through 6 for invoke, allocate, free, mmap,
munmap, set option and DSP info, 8 to 11 for MEM_MAP, MEM_UNMAP, the end of the DSP process
and the import of writable memory, and 12 to 14 for read-only imports (next section). DMA buffer handles belong to the opening
connection. The reverse file service reads the DSP shell and libraries at run
time. Vendor firmware and DSP binaries are outside the repository.

A failed bring-up (`bringUp()` false) is torn down completely (PAS shutdown of the DSP then
the DTB, votes and AOSS load_state off, metadata and files released) and retried once per
boot unless a stop was requested: `machdep.piano_cdsp_state` carries `bringup retries=N
failures=M first_fail=<step> (<name>) error=<code>`; a second failure parks as before with
both reasons logged. The shared SCM layer never abandons an INTERRUPTED call; a stall logs
a report with CPU, DAIF, the GIC pending/active bits and the x6 session.
At CDSP start, immediately after its two GIC mappings, the baseline report (`PianoCdsp: smc: gic baseline P/N: ...`, one console line per part, each at most 200 bytes) runs that same register walk once: the secure wait-queue state first (`wq994=[e... a... p... g... p... r...]`), then cpu / daif / ICC_PMR_EL1 / ICC_HPPIR1_EL1 / GICR enables, then the GICD pending and active words and the detailed INTIDs (long pending lists continue on further lines and end with `(+N more)`). The stall report (`PianoCdsp: smc: stall P/N: ...`) carries the same fields after its request/resume/session fields.
A good boot's baseline report has numeric GICD/GICR fields and no `unmapped`; `unmapped` or a missing baseline report means the later stall diagnostic is not trustworthy.

Host tests exercise the protocol and build paths. The B1 audio and sensor
regression boot, B2 PAS and GLINK, and B3 calculator round trip require a tablet.

## Read-only imports: a file larger than the DSP's address space

For an inference program that runs a model file through the NPU in blocks. The program maps the file read-only and imports all of
it once. Then it maps two or three blocks at a time into its 3.5 GiB of DSP addresses, without a copy. Importing wires the pages
and builds their tables. Mapping a block only writes level-2 entries: 260 of them for 520 MiB. Unmapping clears them, invalidates the
bank's TLB and polls the SMMU for its confirmation every microsecond. Neither sleeps, logs or looks at the pages. Neither is
measured on a tablet yet; the program for that is at the end of this section. The DSP's own MEM_MAP and MEM_UNMAP take 0.20 ms
each, the same for 16 to 1024 MiB (DirectInfer, tablet 2, an rpcmem buffer). Map and unmap must stay in that order too.

The library calls are in `fastrpc_import.h` (installed in `/usr/local/include/piano-fastrpc/`):

```c
int import, fd;
fastrpc_import_readonly(file, file_bytes, &import, NULL);               // once; file: mmap(PROT_READ, MAP_SHARED)
fastrpc_window_map(import, offset, bytes, &fd, NULL);                   // per block
fastrpc_mmap(CDSP_DOMAIN_ID, fd, file + offset, 0, bytes, FASTRPC_MAP_FD);      // the DSP's own MEM_MAP
/* ... calls or queue packets that name the fd; wait for their answers ... */
fastrpc_munmap(CDSP_DOMAIN_ID, fd, file + offset, bytes);
fastrpc_window_unmap(fd);
fastrpc_import_release(import);
```

### The selectors

| Selector | Input | Output |
| --- | --- | --- |
| 12 `IMPORT_READ` | `{u64 address; u64 bytes; u64 flags}` (24 bytes, flags 0) | `{i32 import; u32 large; u32 tables; u32 pad}` (16 bytes) |
| 13 `IMPORT_RELEASE` | `{i32 import; u32 pad}` (8 bytes) | `{i32 status; u32 pad}` (8 bytes) |
| 14 `WINDOW_MAP` | `{i32 import; u32 flags; u64 offset; u64 length}` (24 bytes, flags 0) | `{i32 fd; u32 pad; u64 dsp}` (16 bytes) |
| 2 `FREE` (as before) | `{i32 fd; u32 pad}` | unmaps a window |

Address, bytes, offset and length are whole 4 KiB pages. `large` counts the 2 MiB blocks that are one entry, `tables` the level-3
tables of the others. `dsp` is the window's address as the SMMU sees it; DSP code uses the address that MEM_MAP gives it. An
import's id starts at 0x10000, so it is never a buffer's fd. A process can have 128 imports (see "Several connections
of one process"); a connection's windows share the 64 fds of its buffers. Selectors 0 to 11, their structures and their error
codes are unchanged. `IMPORT` (11) still wants writable memory. An older driver answers the new selectors `kIOReturnUnsupported`,
and the library `ENOTTY`.

| Error (library / IOReturn) | Meaning |
| --- | --- |
| `EINVAL` / `kIOReturnBadArgument` | not whole pages, outside the import, no such id, a structure of another size, flags not 0 |
| `EFAULT` / `kIOReturnVMError` | the range is not readable memory (the file ends before it, for example) |
| `ENOMEM` / `kIOReturnNoMemory` | over the memory budget, or all 128 places of the process are taken (a window: all 64 fds of the connection) |
| `ENOSPC` / `kIOReturnNoSpace` | no free run of DSP addresses for the window |
| `EBUSY` / `kIOReturnBusy` | import: all 10 compute banks are in use. Release: the import has a window in any connection of the process. Free: the window is registered |
| `ENOTSUP` / `kIOReturnUnsupportedMode` | a part of the range is copy-on-write: the file is mapped with `MAP_PRIVATE` (below) |
| `EPERM` / `kIOReturnNotPermitted` | `IMPORT_READ`, `IMPORT_RELEASE` or `WINDOW_MAP` from another process than the one that opened the connection |

### Several connections of one process

Each connection (each copy of the library) has a compute bank, 3.5 GiB of DSP addresses and a DSP process of its own. Read-only
imports belong to the **process**: an id that one connection got is good in all of them. So import the file once, and map its
windows where they are needed. The pages are wired once and counted once in the budget; a window costs its bank one table entry per
2 MiB and the budget 4 KiB.

- A window's fd is good only in the connection that mapped it.
- `IMPORT_RELEASE` works from any connection, and answers `EBUSY` while any connection has a window of that import.
- When a connection closes, its windows go and the imports stay, also those it made. The process's last connection takes them along.
- The process is known by its unique id and pid version, so a program that replaces itself with `exec` starts without imports.
  The id of another process's import is `EINVAL`.
- In the library, `fastrpc_window_map_domain` and `fastrpc_window_unmap_domain` also name the session by its effective domain id.
  The library has session 0 only, `CDSP_DOMAIN_ID`, for now; every other domain is `EINVAL`.
- **Older drivers** keep the ids per connection, and the first id of every connection is 0x10000. A sibling's id can then name the
  connection's own import, and the window shows the wrong bytes. Test once at the start: map a window of another connection's import
  before this one has imported anything. `EINVAL` means an older driver.

Host tests only; no tablet has run this yet.

### What holds for the memory

- **Read-only.** The entries allow no store and no instruction fetch, so a store of the DSP is an SMMU fault and does not change the
  file. A window as an output argument of a call is refused. No selector gives the CPU a mapping of a window.
- **The DSP can also read the rest of the window's first and last 2 MiB**, when the window does not start or end at a 2 MiB
  boundary of the import: it shares the import's tables. That is always memory of the same import.
- **Addresses.** A buffer or a window is aligned to its own size, and to 16 MiB at most (v1.3.12; until then to its size without a limit, so
  seven windows of 436 MiB left no room for a buffer of 157 MiB).
- **Contiguous memory.** 2 MiB that are contiguous and aligned in memory become one level-2 block entry, without a table. The
  offsets count from the import's start, so this needs luck with ordinary file pages.
- **The CPU's caches** are cleaned once, at the import. No call cleans or invalidates a window again. So nobody may change the
  file while it is imported.
- **The DSP's cache.** Addresses are used again for the next block. Register every window with MEM_MAP, and MEM_UNMAP it before you
  unmap it: the shell's unmap is what drops the old block's lines. (From the shell's code, not measured.)
- **A write to the file** during the import changes the same wired pages. The DSP may then read old bytes, new bytes or both,
  because the CPU's caches are not cleaned again. **A truncate** does not free the wired pages: the DSP goes on reading them, with
  zeros after the new end in the last page that remains. Neither can make the DSP read another program's memory. (From XNU's
  source: `ubc_setsize` and `memory_object_lock_page` leave wired pages.)
- **`MAP_PRIVATE` is refused** with `ENOTSUP`, before anything is wired. Such a mapping is copy-on-write, and XNU wires a
  copy-on-write page by copying it first, also for reading (`vm_object_iopl_request`). The DSP would read the right bytes, but the
  import would take the file's size in memory a second time without a word. Map the file with `MAP_SHARED`; `PROT_READ` is enough.
  The driver asks XNU for each region's share mode (`mach_vm_region`, which looks at no page). Memory of the program itself is
  refused only while it is copy-on-write, which it can be after a `fork`.
- **`munmap` by the program** does not end an import. The import holds the pages itself.

### Lifetimes

The process's connections together hold an import until its release. A window holds its import, and a call holds the windows it
names. `FREE` is refused while the DSP process has the window registered. When a call that uses the window has timed out, `FREE` and `IMPORT_RELEASE` succeed, but the addresses and the pages
stay until the DSP has answered that call or its process has ended. Then the entries are cleared, the bank's TLB is
invalidated and the driver waits for the SMMU's confirmation, and only after that the pages are unwired. When the program dies, the
driver ends its DSP process first and does the same. Without a confirmation the pages stay wired until the next restart, as for
every other buffer.

### Memory

| For a file of 18.6 GB (18,600 MB) | |
| --- | --- |
| the file's pages, wired (the same pages as with `mlock`, not a second copy) | 18.6 GB |
| level-3 tables, 4 KiB per 2 MiB (none for block entries) | up to 36 MB |
| level-2 entries, ready to copy | 72 KB |
| IOKit's own page lists, 8 bytes per page (not in the driver's budget) | about 36 MB |

**Together with `mlock`.** The counters and limits below are from XNU's source, which the tablet's kernel is built from; the 80 %
is from the kernel binary.

- A page has one wire counter of 16 bits (`vmp_wire_count`). `mlock` adds one and the import adds one, so a page of the model is at
  2. A window, MEM_MAP and a call add nothing. One more import of the same page adds one: at most 128 for each
  process that uses the NPU, for a file that is mapped once.
- At 65,536 the kernel stops with the panic `vm_page_wire: wire_count overflow`. Only a range that maps the same page tens of
  thousands of times gets there, and `mlock` alone does the same with such a range. The driver does not check for it.
- The system's count of wired memory counts a page once, however often it is wired. So the import of a file that is under `mlock`
  adds only the tables and lists above.
- XNU limits `mlock` to 80 % of the RAM, per process (`vm.user_wire_limit`) and for everything wired in the system
  (`vm.global_user_wire_limit`): about 19.8 GB on a 24 GB tablet. Over the limit `mlock` fails with `EAGAIN`. An import is the
  kernel's wiring and is not checked against it; only the driver's budget limits it, with `ENOMEM` before anything is wired.
- **The order matters: `mlock` first, then the import.** The system-wide check adds the size of the new `mlock` to everything
  that is wired already, also when those are the same pages. After an import of 18.6 GB, `mlock` of the same file fails with
  `EAGAIN`. Without `mlock` the import alone also keeps the pages in memory, until its release.
- While 18.6 GB are wired, about 1 GB is left below the limit for the kernel and every other program. Check what `mlock` returns.

The budget for ordinary buffers and writable imports is unchanged: 3/4 of the RAM, and at least 4 GiB less than all of it.
Read-only imports may also use what is between that and the RAM minus 4 GiB, because 18.6 GB do not fit 3/4 of 24 GB. Both share
the RAM minus 4 GiB. So a 24 GB tablet takes an 18.6 GB file, and **a 16 GB tablet takes at most 12 GiB**; there the
program has to import parts of the file and release them. `machdep.piano_fastrpc_state` shows `read_only=`, the bytes of read-only
imports with their tables, after `blocks=`, and `total=`, what both together may reach.

A program that keeps much memory on the DSP beside a large file can ask for more: `sudo sysctl machdep.piano_fastrpc_reserve_mb=3072`
leaves 3 GiB to everything else and not 4. Any value from 2560 MiB up to the RAM is taken, until the next start. It moves `total=`
alone, for what is allocated from then on; `limit=` and existing buffers stay. The default of 4096 is a cautious choice, not a
measured need; less than that can make macOS swap or end apps, so measure with the apps that are really open.

The new selectors are on the connection that every other NPU call uses. A process that cannot open it gets nothing new.

### Measuring

`tooling/native/piano-fastrpc-import/build-kit.sh` builds `out/piano-fastrpc-import/piano-fastrpc-import`. It needs no other file
on the tablet:

```sh
piano-fastrpc-import                                       # 520 MiB of a temporary file, 100 rounds
piano-fastrpc-import --window 434 --import 17600 --held 2 model.gguf   # blocks of 455 MB of a model, three mapped at once
```

It prints microseconds for the wiring, and the minimum, median, mean and maximum of map, MEM_MAP, MEM_UNMAP and unmap. The start
of the DSP process is in the first MEM_MAP, which has a line of its own. It runs no code on the DSP, so it does not show that the
DSP reads the right bytes.

## Large pages for the driver's own buffers

DirectInfer measured on a tablet that one HMX multiply gets slower the wider its result rows are spread: 2,048 rows of 8 KB take
6.7 to 6.9 ms within 4 MB, 7.7 ms within 16 MB and 9.8 ms within 64 MB. Their explanation is the SMMU's TLB. So a buffer of 2 MiB
or more that the driver allocates (`rpcmem_alloc`, and a DSP process's own heap requests) begins with as many contiguous 2 MiB
pieces as are worth the time it takes to get them. File imports are not changed (above), nor is the process's message arena.

| Piece | What the SMMU reads | One TLB entry can cover |
| --- | --- | --- |
| 2 MiB, aligned to 2 MiB | one level-2 block entry, no table | 2 MiB |
| ordinary pages, where 64 KiB happen to be contiguous and aligned | 16 level-3 entries with the contiguous bit | 64 KiB |
| ordinary pages otherwise (as before) | one level-3 entry | 4 KiB |

- **What a piece costs.** XNU has no list of contiguous memory. A search reads page after page where the last one ended, sleeps
  10 us after every 1,000 pages (`mutex_pause`), and copies pages in use out of the way. Then each piece, whatever its size, gets
  a VM object, kernel addresses, a change to write-combined with a TLB flush per page, a second descriptor and a release. The
  driver's own work on the memory is small: cleaning a piece out of the cache took 1.2 us for 64 KiB and 39 us for 2 MiB on a Mac
  mini, and XNU's zeroing 3 us and 11 us.
- **No search for 64 KiB pieces.** The first version asked for them after the 2 MiB ones. On tablet 2 that made a 352 MiB buffer
  take 1.93 s instead of 0.08 s, at about 0.35 ms a piece (DirectInfer): 20 ms would buy 57 of them, 1% of that buffer.
- **The rule.** A piece has to save more time than it costs. It saves the DSP about 2.3 ms, once, when it first maps the buffer, and
  takes 0.1 ms longer to get than ordinary pages (DirectInfer, tablet 2, 2027-01-02). That leaves 2.2 ms for the way to it, at
  12 us for each 2 MiB that XNU passes: 183 of them, 366 MiB. Several pieces that the buffer wants can share a longer way. The rest
  of the buffer is ordinary pages. There is no time limit: every walk is paid for, and one lap of the memory is the longest.
- **Why not a limit by size.** Until 2027-01-02 a buffer could look for 1 ms for each 2 MiB. On tablet 1 (16 GB, 20 minutes after
  its start) a 352 MiB buffer then took 97 to 100 ms instead of 28, 64 ms of it for a single piece. 176 ms would have been enough
  for all of the memory, and `none=1`: that piece was the only one. Each round freed it, and it lay right before XNU's place again,
  a whole lap away.
- **Why pieces may share the way.** XNU goes on behind the last piece that it gave. A buffer that does not ask leaves that place
  where it is. So the memory of a freed buffer is a lap away for the next one. If each piece had to pay for the lap alone, a
  program that is started again would never get large pages until XNU's place moved. 176 pieces pay for 404 ms, and a lap takes 64 ms
  on the 16 GB tablet.
- **What a search locks.** XNU's search (`vm_page_find_contiguous`) holds three locks of the whole system, the compressor's, the
  page queues' and the free pages', and lets go of them for 10 us after every 1,000 pages. Page faults on all CPUs need them.
  Nothing can stop a search. Without a piece it passes over all memory three times, with two zone collections between: 0.24 s on
  the 16 GB tablet, 0.42 s on the 24 GB one (28 failed searches, 11,690 ms). In v1.3.8 that broke the limit of 20 ms
  (`last_search_ms=398`). The 12 us come from these searches, the zone collections included. The lap of 64 ms says about 8 us.
- **The driver looks first.** XNU keeps its free pages one by one and has no count of larger pieces. So before each search the
  driver reads XNU's record of each page (`vm_pages`), without a lock, and applies XNU's own test, from the place where the last
  search ended. It asks only if the way to the next whole 2 MiB that is free or can be moved is worth it, and if XNU has the free
  pages to move others into. On a Mac mini the look took 2.6 ms for 16 GB, when it had to read all of it.
- **What is left.** It is a guess. If another driver has moved XNU's place, or pages in use have to be copied, a search takes
  longer. When that happens twice in one buffer, by more than a piece is worth, the rest of it is ordinary pages. If the piece goes
  in between, the search fails, and no buffer asks for 5 s, as in the GPU driver. Two buffers of this driver cannot take it from
  each other: one lock covers the look and the search. An allocation never fails because memory is fragmented.
- **A buffer without large pages.** `RPCMEM_ORDINARY_PAGES` (`0x100`) in the flags of `rpcmem_alloc`, `rpcmem_alloc2` or the user
  client's allocation: no search, 4 KiB pages as before. It is there to measure the gain against a control. Qualcomm's `rpcmem.h`
  uses bits 0 and 24 to 31, and Android's ION for Qualcomm chips bits 0, 13 and 16 to 31. All other bits are accepted and ignored.
- **Kernel addresses.** A piece comes with a kernel mapping. The driver gives it back at once and keeps the pages through a
  descriptor of their VM objects, so 2.5 GB of buffers take no lasting room in the kernel's address range, which the GPU's buffers
  need too. At most 128 MiB are mapped for a moment.
- **Caches.** XNU zeroes a piece through the CPU's cache before its pages become write-combined, and that change does not clean
  the cache. The driver cleans and invalidates the pieces before it maps them.
- **One view per handle.** A program maps such a buffer through a view, a descriptor over its pieces. For an unmap XNU asks the
  driver for the descriptor again and looks for the mapping only on the one it gets (`is_io_connect_unmap_memory_from_task` in
  IOUserClient.cpp, `makeMapping` in IOMemoryDescriptor.cpp). v1.3.8 made a new view each time, so no unmap found its mapping:
  memory and DSP addresses stayed until the process ended, and `rpcmem_free` said nothing (DirectInfer, tablet 2, 2027-01-02). Now
  the handle keeps the view from the first mapping until it is freed. The handle and each mapping hold the view, and the view holds
  the buffer, so the last of them gives everything back. All of it happens under the connection's lock.
- **Unmap before free.** After the free the handle is gone, so a mapping that is still there cannot be unmapped with
  `IOConnectUnmapMemory64` any more; it keeps its memory until the connection closes. `rpcmem_free` does it in the right order, and
  with `PIANO_FASTRPC_TRACE=1` it writes one line for an unmap or a free that fails.
- **The end.** As for every buffer: the level-2 entries are cleared, the bank's TLB is invalidated, the SMMU confirms, and only
  then are the pages unwired and the addresses given out again. No valid entry is ever changed into another valid one, which is
  what the SMMU's break-before-make rule asks for. Without the confirmation everything stays.

`machdep.piano_fastrpc_state` ends with a line that says how the buffers are made up, in bytes (an example):

```
pages 2m=12582912 64k=0 4k=489684992 last_2m=12582912 last_64k=0 last_4k=463470592 searches=6 misses=0 paused=0 none=1 search_ms=9 last_search_ms=9
```

`2m`, `64k` and `4k` are all live buffers of the driver's own, the arenas included (they are in `4k`). `last_*` is the newest buffer
of 2 MiB or more, of any program. `searches` counts the pieces asked for since the start, `misses` the failed ones, and `paused` the
buffers that did not ask because of a miss in the last 5 s. `none` counts the buffers that stopped because no further piece was
worth the way. `search_ms` is the time that large pages have cost since the
start, and `last_search_ms` that of the buffer in `last_*`: the searches and everything each piece needs, the cleaning and the
release included. For a buffer that did not ask it is the look alone. Read the line right after an allocation, and keep it with the
measurement: without large pages in `last_2m` the run says nothing about them.

Measured by DirectInfer on tablet 2 with v1.3.8 (2027-01-02): 352 MiB take 41 to 44 ms, and 20 to 22 ms without large pages. The
DSP's first use of such a buffer takes 390 to 480 ms with ordinary pages only. Once the model file is wired, few pieces are left
(88 MB large, 1,091 MB small), so a program should allocate its large buffers before it imports its model. Not measured yet: the
rule above.

## D1: the NPU lane probe (REA 2026-12-16)

The D1 kit is one RAM image and one pad check. What it needs:

- Boot arguments: `piano-cdsp=1 piano-fastrpc=1 piano-fastrpc-libdir=/private/var/piano/npu-dsp
  piano-fastrpc-trace=1`, appended after the base kernel arguments through `PIANO_EXTRA_ARGS` when
  `tooling/bootimg/build-ram-images.py` builds the macOS RAM image (the qualify cdsp lane's set).
  `PIANO_CDSP_AB=1` is not usable for D1: both of its entries leave FastRPC disabled.
- Userland: the `tooling/userland/stage.py` unit `piano-npu-dsp` stages the unsigned PD's shell
  (`fastrpc_shell_unsigned_3`) and the libc++ pair from the owner's local `dsp_a`/`dsp_b` copy into
  `/usr/lib/npu-dsp`, with `/private/var/piano/npu-dsp` as the fallback (above). The unit installs
  after the driver has started; with the shell present the stage-4 park turns into `up=1`.
- The neural-engine helper's skeleton `libpiano_npu_skel.so` is installed in the same directory by the unit
  `piano-ane-helper` ([ane.md](ane.md) section 7).
- The built-in unit `piano-fastrpc-tools` (`tooling/native/fastrpc`, `tooling/native/piano-fastrpc-hello`,
  `tooling/native/piano-fastrpc-dspqueue`) stages `/usr/local/lib/libcdsprpc.dylib` (`libcdsprpc.so` symlink),
  the six public headers in `/usr/local/include/piano-fastrpc/`, and `piano-fastrpc-hello` + `piano-fastrpc-dspqueue`
  in `/usr/local/libexec/piano-fastrpc/`. `tooling/native/npu-coreml-probe` builds the Core ML / Vision / MPS probe.
- KC space: nothing to add. Both kexts are already linked in the current collection: the KC precheck's KC at
  claude/next 973383f8c (2026-12-16, 31 natives) lists PianoCdsp (DATA 17.1 KiB) and PianoFastrpc (DATA 24.2 KiB),
  with `__DATA` 397.5 KiB free and a largest gap of 228.5 KiB (`kc-space.py --brief`). The exclusion recorded in
  docs/STATUS.md for the c17 release is history; D1 needs only the boot arguments and the userland above.

Pad gate after `fastboot -s "$SERIAL" boot "$image"`:

    npu-coreml-probe --model <dir>/sample.mlmodelc --predictions 500 --htp-roundtrips 1000

Expected lines, the REA's root-cause branch: `compute devices = cpu, gpu` (no neural-engine entry;
the host control prints `ane, gpu, cpu`), the plan's support and preferred lines, `cpu inferences/s`
and `gpu inferences/s`, `fastrpc ready = stage=8 (serving) up=1 error=0` - the world-readable line
(`machdep.piano_fastrpc_ready`: stage name, up flag and last error only; the gate reads this one as a
normal user) - the full `fastrpc state` text under `sudo npu-coreml-probe ...` (root only: it carries
the pool's physical addresses; a normal user's probe prints `fastrpc state = needs root (sudo
npu-coreml-probe ...)`), and `htp roundtrip/s`. B1 (audio and sensor), B2 (PAS and GLINK) and
B3 (calculator) pass on the same boot.

### D1 vision: do Apple's Vision features still work, and how fast

The owner question of 2026-12-16: with no Apple Neural Engine, do subject lift, Live Text, image
classification and person segmentation still work, and at what speed. The same probe answers it in a
`vision` mode; the pad command is the same binary pushed over ssh:

    npu-coreml-probe vision [--image PATH] [--vision-runs 5]

With no `--image` the probe synthesises the test image at run time (Core Graphics / Core Text): a
1600x1200 light background, three lines of large dark text ("PIANO VISION PROBE", "LIVE TEXT SECOND
LINE", "LIVE TEXT THIRD LINE") and one solid dark disc. Nothing is downloaded and no photo of a real
person is involved. The owner can pass a real photo with `--image PATH` instead; then the content
checks (the Live Text strings and the person note) judge that photo instead of the synthetic one.

What each line means:

- `compute devices = ...` - the Core ML device list, the D1 root-cause line (`cpu, gpu` on the pad
  means the neural-engine registry is empty for this identity).
- `image = ...` - the input the requests ran on: the path given, or `synthetic 1600x1200 (...)`.
- `vision <name> devices[<stage>] = ...` - the compute devices Vision supports for that request at
  that compute stage (the stage names are Vision's own, e.g. `VNComputeStageMain`). This is the line
  that shows whether Vision lists a neural engine on this identity: the host control lists `ane` for
  every request except text-fast, which lists only `cpu`; on the pad expect no `ane` anywhere.
  `unavailable (...)` means the request does not expose its devices at all.
- `vision <name> = works|fails, ...` - the request on the default device choice: the result count
  (`instances` + `mask` for foreground-mask, `observations` for text, `classifications` for classify,
  `mask` for person segmentation), then `first` (the warm-up run, which pays the model load - part of
  what the owner experiences), `median` and `max` of `runs` timed runs. On `fails`, the error domain,
  code and description follow.
- `vision <name> [cpu]` / `[gpu]` - the same request forced onto that device.
  `unavailable (<device> not supported on stage <stage>)` means the API does not offer that device
  for the request - on the host control, foreground-mask offers no CPU and text-fast offers no GPU.
- `vision text-* strings = ...` and `match = ...` - what Live Text read back and whether it matches
  the drawn lines (`yes` / `partial` / `no`).
- `vision person-* note = ...` - printed only with the synthetic image, which has no person: the mask
  content is not judged, but the latency is real. With `--image`, the owner judges the mask content.

Names: `foreground-mask` (VNGenerateForegroundInstanceMaskRequest), `text-accurate` and `text-fast`
(VNRecognizeTextRequest at the two recognition levels), `classify` (VNClassifyImageRequest),
`person-balanced` and `person-accurate` (VNGeneratePersonSegmentationRequest at the two quality
levels). Every run gets a fresh request handler: a reused handler answers later performs from cached
observations, whose sub-millisecond "latencies" would measure nothing.

Host control (an M5 Pro Mac, a working ANE identity, 2026-12-16, synthetic image, 5 runs): every
request `works`; Live Text read all three drawn lines at both levels (`match = yes`);
foreground-mask found 1 instance (512x512 mask); classify returned 1303 classifications; the person
masks were produced but not judged. Medians in ms (default / forced cpu / forced gpu):
foreground-mask 12.5 / - / 19.9; text-accurate 137.3 / 99.3 / 131.4; text-fast 20.3 / 18.5 / -;
classify 24.7 / 76.3 / 23.6; person-balanced 17.0 / 100.2 / 48.0; person-accurate 41.3 / 719.6 /
41.7. The pad run is the measurement: the same lines, with no `ane` in any devices list.

### D1 mps-device: the MPS gates on the installed device (REA 2026-12-16)

`npu-coreml-probe --mps-device` inspects the system Metal device. It prints one
`mps <key> = <value>` line each for: the class name, `MPSSupportsMTLDevice`, `supportsFamily:` for
1001..1011 / 3001..3003 / 5001, `gpuCoreCount` (responds + value), the three memory limits, `name`,
`isLowPower`, and the 17 private `supports*` SPIs (responds + value each - guarded by
`respondsToSelector:` and called via `objc_msgSend` only when the device answers, so a missing selector
never crashes). It then prints nil / non-nil for `MPSMatrixMultiplication` (4x4, alpha 1 / beta 0) and
`MPSCNNConvolution` (a tiny 1x1 descriptor through `initWithDevice:weights:` - the path Espresso takes).

Failure reporting: the probe does **not** force `MTL_DEBUG_LAYER` on. There is no public setter for the
private `MTLReportFailureTypeEnabled` that gates MPS's nil-return diagnostics, and the only public lever
(`MTL_DEBUG_LAYER=1`, the Metal API validation layer) wraps the device - class becomes `MTLDebugDevice`
and private selectors like `gpuCoreCount` are hidden - which would distort the very gate readings this
mode takes. The probe reports the ambient `MTL_DEBUG_LAYER` state and the private symbol's visibility;
the caller opts in with `MTL_DEBUG_LAYER=1` when they want the nil reason printed at the cost of a
wrapped device.

Host control (Apple M5 Pro, 2026-12-16): `class = AGXG17SDevice`, `MPSSupportsMTLDevice = 1`,
`gpuCoreCount = 20`, both kernels non-nil, all 17 `supports*` respond. Run the same probe on the pad
to record its device and kernel-construction results:

    npu-coreml-probe --mps-device

### PAS completes and ready times out

The piano boot DT and the SM8750 Linux DTSI list CDSP SMP2P items `<94 432>`
in **inbound, outbound** order from the APPS host's perspective. The CDSP
firmware writes `slave-kernel` to item 94 and reads `master-kernel` from
item 432. The step3.6.1 driver uses the inverse directions in the APPS/CDSP
private SMEM partition (PIDs 0 and 5). It publishes item 94 and then waits on
item 432, which the host itself should have published. This accounts for the
item-discovery timeout at step 18. The DSP writes its initial failure-reason
text to separate global item 601 before the SMP2P handshake.

The analysis selects a single correction to the CDSP item directions.
The corrected handshake still needs silicon qualification.

The boot DT has consecutive `no-map` carveouts for the PAS 18 image
(`0x9d200000 + 0x1900000`) and PAS 0x25 DTB (`0x9eb00000 + 0x80000`).
The CDSP node also references the `0x82600000 + 0x100000` global-sync region.
PianoCdsp uses these exact reservations and gates GLINK and FastRPC on
SMP2P readiness.
