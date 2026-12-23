# Front-end recordings (PFR1)

A recording is the Metal call stream one process made into the Direct front end, in the text format of
`../FrontendRecord.hpp`: object shapes, command buffer and encoder lifecycle, pass attachments, bindings, draws,
dispatches, blits, fences, events, presents and commits. It holds no buffer or texture contents, no `setBytes`
payload, no label or other app string and no address or identifier of the machine; objects are numbered in order of
first sight.

## Replay (the gate row)

```sh
tooling/metal/c179/direct/frontend-replay.sh RECORDING TREE [--fast] [--keep DIR] [--expect 'merged_passes>0' ...]
```

`TREE` is a source tree built with the producer recipe (Pure Direct bundle in `out/metal-unified/pure-direct`,
`out/direct-a830/arm64e`). The row compiles TREE's bundle-host interposer and mock kernel, replays the recording
through TREE's front end and engine with zero-filled payloads of the recorded sizes, and prints the counters
(`analyze-frontend-replay.py`): command buffers total / failed with the failure-detail histogram, display holds
taken / ended / failed, swaps shown / dropped, merged passes and pass-end reasons, GPU submissions per buffer,
transient peak, credit waits and tile bytes. It exits non-zero when a buffer failed, an expectation is not met or the
replay itself could not run (an unknown line or a missing object is a harness problem, not a result).
`RECORDING` may be `synthetic:NAME` for the recordings `synth_recordings.py` writes.

## Taking a recording on a tablet (read-only for the system)

The recorder is compiled into the plugin (`DirectFrontRecord.inc`) and is idle until its trigger file exists: one
relaxed atomic load and a clock read per command buffer. A plugin with the recorder is a userland kit (a new
`NativeAdrenoMetal` binary), not a live change. Under the pad lock:

1. `touch /var/tmp/piano-frontend-record.PROGRAM` (PROGRAM is the process name: `WindowServer`, `Maps`, `Weather`,
   `Finder`). Optional contents `seconds=N max_mb=M` (defaults 10 s and 32 MiB; at most 120 s and 256 MiB). The
   process polls the file at most once a second, at its next command buffer. A sandboxed app (Maps) may not see
   /var/tmp: the recorder also looks for the same file name in the process's own temporary directory, and logs both
   paths once, at its first command buffer after launch (`frontend-record: trigger A or B`; step 2's command with
   a `--last` reaching back to the launch shows it).
2. Wait N + 2 s, then read where it wrote:
   `log show --last 2m --style compact --predicate 'subsystem == "com.unixnu.piano.direct" AND category == "record"'`
   prints `frontend-record: start PATH ...` and `frontend-record: end PATH lines=... bytes=... truncated=...`.
   PATH is `piano-frontend-record.PROGRAM.PID.N.pfr` next to the trigger (else in the other directory).
   `frontend-record: cannot open an output file` means no capture. The file is written every 250 ms while the
   process draws and ends with an `eof` line at the time limit, at the size cap (`truncated=1`) or when the process
   exits; a file without `eof` is from a process that crashed or stopped drawing (still replayable).
3. Copy PATH to the host (`sudo cat PATH` through the user ssh when the file belongs to another user), then remove
   the trigger and the output file (`rm` of the two files; one capture per trigger modification time: touch the
   trigger again for another capture).
4. On the host: `frontend-replay.sh PATH TREE`.

A recording names the program and carries object sizes, formats and call counts only; run `privacy-scan.py` on it
before it is copied anywhere public anyway.
