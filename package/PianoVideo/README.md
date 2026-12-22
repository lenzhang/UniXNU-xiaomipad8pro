# PianoVideo

piano's video core for native macOS 27: the SM8750 Iris (VPU 3.5) that decodes H.264, HEVC and VP9 and encodes H.264 and HEVC in
hardware. **V2 power/PAS is tablet-confirmed** for three cycles in `vid-v2c5`; **V3 INIT/version, ten collapse/resume cycles and legal teardown are tablet-confirmed** in `vid-v3b`.
V4 is tablet-confirmed in `vid-v4a`: one real 320×240 AVC AU produces the exact active NV12 golden hash and safe teardown.
V5c is tablet-confirmed: one actual caller AU traverses VT and Iris into an IOSurface-backed golden callback.
V7e/V8 are tablet-qualified in stock QuickTime for the owned Main320×240 and High1920×1080 AVC fixtures: 60 native/client frames, zero dropped, optical motion confirmed. V9 adds bounded HEVC Main/Main10 and P010 for qualification; its firmware and playback behaviour remain unqualified.
`piano-video=6 piano-video-vt=1` publishes the bounded AVC/HEVC qualification endpoint. 27.3's guest gate is a registry match for `AppleVideoToolboxParavirtualizationDriver` followed by `IOServiceOpen(type=0)` on `AppleVideoToolboxParavirtualizationUserClient`; it does not require `kern.hv_vmm_present`.

General native streaming skips the legacy RAW sentinel fill and redundant per-packet text on its startup path. HFI packets,
ownership checks, binary error histories and the OPB/output-START/PSC/FBD/publication evidence remain; the single-picture
golden qualification keeps its sentinel and detailed trace. Synchronous session preparation still precedes readiness.
First-input elapsed uptime is logged separately from console receipt time; optical startup parity remains unqualified.

Native sessions replace the boot-time diagnostics and initialize the core on demand.

- `piano-video=6 piano-video-vt=1`: one exclusive demand session for bounded progressive AVC
  Baseline/Main/High through1920×1080 or HEVC Main/Main10 through3840×2160. Parse actual parameter sets and complete one-picture samples, preserve opaque tokens, use two owned DMA
  input slots with eight frame credits, and continuously pump HFI while guest replies are pending. RAW slots recycle after
  checked active-row NV12/420v or P010/x420 copies into scoped IOSurface clients; split DPB stays firmware-owned. Finish joins
  pending completions without sending HFI EOS. Invalidation cancels the old epoch and joins before bounded
  STOP/CLOSE/PAS/routes/TLB teardown. Unsafe quiesce retains DMA and poisons future opens.
  V9 synchronous flags0/2 retain the original reply until frame completion, with an eight-second bound and no receive-thread wait.
  AVC keeps its256MiB/N16 policy; HEVC backs its complete guarded N10 layout rounded to2MiB, capped at768MiB.
  At1080p this uses188MiB for Main10 or148MiB for Main8, including both scratch generations and invalid guards.
  The eight software access-unit staging buffers hold 4 MiB each (32 MiB per session).
  In-place format changes, protected content, other profiles/chroma, concurrent sessions and non-IDR starts remain unsupported.

Register operations use bounded waits, and failed native startup quarantines DMA and power. A core that fails later is stopped, and started again by the next open, only when the stop is proven. See `docs/drivers/video.md`.

