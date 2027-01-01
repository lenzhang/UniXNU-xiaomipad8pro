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
  BSD-3-Clause Qualcomm FastRPC public headers)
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
munmap, set option and DSP info. DMA buffer handles belong to the opening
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
