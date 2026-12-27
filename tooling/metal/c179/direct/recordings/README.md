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
The front end never sees a swap, so a tablet's recording names none, and whether a submit takes a display hold depends on
what the swaps before it showed. The row therefore runs `annotate_scanout.py` first: it adds `swap` lines where the
recording leaves no doubt (every synchronous buffer writes exactly one surface; several in a row are one frame; a surface
written in one run only may be a picture and is not swapped) and prints how many it inferred. Otherwise the taken, refused
and unshown holds are `n/a`.
`RECORDING` may be `synthetic:NAME` for the recordings `synth_recordings.py` writes.

## Taking a recording on a tablet (read-only for the system)

The recorder is compiled into the plugin (`DirectFrontRecord.inc`) and is idle until its trigger exists: one relaxed
atomic load and a clock read per command buffer, one `openat` a second. A plugin with the recorder is a userland kit
(a new `NativeAdrenoMetal` binary), not a live change. Only root arms it. Under the pad lock:

1. Find DIR, the process's own temporary directory (the recorder uses nothing else; it must be owned by that user or
   root and not group/world-writable):
   - WindowServer (user `_windowserver`): `sudo -u _windowserver getconf DARWIN_USER_TEMP_DIR`;
   - an app of the login user: `getconf DARWIN_USER_TEMP_DIR` as that user; a sandboxed app (Maps) uses its container,
     `~/Library/Containers/com.apple.Maps/Data/tmp`;
   - in doubt: the recorder logs `frontend-record: trigger DIR/piano-frontend-record.PROGRAM` once per process, at its
     first command buffer: `log show --last boot --style compact --predicate 'subsystem == "com.unixnu.piano.direct" AND category == "record"'`.
2. Create the trigger as root with a new token (1 to 32 of `A-Z a-z 0-9 _ -`):
   `sudo sh -c 'umask 022; printf "token=ws1 seconds=10 max_mb=32\n" > "DIR/piano-frontend-record.WindowServer"'`.
   It counts only as a regular root-owned file not writable by group or others (no symlink, no FIFO); mode 0644, as
   the process (here `_windowserver`) must read it. One capture per
   token: the same token again, also after a restart of the process, records nothing; use a new token for the next
   capture. Defaults 10 s and 32 MiB; at most 120 s and 256 MiB per capture, 512 MiB per DIR and boot.
3. Wait N + 2 s, then:
   `log show --last 5m --style compact --predicate 'subsystem == "com.unixnu.piano.direct" AND category == "record"'`
   prints `frontend-record: start DIR/piano-frontend-record.PROGRAM.TOKEN.pfr ...` and
   `frontend-record: end ... lines=... bytes=... reason=time|cap|exit|error`; `no capture for token ...` says why
   nothing was recorded (token used, budget spent, file exists). The file (mode 0600, owned by the process's user) is
   written every 250 ms and ends with `eof` (`truncated=1` at the cap, `error=1` when the recorder stopped itself); a
   file without `eof` is from a process that crashed.
4. Copy it to the host: `sudo cat DIR/piano-frontend-record.PROGRAM.TOKEN.pfr` through the user ssh. Then
   `sudo rm DIR/piano-frontend-record.PROGRAM DIR/piano-frontend-record.PROGRAM.TOKEN.pfr` (the two files only).
5. On the host: `frontend-replay.sh FILE TREE`.

A recording names the program and carries object sizes, formats and call counts only; run `privacy-scan.py` on it
before it is copied anywhere public anyway.

## Maps render-pass counter

Replay the first two encoders of the Maps recording to check that one merge
produces one GPU submission. The full recording has 60 four-encoder frames,
so expect 180 merges. Every encoder updates a fence. The separate statistics
probe at the end of the run contributes no recorded submissions.

```sh
tooling/metal/c179/direct/frontend-replay.sh synthetic:vectorkit-pair . --fast \
    --expect 'render_encoders==2' --expect 'merged_passes==1' --expect 'gpu_submissions==1' --expect 'host_render_passes==1'
tooling/metal/c179/direct/frontend-replay.sh synthetic:vectorkit-fence-every-encoder . --fast \
    --expect 'merged_passes==180' --expect 'gpu_submissions==60'
```

For a saved Maps smoke log, run `python3 tooling/metal/c179/direct/tools/maps_pass_merge.py rpass-maps-open.txt 1`
with the number of completed pans as the last argument. VectorKit can use framebuffer fetch
to draw the primary scene in a single encoder on Apple1. Between two samples from
the same process, a rise in `end_last` alone shows no opportunity to merge.
This is INFO. A rise in `merged` shows the optimization ran. If only other pass
ends rise alongside `end_last`, inspect the split reasons before blaming the merge code.