| File | What |
|---|---|
| `PianoVideo.cpp` | IOService and native decoder/encoder entry points, MMIO mappings, firmware and DMA ownership |
| `VideoSurvey.h` | clock decoding, load votes and thermal operating-point limits |
| `VideoOps.h` | portable: the register access path (the write log, regmap-style read-modify-writes, bounded polls), steps and errors |
| `VideoRpmh.h` | portable: cmd-db lookups, corners, one ACTIVE-TCS transaction on apps DRV-2, the video's MXC/MMCX/MM1 votes |
| `VideoPower.h` | portable: Iris power-on and power-off in Linux's VPU 3.5 order |
| `VideoFirmware.h` | portable: V2's pin, the image's place in the carveout, PAS 9 + MP_VIDEO_VAR under the secure-call lock, PAS shutdown |
| `VideoSmmu.h` | portable: V3's SMMU plan, our table for the UC region, the bank and routes, the teardown |
| `VideoHfi.h` | portable: V3's queue table and queues, HFI gen2 packets and answers, the boot words |
| `VideoSession.h`, `VideoGeometry.h`, `VideoBuffers.h`, `VideoArena.h` | bounded AVC/HEVC session, codec-specific sizes, guarded arenas and same-bank tables; a session arena on the page-list API (no whole-arena kernel mapping, one kernel view per CPU-touched buffer) |
| `VideoFixture.h` | own generated SPS/PPS/IDR; reproduction, SPS inspection and software golden verification in `tests/fixture_host.py` |
| `tests/session_host.cpp` | asynchronous scripted peer, counts 1/4/7/64, reordered replies, checksum and failure injection (host evidence only) |
| `VideoBringup.h` | native power, PAS, SMMU, HFI startup and cleanup |
| `VideoLifecycle.h` | portable: the core's states (safely off, active, draining, quarantined) and generation; fencing every session at a stop |
| `VideoHw.h` | the facts, each with its source |
| `FatVolume.c/h`, `QcomMdt.c/h`, `Sm8750Scm.c/h` | copies of PianoPower's (the build checks them byte for byte; Sm8750Scm is MIT); FatVolume serves the shared loader's ESP source |
| `tests/bringup_host.cpp` | native startup, power sequencing, PAS, SMMU, cleanup and quarantine against a SoC model; the controlled stop, each way it can stay unproven, and the restart |
| `tests/lifecycle_host.cpp` | the state machine over all short sequences; the interrupt gate with real threads |
| `tests/core_restart_host.py/.cpp` | the kext's own close, release and stop functions over that model: siblings, sleeping workers, two closes at once, wired client pages, late closes after a restart, a stop that is not proven |
| `vt/` | VideoToolbox paravirtual frontend and wire format from third-party UniXNU-droidvm commit 706338e; bounded native avc1 endpoint, descriptor/WC layout contract, IOSurfaceRoot lookup/copy and asynchronous guest completion |
| `tests/vt_host.cpp` | protocol6 wire atom round-trip; V5a parsing/layout/cancel contracts in `tests/vt_contract_host.cpp` |
| `tests/vt_surface_host.cpp` | production lookup-lease policy against the decoded reference-pair contract; repeated IDs, bounded ownership and failed disposal |

Build: `tooling/k27/build-native-piano-video.sh` (the secure-call lock's tests, the shared firmware loader's tests, the copies'
check, the host protocol/lifetime/layout tests, the pin, the objects with the loader's `package/common` files, the import check). PianoVideo is in
`configs/k27-native-kexts.txt` after PianoA830 (its lock words) and NativeUfs (the loader's ESP source). Both the driver and VT endpoint are enabled by default. `piano-video=0` disables the driver, and `piano-video-vt=0` disables VT attachment. The firmware (`vpu35_4v.mbn`, the owner's copy, never committed) is pinned as `PianoVideo/vpu35_4v.mbn`
(docs/kc-space.md §6): the build stages it into the ignored `out/firmware/PianoVideo/`, `build-ram-images.py` puts it into a RAM
image's addon and `build-esp.py` onto the ESP; the first native session loads it. Sources and
licences: `UPSTREAM`, `LICENSE` (BSD-2-Clause-Patent; the MIT notice for Sm8750Scm).

`tests/vt_serializer_host.mm` checks the CoreMedia descriptors on the host.
Native HEVC admission is limited to1080p/Level4 while the4K cold-reopen stall is investigated. Wider streams are declined
before a hardware reservation; the full parser and768MiB/N10 layout remain for analysis. Native failure quarantine stays active.

Native StartSession prepares the validated format, core and HFI input port before replying to VT. The first real IDR then
supplies input for the existing PSC/output setup; preparation never submits a fixture or starts output. An idle prepared
session is pumped without a picture deadline and closes through input STOP then CLOSE even if no AU arrives. This startup
ordering is host-checked; its effect on QuickTime's opening transition still needs tablet verification.

The installed VT path and hardware regression checks cover AVC playback and decode lifecycle.
`tests/stream_host.cpp` exercises the real HFI parser, ownership ledger, guest deadlines and failure transitions with a
scripted peer. Host results establish contracts; only tablet results can qualify continuous decode or performance.
