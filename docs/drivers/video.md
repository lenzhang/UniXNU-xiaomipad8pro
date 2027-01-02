# Video: the Iris video core natively (PianoVideo) and VideoToolbox through the VM-era paravirtual decoder

## Daily status (2026-11-27)

- **QuickTime on the v13.1y12q daily line.** AVC High and HEVC Main10 decode in hardware on Iris. Installed v13.1x verified
  about 100 s of playback per codec on November 21, with zero transient or dark frames in the webcam check.
  [Support status](../STATUS.md) · [Hardware backlog, B10](../BACKLOG-hardware.md#2-backlog-b1b15)
- **Safari on installed v13.1y12o, November 26.** H.264 at 1080p used Iris with zero dropped frames. HEVC at 4K
  played in software, with 600 decoded and zero dropped frames in the November 25 v13.1y12j run. Safari VP9 and AV1
  remain unsupported.
  [Support status](../STATUS.md) · [November 26 browser follow-up](../results-2026-11-26.md#v131y12o-installed)
- **Chrome on installed v13.1y12q, November 27.** H.264 and HEVC played at 1080p and 4K, and VP9 and AV1 at 1080p, with
  0–1 dropped frames. HEVC went through VideoToolbox.
  [November 27 Chrome results](../results-2026-11-27.md#chrome)
- **RAM only, `ram16g-hevc1`, November 26.** The **684 MiB** mixed HEVC arena (274 MiB from region 0 and 410 MiB from XNU)
  passed its reservation self-test. **24/24** decoded 4K Main10 frames matched the golden P010 hashes, 12 on first open and
  12 on resident reopen, with no video faults.
  [November 26 RAM results](../results-2026-11-26.md#efi-memory-battery-and-video) · [4K admission and qualification on both units](video-4k-qualification.md)

See the [pending AVC cancellation analysis for `ram16g-hevc1`](video-hevc-cancel.md).
The hardware encoder for H.264 and HEVC is on by default since 2026-12-27; no boot argument is needed
([arguments](#6-boot-args), [how an app asks for it](#21-how-a-mac-app-asks-for-an-encoder-w-651)).
[E1 integration and qualification, the earlier proof](video-encode-e1.md) · [Hardware backlog, B10](../BACKLOG-hardware.md#2-backlog-b1b15)

The [bounded VT encoder](#19-bounded-vt-avc-encoder) has host-side
coverage for AVC framing, IOSurface copy, ownership, and teardown.

## Wide decoder admission and timing

The start descriptor supplies AVC or HEVC parameter sets. Ordinary MP4 files can carry their only picture clock in the sample table. With the validated wide reservation, start uses the declared level, coded frame size and DPB to qualify the stream. For AVC and HEVC through level 5.1, the driver estimates unknown work at 30 pictures/s, capped at the level maximum. A known coded rate must meet both the workload limit and the 60 fps budget. Contradictory explicit clocks fail the timing check.

Wide HEVC levels 5.2, 6.0 and 6.1 are enabled by default. Set `piano-video-hevc-l61=0` or write `0` as root to `machdep.piano_video_hevc_l61` to cap new sessions at 5.1. Inventory and `dcap` advertise the configured limit when the wide reservation and client policy allow it. The session keeps its admission policy through `dcan` and native prepare/submit. The higher levels use the 5.1 picture size and DPB limits (six pictures at UHD), 3840×2160 active and 3840×2176 coded, Main/Main10 8/10-bit and the existing AU cap. The start log reports the 60 fps luma reference workload. The driver sends the parsed level to firmware.

| Reference behavior | PianoVideo implementation | Comparison |
| --- | --- | --- |
| Linux piano `51d28211803b`, `drivers/media/platform/qcom/venus/vdec.c:475–490,1631–1632` accepts the client's frame interval and defaults to 1/30 s. | `vt/PianoVideoCodec.h:93–102,121–159` uses the coded clock when available and caps the initial estimate otherwise. | Same default rate. The VT start descriptor has no equivalent client interval. |
| Linux Iris on SM8750 (`iris_platform_vpu3x.c`, `iris_platform_sm8550.h`, `iris_vb2.c`) checks dimensions (96–8192 per axis), instance macroblocks/frame (8192×4352 / 256) and aggregate macroblocks/frame. | `PianoVideoCodec.h` enforces the validated reservation, coded and active dimensions, HEVC luma and DPB limits. Levels 5.2–6.1 use the 5.1 limit of 8,912,896 luma samples/picture. | PianoVideo qualifies a single 4K HEVC session within the reserved layout. |
| `iris_vdec.c:456–472` measures input submissions. `iris_vpu_common.c:467–505` sizes the decoder clock vote from macroblocks, compressed input size and firmware overhead. The platform's aggregate macroblocks/s check is called by the encoder (`iris_venc.c`). | `PianoVideoCadence.h` measures media time. `PianoVideo.cpp` uses the coded workload and bitstream demand for clock selection. | Native capacity and frame credits bound work in flight. |
| Iris sends the session `HFI_PROP_LEVEL` and records the firmware's reported level (`iris_hfi_gen2_command.c`, `iris_hfi_gen2_response.c`). The Gen2 decoder has a host-defined V4L2 level control menu (`iris_hfi_gen2.c`, `iris_ctrls.c`), and stream admission has no parsed HEVC level check. | PianoVideo checks the parsed level for admission and sends its mapped enum in `HFI_PROP_LEVEL` (`VideoSession.h`). | Linux host admission supplies evidence about driver policy. Firmware acceptance and sustained playback of this asset still require a tablet run. |
| AOSP Android 15 maps the client frame-rate and operating-rate settings into Codec2 parameters. [CCodecConfig.cpp:394–403,612–614](https://android.googlesource.com/platform/frameworks/av/+/refs/tags/android-15.0.0_r1/media/codec2/sfplugin/CCodecConfig.cpp#394) | `vt/PianoVideoVTContract.h:341–353` reads a validated sample DTS, PTS or output PTS. | VT supplies per-sample clocks after start. The coded parameter sets can omit timing. |

The running decoder measures 16 intervals at a time using DTS, PTS or output PTS. It reorders presentation timestamps within the DPB depth. The rate diagnostic counts the active picture and decoded pictures per sample. The clock vote includes the coded AVC or original HEVC workload. Two hot windows can produce a diagnostic at most once per 30 seconds. A discontinuity, epoch change or loss of timing restores the admitted vote until a new window completes. Feeding credits faster than playback does not retire the lease.

Every authorized client receives the same AVC, HEVC, VP9 and AV1 candidates, with the wide envelope on or off. The WebKit GPU process always reads the wide HEVC level, because WebKit applies the advertised level to software playback too. With `piano-video-wide-decode=0` a start above 1080p Level 4 still declines with `kVTVideoDecoderNotAvailableNowErr` (-12913). The PV service publishes `NativeSandboxGrantProcess = "com.apple.WebKit,Google Chrome He"`. Kernel patch 0090 compares each comma-separated member exactly with the caller's 16-character `proc_selfname`; unlisted process names receive no grant. The WebKit family name still admits only the platform-signed GPU helper holding the WebKit GPU sandbox entitlement. Chrome's GPU and Aperitif GPU helpers use their existing signing identifier, team and executable checks for attribution.

A live WebKit HEVC or VP9 sample outside the envelope can still return `kVTInvalidSessionErr` (-12903). WebCore 27.3 requests a flush. The withdrawn decoder reports false for `dcan`, drains earlier callbacks and ACKs and closes. The next creation checks the current offer and slots immediately. WebKit HEVC and VP9 can get `kVTVideoDecoderNotAvailableNowErr` (-12913) when a lease is busy or native preparation lacks capacity. The eight-second synchronous frame deadline is independent of creation. The legacy `declined-rate-measured` counter stays zero.

`machdep.piano_video_vt_state` reports `admitted`, `declined` and `frames-out` by opening task (`webkit-gpu`, `chrome-gpu`, `vt-xpc`, `other`). A successful start increments admitted, a refused create/start or first midstream withdrawal increments declined, and an acknowledged image increments frames-out. Inventory probes, paced frames awaiting admission and empty completions leave these counters alone. Chromium-based apps other than Google Chrome count as `other`. After a `rejected-format`, `last-rejected` names the newest one: codec, size, the contract's decision and the pid. Chromium 108 (Electron 22) rejects one at every start: its probe asks for a 32x18 H.264 decoder, below the core's smallest picture, and takes the software one (`W-533`). After a session that ended in an error, `last-failed` names its stream: codec, coded size, bits, profile, level, DPB size, the pictures it gave, the first sample (NAL type of its picture, bytes submitted) and the samples taken (`W-641`). For an HEVC one that the parser refused, `last-rejected-hevc` adds the profile, the chroma format and the bits it declares: `profile 4 chroma 2 bits 10` is a camera's 4:2:2, which the core cannot decode (Main and Main 10 only, in the vendor's driver as in Linux), so VideoToolbox decodes it on the CPU (`W-632`). That decoder gives `x422`; DaVinci Resolve asks for the packed `p422`, and the step between the two comes from our GPU bundle (DirectMetal, `DirectPixelTransfer.cpp`), because VideoToolbox has it only for the scaler block of Apple's chips.

Read `machdep.piano_video_vt_state` for per-codec `admitted-wide`, `admitted-level-high` (HEVC levels 5.2–6.1), `admit-unknown`, `declined-rate-measured` and the latest completed window in `measured-millifps`. Read `machdep.piano_video_vt_timing` for min/average/max microseconds over the last 256 successfully acknowledged copy-mode pictures. `lookup-us`, `map-copy-unmap-us`, `close-us` and `demt-ack-wait-us` correspond to the per-frame debug lines. The ACK interval ends when the guest reply enters the host.

`machdep.piano_video_timing` has the same steps per live session as counts in time classes, and the decoder's own time. Every user can read it, so a problem report has it; until v1.3.12 only root could, and no report had it (`W-637`).

## Frame feeding votes

While pictures reach the core at 450,000 macroblocks/s or more, all sessions together, PianoVideo asks PianoThermal for a CPU
clock floor of at most 2016 MHz and PianoA830 for the 4K120 DDR floor (`VideoBurst.h`). 1080p60, 1440p60, 4K24 and up, and a
scrubbing burst of three pictures at that pace qualify. 720p, 1080p24 and 1080p30 stay on the baseline votes. The votes end
100 ms after the last qualifying picture, and at once on drain, close, sleep, a core fault or a thermal cap. They are
host-tested only: their effect on dropped frames, power and temperature is not measured on a tablet.

## AV1 `av1C` admission

An `av01` start (`dsta`) carries an AV1CodecConfigurationRecord in its `ImageDescription`: four header bytes, then `configOBUs`, the sequence header OBU among them (`vt/PianoVideoAV1.h`). The header must say marker/version 1, Main (profile 0), `seq_level_idx_0` at most 6.1, main tier and 8-bit 4:2:0 - what the lane decodes; byte 3's reserved bits and a reserved `chroma_sample_position` are ignored, as AV1-ISOBMFF 2.3.3 says a reader does. The tail is walked by OBU headers: every sequence header is read in the specification's order (AV1 5.5.1–5.5.4) for its `seq_profile`, `seq_level_idx[0]`, bit depth and `mono_chrome`, which must equal the record's, while the timing info, the decoder model (47 bits; AV1 has no `poc_threshold`) and the operating points beyond the first are read and skipped. Temporal delimiters, metadata, padding and sized reserved OBUs may stand beside the header or alone, a header may repeat when it agrees, and an OBU without its size field may end the tail. Refused: a record past 4100 bytes, the forbidden bit, a cut or overflowing `leb128`, an `obu_size` past the tail, a header that ends early or whose padding is dirty, frame or tile OBUs in the tail, the unsized reserved type (a trailing `0x00`), and the sRGB identity colour description (4:4:4 RGB). The same walk reads a `dfrm` `fdsc`'s `SampleDescriptionExtensionAtoms`: the `av1C` entry (by name, or by position when the key is an index) parses into a candidate, so a `colr`, `pasp` or `clli` entry after it no longer zeroes the incoming config. A refused `dsta` logs one line, `PianoVideoVT AV1: av1C refused size %ux%u bytes %u shown %u reason %s hex %s` - the parser's branch name and the record's first 64 bytes, codec parameters only - never per frame and never for a `dcan`. Until 2026-12-15 the sequence header was read with `seq_force_screen_content_tools` as two bits and its decoder model followed by 89 or 2,817 bits that AV1 does not define, so Chrome's YouTube AV1 (20- and 21-byte records, the screen-content tools disabled) was refused as `av1C-configuration` and fell back to software; `tests/av1_host.cpp` now writes those records bit by bit. Tablet playback of an admitted Chrome AV1 stream is still open.

AV1 Main 10-bit 4:2:0 (`high_bitdepth = 1`, `twelve_bit = 0`, `monochrome = 0`, `chroma_subsampling_x = chroma_subsampling_y = 1`) is admitted into the existing P010 (`x420`) lane (`vt/PianoVideoAV1.h`, `vt/PianoVideoVTContract.h`, `VideoGeometry.h`, `VideoSession.h`); twelve-bit, monochrome and non-4:2:0 records remain refused as `bitdepth-or-chroma`, and a sequence header whose `high_bitdepth` disagrees with the record stays refused as `seq-bitdepth`. At depth 10, `av1::Config::pixelFormat()` returns `x420`, `Av1Geometry::configure` reuses the P010 linear output and TP10-UBWC DPB sizing, `vtcontract::layout()` accepts `av01` at depth 10, and the linear RAW port receives `LINEAR_STRIDE_SCANLINE`. The internal DPB uses QC10C/TP10 at 10 bits and QC08C at 8 bits. Tablet playback of 10-bit AV1 remains to be verified on hardware.

## Decoder work mode and HFI session properties (video7)

The decoder follows Linux's automatic work-mode selection. The initial HFI write uses the coded input size and the first SETTINGS_CHANGE uses the firmware-reported coded size. Stage 1 requires fewer than 3,600 rounded-up 16×16 macroblocks and both dimensions below 1,280 pixels. Thus 640×480 selects 1, while 1280×720, 1280×480, 480×1280 and 960×960 select 2. The RAW stride and cropped display size do not determine the stage. Linux sets the input format in `iris_vdec.c:241–247` and adopts the PSC size in `iris_hfi_gen2_response.c:539–545`.

Video8 accepts the success flag on a correlated STAGE reply. The U32 contains firmware status. SESSION_ERROR or SYSTEM_ERROR on that property takes precedence over success and triggers one STAGE_1 retry on the open session. A second refusal ends the session with confirmed STOP/CLOSE. Unrelated faults and timeouts follow the normal fault path. Stage 2 and its fallback request confirmation before START or RESUME. Ordinary stage 1 uses flags 0.

`machdep.piano_video_quiet` is root-writable and takes effect immediately. Its default 0 preserves the per-frame traces. At 1 the driver skips the two diagnostic AU hashes and successful submit, completion, surface, admission and transport traces. Errors, session lifecycle, binary packet history, counters, copy timing and Demt ACK timing remain available. Collect native submit/EBD/FBD timestamps at quiet 0.

### Linux comparison

Linux lines refer to `drivers/media/platform/qcom/iris/` in the piano tree at `51d28211803b`. PianoVideo lines refer to `package/PianoVideo/`. Port 0 is session-wide, port 1 is BITSTREAM and port 2 is RAW. OPEN below includes input configuration before START. PSC includes first input pause, output configuration, the port-2 replay and START. Linux dispatches the open properties at `iris_vdec.c:373` and `iris_ctrls.c:1717–1728`, and the capture configuration at `iris_vdec.c:405`. The per-codec lists are in `iris_hfi_gen2.c:1952–1999,2009–2014`. Status compares the production decoder wire behavior on the indicated path.

| HFI property (hex), path | Linux file and line | PianoVideo file and line | Same / different / missing |
|---|---|---|---|
| **STAGE 0300010a**, OPEN + PSC, port 0 | `iris_ctrls.c:562–582`, `iris_utils.c:12–23`, `iris_utils.h:33–34`, `iris_platform_common.h:47–48`, PSC `iris_common.c:114–123` | `VideoSession.h:29–34,403–434,587–596,1056,1081,1137` | **Same** automatic size rule, position, U32 and port. **Different** response request for stage 2 and its confirmed fallback. Linux sends flags 0. |
| PIPE 0300010b, OPEN + PSC, port 0 | `iris_ctrls.c:482–488,585–598`, `iris_platform_vpu3x.c:222`, `iris_common.c:121` | `VideoSession.h:1081,1137` | Same, 4 on both writes. |
| CODEC 03000100, OPEN, port 0 | `iris_hfi_gen2_command.c:762–795`, `iris_hfi_gen2_defines.h:202–207` | `VideoSession.h:1066` | Same enum, AVC 1, HEVC 3, VP9 5, AV1 7. |
| DEC_DEFAULT_HEADER 03000168, OPEN, port 1 | `iris_hfi_gen2_command.c:800–812,851–853` | `VideoSession.h:1066` | Same, 0. |
| DECODE_ORDER_OUTPUT 0300015b, OPEN + AV1 input replay | `iris_hfi_gen2_command.c:667–682` | `VideoSession.h:1067,719` | Different policy. Linux writes the client-set display delay control. VT streaming always requests decode order (1). |
| BITSTREAM_RESOLUTION 03000103, OPEN 1 → PSC 2 | `iris_hfi_gen2_command.c:184–222,987–991` | `PianoVideo.cpp:1463–1464,1502`, `VideoSession.h:1074,1147` | Same packed width/height and U32 replay. Different initial alignment for VP9/AV1 (PianoVideo reserves 32, Linux uses 16). |
| CROP_OFFSETS 03000105, OPEN 1 → PSC 2 | `iris_hfi_gen2_command.c:226–282,992–997` | `VideoSession.h:1072,1145`, `PianoVideo.cpp:1503–1504` | Same two packed words and port-2 replay. The initial offsets reflect each driver's coded padding. |
| LUMA_CHROMA_BIT_DEPTH 0300010f, OPEN 1 → PSC 2 | `iris_hfi_gen2_command.c:285–299,1003–1007` | `PianoVideo.cpp:1499`, `VideoSession.h:1074,1147` | Different seed. Linux starts at 8. PianoVideo uses the admitted 8/10-bit format. Same returned-depth replay. |
| CODED_FRAMES 03000120, AVC OPEN 1 → PSC 2 | `iris_hfi_gen2_command.c:302–318,998–1002` | `VideoSession.h:44,171–174,1074,1147` | Same progressive AVC flag, replayed on RAW. |
| BUFFER_FW_MIN_OUTPUT_COUNT 03000124, OPEN 1 → PSC 2 | `iris_vpu_buffer.c:2373–2392`, `iris_hfi_gen2_command.c:321–334,1008–1012` | `VideoSession.h:44,1074,1147`, `PianoVideo.cpp:1500` | Different VP9 seed (4, Linux 9). Both use 4 for AVC/HEVC and 11 for AV1, then replay the firmware count. |
| PIC_ORDER_CNT_TYPE 03000128, AVC OPEN 1 → PSC 2 | `iris_hfi_gen2_command.c:337–352,1013–1017` | `PianoVideo.cpp:1492,1496`, `VideoSession.h:1074,1147` | Different seed, AVC SPS POC versus Linux's initial 0. Same RAW replay. |
| PROFILE 03000107 and LEVEL 03000108, OPEN ports 1/2 → PSC 2 | `iris_hfi_gen2_command.c:398–459,1023–1032`, `iris_hfi_gen2.c:929–964,991–1063` | `VideoSession.h` (`kPscIds`, `prepareInput` and the RAW replay in `transaction`) | Same input enum encoding, RAW capability writes and U32 replay. PianoVideo selects the admitted codec's parsed profile and level. |
| TIER 03000109, HEVC/AV1 OPEN 1 → PSC 2 | `iris_hfi_gen2_command.c:602–617,1033–1037`, `iris_hfi_gen2.c:1066–1084` | `VideoSession.h:35,175,1074,1080,1147` | Same input enum and RAW U32 replay. Missing the separate Linux capability-loop writes for HEVC RAW tier and AV1 input U32 tier. |
| SIGNAL_COLOR_INFO 03000155, AVC/HEVC/AV1 OPEN 1 → PSC 2 | `iris_hfi_gen2_command.c:355–395,1018–1022` | `PianoVideo.cpp:1505`, `VideoSession.h:1074,1147` | Same packed color word on input and U32 replay, derived from VT format metadata or Linux V4L2 color fields. |
| DEC_START_FROM_RAP_FRAME 03000169, OPEN, port 1 | `iris_hfi_gen2.c:1174–1181` | `VideoSession.h:1080` | Same, 1. |
| BUFFER_HOST_MAX_COUNT 03000123, OPEN, port 1 | `iris_hfi_gen2.c:1124–1131`, `iris_platform_common.h:22` | `VideoSession.h:1080` | Same, 64. |
| COMV_BUFFER_COUNT 03000193, OPEN + PSC, port 1 | `iris_hfi_gen2_command.c:1293–1305,1335–1338` | `VideoSession.h:1037,1081,1137` | Different placement. Linux sends before a COMV queue. PianoVideo sends before each scratch allocation set, including VP9 without COMV, with 4 then the PSC count. |
| OPB_ENABLE 03000184, PSC, port 2 | `iris_hfi_gen2_command.c:462–473`, `iris_utils.c:36–41` | `VideoSession.h:1116` | Same, 1 for split output. |
| COLOR_FORMAT 03000101, PSC, port 2 | `iris_hfi_gen2_command.c:476–508`, `iris_hfi_gen2_defines.h:191–195` | `VideoSession.h:1116` | Same linear output enums, NV12 1 and P010 3. |
| LINEAR_STRIDE_SCANLINE 03000104, PSC, port 2 | `iris_hfi_gen2_command.c:512–543` | `VideoSession.h:1117` | Same two packed pixel-stride/scanline words. The 32-aligned Y scanlines give the same UV half-height. |
| UBWC_STRIDE_SCANLINE 03000190, PSC, port 2 | `iris_hfi_gen2_command.c:546–599` | `VideoSession.h:1119–1132` | Different. Linux selects by capture pixel format and skips linear output. PianoVideo sends the four-word reference-surface layout for AV1. |
| AV1_FILM_GRAIN_PRESENT 03000180 and AV1_SUPER_BLOCK_ENABLED 03000181, OPEN/AV1 PSC | `iris_hfi_gen2_command.c:634–665,1038–1047`, `iris_hfi_gen2.c:1987–1999` | `VideoSession.h:38–39,447–456,729,1078,1142–1150` | Different. Linux implements both setters but lists only film grain in the Gen2 change subscription and RAW replay. PianoVideo writes both on input at open and volatile replay, and omits both from the change subscription and RAW replay. |
| AV1_DRAP_CONFIG 03000189 and AV1_OP_POINT 03000182, OPEN, port 1 | `iris_hfi_gen2.c:1087–1094,1114–1121`, `iris_ctrls.c:1721–1728` | `VideoSession.h:1066–1082` | Missing both Linux capability writes (defaults 0). |
| NO_OUTPUT 0300016a / PICTURE_TYPE 03000162 / CABAC_SESSION 03000121 / WORST_COMPRESSION_RATIO 03000174 / WORST_COMPLEXITY_FACTOR 03000175, property subscriptions | `iris_hfi_gen2.c:2022–2043`, `iris_hfi_gen2_command.c:1083–1119` | `VideoSession.h:442–456,1082,1150` | Same input NO_OUTPUT, RAW PICTURE_TYPE, AVC CABAC and AV1 WORST pair. Different HEVC subscription adds CABAC on PianoVideo. |
| FRAME_RATE 0300010c, max bitrate and operating rate/priority/low latency, OPEN + PSC | `iris_hfi_gen2.c:1952–1999,2009–2020`, `iris_hfi_gen2_command.c:620–632` | `VideoSession.h:1066–1082,1116–1150` | Same decoder behavior. Neither sends these pacing properties. FRAME_RATE belongs to the encoder list. |

The stage-2 cadence hypothesis gives 32,400 macroblocks × 60 cycles / 240 MHz = 8.1 ms of VPP time per 4K frame. The host peer models the parser returning the input in 1 ms and the VPP serving a frame every 8 ms. The stage-1 peer returns input and output together at 17 ms. With the same two slots and 2 ms handoff, steady model intervals are 8 and 19 ms respectively. Device 2 must establish the actual EBD, FBD and throughput.

If stage 2 still returns inputs late, compare quiet 0/1 first. Removing the analysis's estimated console cost would shorten a 20 ms cycle to 12–13 ms (77–83 fps). A later ICC experiment could test whether an 826 MB/s 4K vote cuts write-phase turnaround to 9–10 ms, or about 12 ms end to end (83 fps). A native two-in-flight experiment with fused EBD at 17 ms and a 2 ms handoff still gives about 19 ms (53 fps). Even eliminating the entire 2 ms handoff gives 18 ms (56 fps), and the video6 window A/B measured 51.45 vs 52.04 fps.

## Historical bring-up notes

The design, boot arguments, test plans and measurements below describe the builds under test at the time.

Status, 2026-11-18: V2 power/PAS and V3 INIT/version/lifecycle are tablet-confirmed. V4 (`vid-v4a`) decoded
our real 320×240 AVC AU and matched the exact active NV12 golden hash, with safe DMA teardown.
V5c is tablet-confirmed: real caller input traverses VT and Iris into an IOSurface-backed callback with the original golden
hash and safe teardown. V6p completed one 60-frame Main AVC stream with matching pixels and balanced surface references.
Stock QuickTime displays the first hardware frame, but V7d drops the following 59 frames: the bridge drains during preroll
and subsequently exhausts its admission credits. V7e keeps the eight-credit limit, defers successful replies beyond four
published frames without blocking the receive path, and makes finish a completion barrier for this decode-order endpoint.
Rejected requests use Apple's error completion once. V7e2 and V8a subsequently qualified stock QuickTime playback of the
owned320×240 Main and1920×1080 High AVC fixtures:60 native/client frames,0 dropped and optically confirmed motion.
V9 implements bounded HEVC Main/Main10/P010 for qualification; no HEVC tablet result is claimed.
V9c contains failed native sessions for the rest of a boot: a firmware/session or STOP/CLOSE error retains
the existing DMA, firmware and power dependencies and blocks another core bootstrap. DMA release alone
does not establish hardware health. Owning-task PID/name and lifecycle reason logs support qualification;
this containment does not establish the electrical cause of a reset or safe repeated cold initialization.
The early firmware tests do not establish macOS app playback. Backlog item B10.

### 1. Purpose and gate

The native Iris bridge is an opt-in qualification endpoint; stock QuickTime continuous playback is confirmed for the two
owned AVC fixtures. Throughput for other streams needs measurement. The SoC's video core decodes H.264, HEVC and VP9 (§4.5), and encodes H.264
and HEVC. Gate: battery life (owner priority) and daily use (QuickTime, Safari, wallpapers, thumbnails);
not a login gate. Ubuntu uses it: H.264/HEVC/VP9 decode and H.264/H.265 encode verified at 1080p and 4K, AV1 in software
(`xiaomipad-8pro-mainline/docs/STATUS.md`, `README.en.md`; the core lists AV1, but a third-party piano report has AV1 decode failing
at submit: `unixnu-research/hackios-redmi-k90-annibale/docs/analysis/2026-11-05-video-decode.md` §4.1). The macOS side is proven:
in the VM, VideoToolbox decoded H.264 and HEVC (including the 4096x2160 P010 Aerial) on Ubuntu's Iris through a paravirtual decoder
(the VM-era progress notes, local, not published: issue 4, 2026-11-10).

### 2. Hardware facts

Sources: the piano boot DT (`out/inputs/piano-boot.dtb`, "DT"); the Ubuntu piano kernel (`unixnu-research/ubuntu-ref/kernel`, piano/dev
7f8d6bed, GPL: facts only): iris (`drivers/media/platform/qcom/iris`), videocc/gcc (`drivers/clk/qcom/*-sm8750.c`), qcom_scm,
interconnect `sm8750.c`; the firmware pin (`xiaomipad-8pro-mainline/firmware/piano-iris.json`). Every offset is in
`package/PianoVideo/VideoHw.h`.

| Item | Value | Source | State |
|---|---|---|---|
| Core | `aa00000` (0xf0000), `qcom,sm8750-iris`, VPU 3.5, HFI gen2, 4 VPP pipes, ≤ 16 sessions, ≤ 2x 8K macroblocks per frame; decode H.264/HEVC/VP9/AV1 (`iris_fmts_vpu3x_dec`), encode H.264/HEVC | DT, `iris_platform_vpu3x.c` | verified |
| Regions | VCODEC +0 (codec domain; idle words +0x70+4·pipe); CPU_CS +0xa0000 (CTRL_INIT +0x48, CTRL_STATUS +0x4c, QTBL_INFO/ADDR +0x50/54, SFR +0x5c, UC_REGION +0x64/68, H2X int +0x148, IC_SOFTINT +0x150 doorbell, X2RPMH +0x168); WRAPPER +0xb0000 (INTR status/mask +0xc/+0x10, LPI +0x54..0x60, SPARE_0 +0x78, CORE_POWER_STATUS +0x80); WRAPPER_TZ +0xc0000 (CPU status +0x10 WFI); AON +0xe0000 (NOC LPI) | iris register defines, `iris_vpu3x.c` | verified (source) |
| Interrupt | SPI 174 level (INTID 206): A2H message bit 2, watchdog bit 3 | DT, `iris_vpu_common.c` | verified |
| Clocks | GCC video AHB `0x132004` + XO `0x132038` (Linux keeps both on), AXI0 `0x132018` (codec), AXI1 `0x132028` (controller); VIDEO_CC `aaf0000`: PLL0 Taycan ELU (L 0x25 + alpha 0x8000 = 720 MHz), `mvs0_clk_src` +0x8000 (720..1890 MHz from PLL0) and divider +0x809c (/3) = the OPP clock; branches MVS0C +0x804c, MVS0C free-run +0x805c, MVS0 +0x807c, MVS0 free-run +0x808c; AHB/XO/sleep +0x80a4/d4/f8 (kept on by Linux) | DT, videocc, gcc | verified (source) |
| GDSCs | MVS0C +0x8034 (controller, "venus"), MVS0 +0x8068 (codec, "vcodec0", child of MVS0C, hardware-controlled once running) | videocc | verified |
| Rails, OPPs | MMCX + MXC (VIDEO_CC itself sits on both, at low_svs); OPPs 240/338/420/444/533/570/630 MHz, 240 = MXC svs + MMCX low_svs_d1 | DT | verified |
| Bus | `cpu-cfg` (APPSS → VENUS_CFG, Linux 1 MB/s) and `video-mem` (`qnm_video_mvp` → EBI1: BCM **MM1** + SH0/MC0/ACV); Linux's DDR table: 1080p30 294, 1080p60 567, 4K30 826, 4K60 1608 MB/s. The display rides MM0, so nothing keeps MM1 up for video | DT, interconnect, iris | verified (source); MM1 at XNU: needs-boot |
| SMMU | apps SMMU `15000000` (DT `dma-coherent`), streams **0x1940, 0x1947** mask 0 (one Linux domain); the core is `dma-coherent`; device addresses below **0xe0000000** (`dma_mask`) | DT, iris | verified |
| Content protection | after authentication, SCM MP_VIDEO_VAR (`0x42000c08`) with CP `[0, 0x25800000)`, non-pixel `[0x01000000, 0x25800000)` | `iris_firmware.c`, scm | verified (source) |
| Firmware | `qcom/sm8750/vpu35_4v.mbn` (DT `firmware-name`), 2 409 160 bytes, signed ELF32, the stock odm_a `firmware/vpu35_4v.mbn` (OS3.0.303.0); Linux's generic `qcom/vpu/vpu35_p4.mbn` is not piano's (vendor-signed) | DT, pin, K90 note | verified (pin); generic one refused: inferred |
| Carveout | `video@9c300000`, 8 MiB, no-map (the node's memory-region), outside XNU's DRAM window | DT | verified |
| PAS | ID **9**: init_image, mem_setup, segments, auth_and_reset; suspend/resume SET_REMOTE_STATE(0/1, 0) (already in Sm8750Scm); unload PAS shutdown 9 | `iris_firmware.c` | verified (source) |
| Thermal | zone `video` = TSENS2 (`c22a000`) sensor 15: hot 120 °C, critical 125 °C (PianoThermal reads it) | DT | verified |
| State at XNU | expected cold (nothing before XNU runs video); SMMU entries for 0x1940/0x1947, free groups and banks, IDR0.CTTW | level 1 | **needs-boot** |

### 3. Ubuntu as the specification

- **Core init** (`iris_core.c:iris_core_init`): queues, power, firmware, boot, HFI. *Queues* (`iris_hfi_queues_init`): a 456-byte
  table (288-byte header, three 56-byte queue headers: command, message, debug), three 1 MiB queues of variable-size packets (indices
  in 32-bit words, first word = size), a 4 KiB SFR whose first word is its size; write-combined, device-addressed. *Power*
  (`iris_vpu_power_on`): bandwidth votes, controller (MVS0C GDSC, AXI1, MVS0C free-run, MVS0C), codec (MVS0 GDSC, AXI0, MVS0
  free-run, MVS0), the OPP rate, WRAPPER +0x88 = 0, A2H/watchdog unmasked. *Firmware* (`iris_fw_load`): the MDT into the carveout,
  PAS 9, MP_VIDEO_VAR. *Boot* (`iris_vpu_boot_firmware`): UC_REGION address and size (1 MiB aligned), QTBL address + enable, SFR,
  SPARE_0 = 1 (VPU 3.5), CTRL_INIT = 1, SCIACMDARG3 = 1, poll CTRL_STATUS (≤ 1000 x 50–100 µs; error 0x4 = bad UC region),
  H2X interrupt on, X2RPMH = 0; then the codec GDSC in hardware mode.
- **HFI gen2** (`iris_hfi_gen2_packet.h`, `_defines.h`): a 32-byte header {size, session, header id, 4 reserved, packet count} and
  32-byte packets {size, type, flags, payload info, port, packet id, 2 reserved} + payload. Host flags: interrupt 1, response 2,
  non-discardable 4, get-property 8; firmware flags: success 1, information 2, session error 4, system error 8. Ports: none 0,
  bitstream 1, raw 2. Commands 0x0100000x (INIT 1, OPEN 3, CLOSE 4, START 5, STOP 6, DRAIN 7, RESUME 8, BUFFER 9, SUBSCRIBE_MODE b,
  SETTINGS_CHANGE c, PAUSE 0x11), properties 0x03000xxx, session errors 0x0400000x, watchdog 0x05000001, information (DRAIN_LAST,
  PSC_LAST) 0x0600000x. A buffer is 64 bytes {type, index, IOVA (4 KiB aligned), offset, size, data offset, data size, timestamp ns,
  flags}. A command is written to the command queue, then IC_SOFTINT rings the core; answers raise SPI 174.
- **Handshake** (`iris_hfi_gen2_command.c`): INIT (payload `HFI_VIDEO_ARCH_LX`, plus the UBWC properties of `ubwc_config.c`'s
  SM8750 entry: 8 channels, HBB 16, swizzle levels 2 and 3, bank spreading), then IMAGE_VERSION as a get-property (the answer is
  the firmware's version string), then inter-frame power collapse; the reply within 1 s.
- **A decode session** (`iris_vdec.c`, `iris_hfi_gen2_command.c`): OPEN (session id) → CODEC → default header → the input
  properties (decode-order output, resolution, crop, bit depth, coded frames, minimum output count, POC type, profile, level,
  colour; per-codec lists in `iris_hfi_gen2.c`) → PERSIST, then BIN/COMV/NON_COMV/LINE/PARTIAL internal buffers (sizes:
  `iris_vpu_buffer.c:iris_vpu33_buf_size`, per codec and resolution) → SUBSCRIBE_MODE + START(bitstream) → bitstream buffers →
  the firmware's SETTINGS_CHANGE (the port-settings change = V4L2 SOURCE_CHANGE) → the output properties (OPB, NV12/P010, linear
  stride/scanline, width aligned to 128 and height to 32) → DPB buffers → START(raw) → raw buffers; buffer-done packets return each
  (LAST/PSC_LAST flags); DRAIN for the end of stream; STOP, CLOSE.
- **Power** (`iris_hfi_common.c`): runtime suspend 1.5 s after the last use: PC prep, wait PC_READY + WFI, SET_REMOTE_STATE(0),
  power off (codec: NoC LPI handshake retried up to 1000 times, bridge reset; controller: X2RPMH masked, CPU NoC / video-ctl NoC /
  debug-bridge LPI, clocks, GDSC, resets). Resume: power on, SET_REMOTE_STATE(1), boot again: **no re-authentication**.
- **Fixes Ubuntu carries** (`ubuntu-history/kernel.md` §1.10), behaviours PianoVideo needs from the start: v0.3.0 unmatched
  timestamp metadata discarded, no interrupt work after removal or during power-off; v0.6.0 decode-order output and larger capture
  pools on gen2 (K:1c507b3d51b9, K:e6537c292a51); v0.10.0 a drain finishes when the last buffer has no payload (K:4d00f8297193),
  encoder key-frame requests (K:1cb49011cf28).
- **Acceptance** (`device/media/iris-check.py`): one bounded H.264 decode, every frame's MD5 against a host `framemd5`: the original single-frame
  criterion.

### 4. UniXNU template to build on, and the design

| Piece | Base (licence) | Use |
|---|---|---|
| VideoToolbox side | the VM-era VideoToolbox paravirtual files, source UniXNU-droidvm `706338e`: `package/DroidVMVTParavirt.cpp` (the service), `DroidVMVTHost.cpp` (the host), `DroidVMVTWire.h` (the wire format) + its patch series 0001–0017 (BSD-2-Clause-Patent) | vendored as `package/PianoVideo/vt/`; native transport provenance is in UPSTREAM |
| Its transport | its virtio-media transport file | **replaced** by PianoVideo's Iris backend, the same 14 functions |
| PAS, MDT, firmware file | PianoPower `Sm8750Scm.c` (MIT, copied; MP_VIDEO_VAR and PAS shutdown through its generic call), `QcomMdt.c`, `FatVolume.c` (copied); the shared run-time firmware loader (`package/common`, [kc-space.md](../kc-space.md) §6: a pin in the kext, the file from a RAM image's addon or the ESP) | `VideoFirmware.h` |
| Rails, bandwidth | PianoA830 `Sm8750Rpmh` (MIT): its cmd-db layout, corner rule and TCS protocol re-expressed in `VideoRpmh.h` under its DRV-2 owner word: `mxc.lvl`, `mmcx.lvl`, MM1 | shared multimedia votes |
| SMMU | PianoUsbHost `SmmuIdentity.h` (plan/apply, bank search, TLB maintenance) and PianoDpu `DpuSmmu.h` (the 32-bit-input table, SEP 7, faults), re-expressed in `VideoSmmu.h` | native SMMU plan and routes |
| IRQ, power | `package/common/PianoIrq.h`, `package/include/PianoPowerContract.h` | native HFI wake and power coordination |

The ADSP is not involved (the core runs its own firmware); PianoPower's DSP contract does not apply.

**4.1 The VideoToolbox verdict: reuse it, unchanged above the transport.** The VM's frontend is Apple's own: VideoToolbox's
ParavirtualizedVideoDecoder/Encoder and `VideoToolboxParavirtualizationSupport.framework` in userspace, which open the kernel service
`AppleVideoToolboxParavirtualizationDriver`. The service file *is* that service: the user client the framework expects
(selector 0: send buffer + IODataQueue; 1/2: register/deregister a session UUID; 3: send a message with ≤ 5 IOSurface IDs; 4:
drained; notification port 0). The host file is the "Mac host" half: it answers VideoToolbox's `vtpv` messages (decs/encs,
+dec, dsta/dsts, dfrm, dfin, dinv, Dbuf/Demt; big-endian atoms, the wire header) and runs each session as a client of a
**stateful V4L2 codec**. Nothing in either file is virtio-specific: the device side is 14 `extern "C"` functions
(`droidvm_media_start/devices/caps/card/is_up/open/close/ioctl/ioctl_sg/mmap/munmap/set_sink/set_fast`). So **no new user client and
no new userspace**: the native kernel provides those functions with V4L2 stateful-codec semantics over Iris, which is what Linux's
iris driver gave the VM through crosvm's proxy, and the VM's 16 patches (0001–0017) come along (HEVC rated 1000, `dsts`, SEI skipping, HEIC tiles
refused, the 4K P010 direct pool, frame thinning, session lifecycle). The subset the host file uses: ENUM_FMT, ENUM_FRAMESIZES,
G_FMT/S_FMT (MPLANE), REQBUFS/QUERYBUF/QBUF (USERPTR only; QBUF carries the physical page list), STREAMON/OFF, G_CTRL
MIN_BUFFERS_FOR_CAPTURE, S_CTRL display delay, SUBSCRIBE_EVENT (EOS, SOURCE_CHANGE), DECODER_CMD START/STOP (ENCODER_CMD later);
events DQBUF/EVENT/ERROR through the sink in virtio-media's layout; card "Iris Decoder"/"Iris Encoder" (0013 matches the role);
payloads in the 64-bit Linux layouts it already builds. Natively the page lists become SMMU entries (no crosvm copy), and VTHost
copies each decoded frame into the player's IOSurface as in the VM, or decodes in place (its direct mode).
Rejected: an AppleAVD-compatible service (AVD's userspace drives Apple's own hardware), a private VideoToolbox decoder plug-in (its
method tables would need Apple binary reverse engineering), MediaExtension decoders (public, but for formats the system lacks, in
apps that opt in; inferred from Apple's documentation). The 27.3 guest gate is established from code: `VTParavirtualizationIsRunningInGuest`
dispatches once to `VTParavirtualizationGuestSupportSetUpWithHandlers`; the support framework matches the registry class
`AppleVideoToolboxParavirtualizationDriver`, then opens its `IOUserClientClass` `AppleVideoToolboxParavirtualizationUserClient`
with `IOServiceOpen` type 0. This path does not read `kern.hv_vmm_present` or a guest boolean property, so a kext can satisfy it
truthfully while leaving `kern.hv_vmm_present=0`.

**4.2 Memory: a translating bank of our own.** The core addresses 32 bits below 0xe0000000, and every XNU page is above 4 GiB
(0x8c0000000..0xc00000000), so bypass cannot work: the streams need a stage-1 bank with XNU's tables. It is the same root problem as
audio, sensors (32-bit DSP addresses) and the DPU (32-bit fetch); here it is the easy case: Linux under the same Gunyah programs
translating banks for 0x1940/0x1947 itself and decodes (Ubuntu ships it), and the core is cold, so a fresh group per stream and a
fresh bank replace nothing (the DPU must reprogram its live bank in place). Window: IOVA `[0x80000000, 0xe0000000)` (above the CP
range MP_VIDEO_VAR declares, below the limit): the UC region (queues + SFR, 1 MiB aligned) first, then per-session internal buffers,
then client buffers mapped at QBUF (16 KiB XNU pages = four 4 KiB entries) and kept per buffer index until REQBUFS 0 or close. A 4K
P010 session (6 capture buffers of 26.7 MB, its DPB and internal buffers) needs a few hundred MiB: two fit. Tables: 4 KiB granule,
T0SZ 32, in XNU memory (TCR2 PASize ≥ 36 bits, as dpu.md); the core and this SMMU are `dma-coherent`, so entries are normal
write-back inner-shareable and, if IDR0.CTTW reads 1, walks are coherent; otherwise tables are written uncached
(dpu.md's rule). A coherent data path also means VTHost's copy reads a cached mapping (the DPU's copy reads uncached: 34 ms a frame).
**Coordination:** one portable `package/common/SmmuWindow.h` (table builder, window allocator, map/unmap of page lists, TLBI by VA +
sync, fault readout) for PianoDpu (B1b) and PianoVideo, and one registry with a lock word for free stream-match groups and banks
(PianoWifi already takes a free group for 0x1401: two kexts must never take the same one).

**4.3 Firmware at run time**. The owner's own `vpu35_4v.mbn` (the stock odm_a file, the copy the Ubuntu project
pins) is pinned in the kext as `PianoVideo/vpu35_4v.mbn` and loaded at run time by the shared firmware loader
([kc-space.md](../kc-space.md) §6): from a RAM image's addon, or the installed ESP's `EFI/UniXNU/firmware/PianoVideo/vpu35_4v.mbn`,
size and SHA-256 checked against the pin. The build stages the file into the ignored `out/firmware/PianoVideo/` and the image
builders place it; never in this repository or in the kext; never disassembled (data for the secure world's loader). Later, an
odm_a reader would serve video, audio and sensors alike. The load is PianoPower's sequence with PAS 9, holding the **kernel-wide
secure-call lock** (`../scm-lock.md`, tag `VIDE`) from init_image through auth_and_reset and MP_VIDEO_VAR, and around every other
request (no two secure calls at once: the K90's rule, `charging.md` §5a's stall); PianoVideo.json then names PianoA830 as a library.

**4.4 The backend's states.** Per instance: the V4L2 state machine (Linux's `iris_state.c/.h` as the specification: deinit, init,
input streaming, output streaming, streaming, error; sub-states first source change, resolution change and its last buffer, drain
and its last buffer, input/output pause) over one HFI session; a core thread owns the
queues (message queue drained on SPI 174, polled while starting), debug queue drained to the log (rate-limited), SFR printed on a
watchdog or system error; a system error closes every session with ERROR events (VideoToolbox then falls back to software) and the
core is recovered by power off + boot (the firmware stays in the carveout).

**4.5 Power** (*inferred* until measured). Linux's own formula (`iris_vpu3x_vpu4x_calculate_frequency`, SM8550-class caps: 200 VPP
cycles per macroblock over 4 pipes, 489 583 firmware cycles per frame) asks ~16 MHz for 1080p30 H.264 and ~120 MHz for 4K60: every
common stream runs at the **lowest OPP, 240 MHz** (MXC svs, MMCX low_svs_d1), with Linux's DDR votes of 294 MB/s (1080p30) to
1608 MB/s (4K60). Software decoding costs, by the K90 analysis's estimate (§3.3 there), 15–60 % of an Oryon core for 1080p30 H.264,
1.5–2x that for HEVC/VP9, ~4x for 4K (4K60 HEVC is not real-time in software).

| Case | Software (CPU) | Iris |
|---|---|---|
| 1080p30 H.264 | ~0.3–0.8 W | core at 240 MHz + 0.3 GB/s DDR: ~0.05–0.15 W; the NV12 copy (3.1 MB a frame, cached) ≈ 1 % of a core |
| 1080p30 HEVC / VP9 | ~0.5–1.5 W | the same as H.264 |
| 4K HEVC, 30–60 fps (the Aerials) | several W, frames dropped at 60 | ~0.15–0.4 W; the P010 copy (26.7 MB a frame) is 0.8–1.6 GB/s each way: the direct mode matters |
| Nothing playing | 0 | 0: collapsed 1.5 s after the last frame, the firmware kept; resume is power on + SET_REMOTE_STATE(1) + boot, no PAS |

Measured as `power.md` §6.4: one 1080p30 H.264 and one HEVC clip looped in QuickTime, fixed brightness, no cable,
`piano-video=0` against `=6`, the mean of PianoPower's 10 s battery lines from minute 2 to 9, and the decoding process's CPU in `top`.

### 5. IOKit family / ABI

`PianoVideo` runs on IOPlatformExpertDevice. Its VT frontend registers `AppleVideoToolboxParavirtualizationDriver` on IOResources (IOUserClientClass
`AppleVideoToolboxParavirtualizationUserClient`: Apple's names, because the sandbox lets a process open only the user clients it
names) and the descriptor gains `com.apple.iokit.IOSurface`. Both classes register with the kext's own module
start. Until v1.3.7 the driver registered them from `start()` with `OSMetaClass::preModLoad`/`postModLoad`, which takes the
stalled-classes lock and then `sKextLock`; a kext that loaded at that moment took them the other way round, and the start of macOS hung
for good (W-569). `check-kext-imports.py` refuses a kext that imports the two functions. The vendored files keep their `droidvm_*` symbol names (the native
kext rule checks bundle, name and IOClass, not symbols). PianoVideo joins the power contract: off = every session paused and the core
collapsed, votes dropped; on = nothing until the next session.

### 6. Boot args

| Argument | Default | Meaning |
|---|---|---|
| `piano-video` | 6 | `6` enables native sessions |
| `piano-video-vt` | 1 | attach the native VT frontend |
| `piano-video-enc` | 1 (since 2026-12-27) | Iris encoding through the VT session (§19). Only a disable needs an argument: any value but a literal `1`, such as `piano-video-enc=0`, turns it off, and one disable wins over every other occurrence |
| `piano-video-vt-enc` | 1 (since 2026-12-27) | publish the encoders to VideoToolbox; the same rule, and off whenever `piano-video-enc` is |
| `piano-video-enc-hevc` | 1 (since 2026-12-27) | publish the HEVC encoder too (§20); the same rule, and off whenever one of the two above is |
| `piano-video-mmcx-floor=VLVL` | 0x140 | the MMCX vote is never below this and never lowered under it (NOM_L1: the boot display's need); 0 only once a native display votes its own |
| `piano-video-codecs=MASK` | 1 | bit 0 offers `vp09` and bit 1 offers `av01`. VP9 appears in `decs` when the native driver is ready. Chrome calls `VTRegisterSupplementalVideoDecoderIfAvailable('vp09')` before its hardware probe. The PV inventory and `dcap` advertise hardware acceleration for VP9 profile 0. Root can change bit 0 with `machdep.piano_video_vp9_offer`. |
| `piano-video-vp9-native` | 1 | routes offered VP9 to the native decoder. The wide reservation admits limited-range 8-bit profile 0 through 4096×2160 at Level 5.1 with 60 fps and workload checks. A value of 0 selects the diagnostic stub for new sessions. Live control is `machdep.piano_video_vp9_native`. |
| `piano-video-direct=MODE` | 0 | decode into IOSurfaces the VPU writes directly (1/2: the cache-sync policy); live `machdep.piano_video_direct` |
| `piano-video-vt-park=MS` (live `machdep.piano_video_vt_park`) | 500 (code default since combined13; 0 = off) | a started VideoToolbox decoder idle for MS ms is parked (its worker stops, the native lease goes back) when the same client creates another decoder, instead of that decoder being refused; the ESP carries no argument for it. State: `machdep.piano_video_vt_state` |
| `machdep.piano_video_retire_wait_ms` (live, no boot argument) | 250 (code default; 0 = the park behaviour above exactly) | IRIS-2SESSION (b): the client's second `+dec` gives its healthy started predecessor up to this many ms to go QUIET (nothing pending, owed or rejected, idle >= 100) before the park above runs, so a QuickTime-style pre-roll decoder still draining its last picture is retired instead of the new decoder being refused (-12910); past the budget the refusal stands (QuickTime never retries). Retires: `retired-on-second-dec`, expiries: `quiet-wait-timeouts`, in `machdep.piano_video_vt_state` |
| the aerials client's second `+dec` (no boot argument) | 2 decoders (1 before 2026-12-10) | REA ledger 1 (round 2): the aerial wallpaper client's (`WallpaperAerials`) second `+dec` is admitted beside its live decoder when that decoder is the client's only one and healthy (started, worker running, no error, nothing waiting behind it, not retiring); both decode in hardware on two native sessions and each closes alone, while a third `+dec`, and a second beside any other decoder, keep -12910 (software for that VT session). One line per admission, at the second session's native start: `PianoVideoVT row66 share: aerials pid N: session A beside healthy aerials session B; second-session-admits K, both decode in hardware, each closes alone`. State: `second-session-admits` and `concurrent-high-water` in `machdep.piano_video_vt_state`. Host: `vt_cancel_host aerial-share`. Tablet gate open: the boot-window VTDecoderXPCService read, two native sessions with frames-out rising, the C920 transition watch, the lock-screen draw, a player started over the pair |
| `piano-video-irq=0` | 1 | the IRIS A2H message interrupt (SPI 174 / INTID 206, level high; VideoHw.h `kIrisSpi`; the line Linux's `iris_probe.c` requests and `iris_hfi_queue.c` services) wakes the native HFI waits instead of their 1 ms polls: attached once per boot at the first successful level-6 session boot, the ISR clears the A2H bit (`A2HSOFTINTCLR`, write to clear) and kicks the session / VT-host / encoder waiters. Storm-guarded (2000 stray handler entries in 100 ms retire the line) and miss-guarded (three HFI waits that run out their whole budget in a row do the same; both log). `=0` (and every refused attach: the line taken elsewhere, the WRAPPER/CPU_CS pages unmappable) keeps the polled waits |

The native decoder bounds each access unit at 4 MiB. The active cap and refused sizes appear in `machdep.piano_video_vt_state`.

### 7. Kernel collection

`tooling/k27/build-native-piano-video.sh` checks the PianoPower copies, host contracts, pinned firmware and native imports. The collection links PianoVideo after PianoA830 and NativeUfs.

### 8. Native video qualification

Native VideoToolbox sessions and the V6 playback qualification replace the boot-time bring-up ladder.

### 9. Fallback

`piano-video=0` disables PianoVideo. With the driver enabled, VideoToolbox can still use a software decoder for formats outside the native inventory.

### 10. Open questions

1. **Guest gate (resolved in V0b analysis):** 27.3 dispatches once to `VTParavirtualizationGuestSupportSetUpWithHandlers`; the
   support framework calls `IOServiceMatching("AppleVideoToolboxParavirtualizationDriver")`, `IOServiceGetMatchingService`, and
   `IOServiceOpen(type=0)`, using the service's `IOUserClientClass` `AppleVideoToolboxParavirtualizationUserClient`. It does not
   read `kern.hv_vmm_present` or a guest boolean property. V0b tests this with `kern.hv_vmm_present=0`; setting that sysctl remains
   out of scope because it changes other subsystems and costs the 'RGhA' framebuffer (`soft-metal.md`).
2. The native startup raises the rails before VIDEO_CC access.
3. Native SMMU setup checks for free groups and banks before publishing routes.
4. PAS 9 from XNU with the owner's file, under the secure-call lock (`../scm-lock.md`, built 2026-11-11) → V2 (built: §12.2;
   the tablet answers it).
5. Is the MM1 vote needed (the display uses MM0)? Built with it (§12.1: on while powered, off after). Whether DDR's own votes
   (SH0/MC0/ACV, left to PianoA830 and the boot loader) are enough for the handshake → V3; for decoding → V4/V7.
6. The internal buffer sizes (`iris_vpu33_buf_size`) re-derived exactly → V4 (INSUFFICIENT_RESOURCES or an SMMU fault otherwise).
7. VP9 through the paravirtual protocol (the VM never offered `vp09`) → V6.
8. Direct decode: does CoreVideo's pool give the core's layout (128-byte rows, 32-line scanlines, chroma right after)? → after V5.
9. VTHost's encoder half was only run against the phone's MediaCodec, never Iris → V8.
10. Protected content (secure sessions, CP buffers): not supported; such players fall back or refuse.
11. Coordinate concurrent SMMU allocation across drivers. PianoVideo searches for free stream-match groups and banks before writing its routes. See §4.2 for the shared-registry design.
12. Compare the tablet's CTRL_STATUS and HFI INIT/version timings with the Linux bounds of 100 ms and 1 s.
### 11. Licence note

The Linux iris, Venus, clock, SCM, interconnect and SMMU drivers (GPL-2.0) are read as the specification only (offsets, fields,
sequences, sizes); nothing is copied. PianoVideo is BSD-2-Clause-Patent; its shape comes from PianoDpu (this repository); levels
2-4 copy PianoPower's FatVolume and QcomMdt (BSD-2-Clause-Patent) byte for byte and build PianoPower's shared Sm8750Scm (MIT,
Adreno830's; the notice is in `package/PianoVideo/LICENSE`), and re-express PianoA830's RPMh protocol (MIT), PianoUsbHost's SmmuIdentity.h and
PianoDpu's DpuSmmu.h (this repository) in their own headers. The VT
files to vendor are BSD-2-Clause-Patent (source in §4). `vpu35_4v.mbn` is the owner's data, read at run time, never committed or
disassembled; no Apple binary is reverse engineered (public headers, class and symbol names only). Provenance:
`package/PianoVideo/UPSTREAM`.

### 12. Native startup and cleanup

Native demand startup initializes power, PAS firmware, SMMU and HFI. The host model exercises the same transactions, including safe teardown and quarantine.

A core that fails under its sessions is stopped and started again (`VideoLifecycle.h`, `Bringup::controlledStop`, 2026-12-27; host
model only so far):

```
SafelyOff --cold start answered--> Active --core failure--> Draining --stop proven--> SafelyOff (generation + 1)
    |                                                          |
    +--cold start failed--------------> Quarantined <----------+-- any step not proven, or a restart that never gave a picture
                                        (until reboot)
```

- **What counts as a core failure:** the watchdog, a context fault, a fatal system error, or a CLOSE the firmware does not confirm. A load refusal, a busy core, a client's cancel, a picture error and any other error of one session end with that session's own confirmed CLOSE. Its siblings go on and the core is not stopped.
- **The stop, under the core-operation lock without giving it up:** interrupt masked at the distributor and its handler out (at most 100 ms); every decoder and encoder ended with one error and taken off the response dispatcher; PAS 9 shut down (a core collapsed between frames is resumed first, and only if this driver read it collapsed); the pixel route and the primary route invalidated and synchronized with power and bus still held; power off, with both GDSCs read back collapsed. An idle or low-power handshake that times out on the way is counted, not fatal: a dead firmware does not answer it.
- **Afterwards:** each old session gives back its arena and its client's pages once, at its own close, without touching the core or its tables, which may serve a newer session by then. The next open starts the core once. Each session, its memory and the dispatcher carry the core generation; a worker that wakes up with an old one returns its error before any register, queue or table access.
- **Held for the boot:** when any step is not proven, nothing is released (memory, mappings, wired pages, votes) and no session opens. The same goes for a first bring-up that fails. A restarted core that fails before its first picture or sample is stopped with proof, gives its memory back and is not started again.

The clock report has a second line with the state, the generation, the first and last cause, the result of every step of the last stop, and how many restarts gave an output.

### 14. Early AVC VT bridge (V5a–V5c, historical)

The installed VT regression checks and the host serializer checks below supersede the V5a and V6 proof tools.

The vid-v5a tablet run confirmed PV selection, client mappings and dsta delivery, then our driver returned -12910 before
native session open. The 27.3 QuickTime ImageDescription serializer includes a zero-u32 after its extension atoms;
the old validator rejected that valid four-byte tail. V5b recognizes it only at an atom boundary and at the exact end.
The exact CoreMedia tool descriptor and metadata-only query pass the shared dsta/dcan validator on the host; a Main-profile
candidate and malformed/hidden/duplicate/protected extensions remain rejected. Every dcan request and answer records its
format, session state, decision and transport result. The full VT-to-IOSurface decode still needs tablet qualification.

The vid-v5b tablet run confirms hardware session creation and positive/negative dcan. Its first malformed six-byte sample
reaches selector3 and is correctly refused before DMA, but the driver replies with an error without emitting that frame.
The 27.3 PV codec and decompression duct do not synthesize a callback for that codec error; the public asynchronous wait
then waits for the outstanding frame. The valid AU has not been submitted. V5c completes rejected tokens through the same
worker-owned Demt/ack path, independently of the single accepted AU. An empty finish remains nonterminal because public
WaitForAsynchronousFrames calls FinishDelayedFrames even after a rejection. Bounded rejection backpressure fails the transport,
whose guest error path emits its original frame. Every shared-send event and outbound queue decision is logged, but a refused
message keeps only its first full line per pid and then one summary line per 60 s carrying the pid and the refusals since the
previous line (the same leading words, so a grep still finds the family; the frame log too; one lock for the ledger), and its record and received count are written before the transport call (a call that never returns leaves its request): a parked wallpaper that keeps asking cannot storm the log.
The V5c fix preserved the firmware, pixel format, capability and native decode sequence.

`piano-video=6 piano-video-vt=1` publishes version6 avc1 only, with the explicit qualification name
`PianoVideo native AVC V5a qualification`. Apple's built-in ParavirtualizedVideoDecoder opens our type0 Apple-named
user client. The frontend consumes the actual length-prefixed sample (252 bytes for the own fixture), prepends the exact
proven SPS/PPS, and sends 287 caller bytes to Iris. Frontend/native input SHA-256 and the full caller frame token are logged;
no embedded input is substituted by the native transaction. HFI timestamps retain both token words.

A demand session reserves the exclusive core before firmware/DMA preparation. One worker drives V3 initialization and
V4 first PSC, internal releases, DPB/RAW, EBD and FBD. Terminal DRAIN ACK and LAST release a delayed first picture; dfin
completes that same terminal transaction and never restarts it. The returned retained arena subdescriptor names the same
scatter-backed ledger entry as its WC view and IOVA. RAW is held until the IOSurface copy finishes, separately from firmware
READONLY/internal references. Source layout is active320×240, stride384, scanlines256, UV98304, allocation147456.

The guest Dpba/Dbuf pool supplies a 420v IOSurface. The frontend opens macOS IOSurfaceRoot for the decoder's task,
checks the native lock result, exactly two uncompressed planes, dimensions, strides and allocation extents, maps that task's
surface into the kernel, and copies only active rows. Demt success follows successful copy. Every accepted input completes
once; request waits run on the worker so selector3 remains free to deliver replies. Invalidate cancels, joins the worker,
settles pending work and releases surfaces before native close. Unconfirmed PAS/routes/TLB cleanup retains all DMA and
fences subsequent sessions.

Only the proven Baseline SPS/PPS, 320×240 progressive8-bit/no crop, one IDR are accepted. dcan returns true only for the
same supported configuration; tiles, HEVC, changed format, P/B, malformed/oversized input, a second AU and concurrent native
sessions are refused. Host checks cover external input/token correlation, descriptor lifetime, parser/layout overflow,
exactly-once cancellation, and failed-quiesce retention. AVC qualification now uses the installed VT path and its native session checks.

### 15. Bounded persistent AVC qualification (V6 bring-up)

The one-AU bridge is now a persistent exclusive session. The supported input is one complete picture per sample in a real
avcC configuration: 320×240, 8-bit 4:2:0 progressive, no crop, Baseline/Main, POC0/2 and bounded references/reordering.
Input remains in demux/DTS order. Firmware timestamps carry opaque frame identities, independent of PTS; callbacks recover
Apple's original source reference and OutputPTS. Decode-order output is explicitly enabled. No default app rollout is implied.

Eight frame credits and at most 8 MiB of software AU storage feed two independently owned 7,077,888-byte DMA inputs.
The guarded 141-entry aperture is 56,623,104 bytes. EBD releases an input slot; only output/error/no-output/cancel retires a
frame. First PSC supplies actual N for split DPB and COMV. RAW FBD holds a separate loan until the checked IOSurface copy
finishes, then FTB recycles that slot. Each output opens and closes its own owner-task IOSurfaceRoot client and mapping.
A guest Dbuf/Demt wait never stops HFI pumping. Unexpected internal returns, changed SPS/second PSC, unknown tokens,
READONLY reuse, unsupported wire flags or unsafe quiesce fail closed.

Finish submits one drain barrier after earlier queued AUs, requires ACK plus LAST and all prior dispositions, and remains
nonterminal. The next input resumes BITSTREAM and RAW with DRAIN cause. Seek qualification invalidates and rebuilds from an
IDR with a fresh native SID; no old output/reply may enter the next epoch. The V3/V4 PAS/routes/TLB retention contract is kept.

Current release qualification exercises sustained AVC playback and observes native session lifecycle and quarantine through the VT and hardware regression checks.

The first V6 hardware session (`vid-v6a2`) passed INIT, persistent OPEN, first PSC and EBD, then returned RAW0 with the
correct address, extent and token but picture flags `0x81`. Our streaming validator rejected ancillary bit `0x80` before
output delivery. V6c follows the pinned Iris/sheng bitmask handling: require a known AVC kind and reject NOSHOW (`0x40`),
while preserving address, extent, token and ownership validation. A failed session also keeps the same malfunction result
for repeated finish requests until invalidation. Actual-parser replays and finish-state host regressions pass; V6c hardware
qualification subsequently delivered the original golden frame; its second session stalled after PSC, before DPB/RAW
submission ([results](../results-2026-11-18.md)). Continuous decoding remains unqualified.

V6f adds passive first-timeout evidence to the native path. Before cleanup at the first `-20`, it samples the existing
readable domains' core, clock, power and interrupt registers, queue indices and pending heads. It retains the last 40 TX
packets and 16 RX packets (header fields and up to 16 payload words), the current session's PSC/ownership/ledger, and the
previous session's final state. Codec idle words additionally require the live `CORE_POWER_STATUS` power bit, since firmware
can collapse that domain while the host's provisioned-state flags remain set. Sampling finishes before formatting; timestamps delimit the sequential sample. Registers
with interrupt side effects are excluded. The snapshot changes no waits, timeouts, HFI bytes or cleanup decisions.

`PianoVideo: V6f snapshot begin/end` bounds the console/IOLog record. `piano-video-first-error` on the PianoVideo IORegistry
service preserves the same text independently of owner teardown; `V6f snapshot exported IORegistry 1` confirms publication.
Absent domains are marked unreadable. The snapshot isolates the first timeout for diagnosis.


### 16. Stock playback qualification and bounded High AVC (V8)

The V7e2 RAM test qualified the owned 320×240 Main AVC fixture in unmodified QuickTime: 60 native frames, client lifetime
60 decoded/0 dropped, rate1 and optically confirmed fixture motion. The asynchronous reply window stays four with eight
credits and two input slots; VT finish preserves decode-order references instead of issuing HFI EOS. Exhaustive exclusion
of all software-factory attempts is still unknown. This result does not qualify other resolutions, codecs or clients.

The decoder admits progressive 8-bit 4:2:0 Baseline/Main/High AVC, limited or full range, POC types 0/1/2, any number of
SPS/PPS of one picture size, NAL lengths of any size, and one complete AU per sample. Field coding (Linux iris refuses it too),
FMO and redundant slices, transform bypass, high bit depths, other chroma formats, protected samples and DRC remain rejected.
dcan says yes for the same parameter sets, output size and output pixel format (`continues`, `vt/PianoVideoVTContract.h`).

**What an avcC is refused for** (2026-12-26, `vt/PianoVideoAVC.h`, `tests/avc_config_host.cpp`). Metadata the decoder does not use
is read over: the record's own copies of profile, compatibility and level, reserved bits, the trailing High fields, zero bytes after
a set, bytes after the last SPS field, aspect ratio, chroma location, a zero clock, HRD values, `gaps_in_frame_num`. A refusal has a
word in the format line, `decision avcC-configuration reason <word>`, and a refused `dsta` also logs at most the record's first
128 bytes, 64 a line: `PianoVideoVT AVC: avcC refused size WxH bytes N reason <word> at 0 hex ...`.

| Words | Why it stays |
|---|---|
| `record-short` `sps-truncated` `pps-truncated` `sps-nal` `pps-nal` | the record ends early, or a start code is inside a set |
| `record-version` `no-sps` `no-pps` `pps-without-sps` `sps-id-twice` `pps-id-twice` | not readable, or not one meaning |
| `sps-size` `pps-size` (256 bytes a set) `sets-size` (512 for the further ones) | the storage |
| `sps-size-limit` `sps-crop` `sps-refs` `sps-dpb` `sps-level` `sps-differ` | the values that size the DMA buffers; one session has one size |
| `sps-profile` `sps-chroma` `sps-depth` `sps-lossless` `sps-interlaced` `pps-slice-groups` `pps-redundant-slices` | the decoder |
| `sps-id` `sps-frame-num` `sps-poc` `sps-scaling` `sps-hrd` `pps-id` `pps-refs` `pps-bipred` `pps-qp` `pps-scaling` `pps-baseline` | outside the H.264 syntax |
| `container-size` | the container asks for a larger picture than the SPS has |

The DPB: the firmware asks for the stream's DPB plus two pictures; the layout holds 16 up to coded 1920×1088 and 10 above, so a
stream that needs more is declined as `avc-native-envelope` before a session exists, and the PSC check bounds the returned count.
Full range goes out as `420f`, the format Apple's decoder uses for it. When the container is smaller than the SPS's picture
(1080 over an uncropped 1088), the output has the container's size, from the top left, as Apple's. The load (macroblocks a picture
and a second) counts the coded size, and the highest clock of the SPSs; the measured-rate cut-off of a running session counts the shown size. A full-range colr atom counts only when no SPS states a range.

**What a running session passes over** (`Walk` and `Config::use`, `vt/PianoVideoAVC.h`). One walk serves the check, the size and the
copy of a sample, and only what it forwards reaches the DMA buffer: slices, SEI and access unit delimiters before the picture, the
record's own SPS/PPS, and a PPS with a known id whose slice headers read the same. It leaves out filler, end of sequence and of
stream, SPS extensions, SEI and known sets after the picture, prefix, other-view and auxiliary units, reserved and unspecified
types, sets with an id the record does not have, an SPS that differs in its VUI only, empty units, zero bytes and
`cabac_zero_word`s after a unit, and zero padding of the sample. The number of units has no bound; the bytes have.

These samples are still refused (`dfrm` answers -12909, the client's decode error for that picture; the session stays open):

| Sample | Why it stays |
|---|---|
| an SPS with a known id and other fields before its VUI, or a larger DPB | the buffers have the first one's size, and a running session has no path for a second PSC |
| a PPS that changes the slice header's fields or its SPS, or any change after the picture; a slice with an id the record does not have | the header's fields and the picture's identity cannot be read |
| a first picture that is not IDR | the first input must bring the firmware's PSC and output; no run shows that it starts at another I picture |
| no slice, a second picture, a missing first slice, slices out of order or with another PPS | one input is one picture in macroblock order, and gives one output; another PPS means another picture (7.4.1.2.4) |
| data partitions; a length past the end; a start code inside a slice; more bytes than the input buffer | the decoder's profiles; the DMA buffer |

The native path derives FIRST_IPSC geometry and pixel crop from the stream, checks active dimensions against the SPS,
and adopts bounded firmware-returned coded geometry. Initial COMV usesN4; PSC's realN controls COMV count and split
DPB/RAW supply. General AVC uses at most16 pictures and four scratch types (AV1-only PARTIAL is omitted), with two
disjoint scratch generations. At coded1920×1088 it reserves186,449,920 bytes including guards within a256MiB aperture;
132 SMMU table pages cover that aperture. Legacy self-tests retain their prior layout. RAW uses linearNV12, references
useQC08C, and only crop-adjusted active rows reach a checked 420v (420f for full range) IOSurface. Pool size remains bounded to4MiB.

The owned High1080 and Main720 clips, compressed identities, PTS/DTS and independent software NV12 hashes are in
`package/PianoVideo/tests/fixtures/v8`. `tooling/native/build-video-avc-audit.sh` checks actual CoreMedia formats and all
compressed packets without creating a VT session. The next image must prove native/client counts, returned geometry,
safe close and optical motion in stock QuickTime. V8a subsequently passed these checks. HEVC/P010,
aerial playback, Safari/MSE and concurrent sessions remain separate gates; cinematic boot is a frozen-surface/Metal
handoff, with no established HEVC movie dependency.

### 17. Bounded HEVC implementation (V9; tablet qualification pending)

The first visible HEVC target is Aerial wallpaper: the27.3 default asset is Main10,3840×2160, High tier6.1 with temporal
layers, WPP and B pictures. Its consumer can submit synchronous flags0/2. Official cinematic boot instead hands RGB
surfaces to WindowServer/Metal; no HEVC movie dependency has been established there.

V9 adds hvc1 inventory and capability queries, immutable hvcC/VPS/SPS/PPS admission, Main/Main10 progressive limited-range
420, four-byte NAL lengths, one complete AU≤1MiB and an IDR session start. Protected streams, other profiles/chroma,
parameter-set changes and concurrent native owners fail closed. Codec3 uses HEVC PSC fields including tier, requires
returned resolution/crop/depth/minimum/profile/level/tier and sizes COMV, split references and RAW from the returned N.
The HEVC aperture has a768MiB ceiling and N≤10. V9e backs the complete guarded layout rounded to2MiB:
1080p Main10 uses188MiB and Main8 uses148MiB; tables and page metadata follow that span. AVC retains256MiB/N16.
Two disjoint scratch generations and16KiB invalid guards remain mandatory. Allocation failure frees partial preparation;
unconfirmed DMA teardown retains backing and poisons subsequent opens.

Main8 uses linearNV12/420v and QC08C references. Main10 uses linearP010/x420 and QC10C references; HFI stride is in
pixels while CPU copy stride is in bytes. Each active plane is checked independently against its own IOSurface offsets
and row bytes, with a64MiB surface bound. Synchronous admission returns selector3 immediately, progresses one request
without waiting for a future admission, and answers the original request only after Demt acknowledgement. Cancellation,
send failure and the eight-second request deadline have one completion owner. Async AVC retains its four published/eight
credit window and completion-barrier finish.

**A synchronous caller (W-543).** `VTDecompressionSessionDecodeFrame` without `kVTDecodeFrame_EnableAsynchronousDecompression`
promises that the output callback has run when it returns. VideoToolbox 27.3 does not wait for it: behind the decoder call it
waits only for Invalidate and for a format change. The paravirtual decoder returns when our `dfrm` reply arrives (it gives a
synchronous one 10 s instead of 1.1 s), so the promise is ours: reply after the `Demt` ACK. Until 2027-01-01 a pipelined
session (AVC and HEVC) set the asynchronous bit for every caller and replied at admission; such a caller found no picture.
Apple's video wallpaper player decodes this way (flags 0, or 2 for a sample not to be displayed), takes an empty call for a
dropped sample and reads on to the end of the movie: the Tahoe wallpaper was never ready and WallpaperAgent took the default
one. The default one worked because its process, `WallpaperAerials`, has the synchronous rule by name (row 66, a crash that
needs a picture still tracked after the call). Now the caller's own flag decides, in every session; asynchronous callers keep
the window above. The rule by name stays as it was. Tests: `vt_cancel_host sync-caller`; on a Mac or the tablet
`tooling/native/video-sync-call.m`, which a Mac passes with both wallpapers' movies. The tablet has not run it yet.

**From the sister projects (W-654, host-tested).** Four repairs taken from onepluspad-2pro-macos. Messages VideoToolbox left in the
queue are announced again, so a lost wake-up does not park a session (`d9c11147`). Session ids start over after 65535 (`0def6f37`).
A raw buffer that comes back empty ends its own frame and not the session (`a71b10f5`, `emptyPictureTests` in
`tests/stream_host.cpp`). The 20 ms sleep before each secure call is gone (`0a1932fe`): four to five calls per cold start of the core,
so about 80 to 100 ms, calculated from the code.

**Video in web pages (W-637).** What WebKit 7626 does with our decoder, read from its source (tag `WebKit-7626.1.17.10.8`), and where a
picture can stand while the sound goes on. Report dc5bd713 (v1.3.11) had 86 decoders and 30,648 frames, no error and no lost answer; a
refused frame was not counted then.

- Media Source: `VideoMediaSampleRenderer` decodes one sample at a time for a video and sends the next only behind the answer
  (`m_isDecodingSample`). All videos of the GPU process share one serial queue, which also opens and closes decoders. About 100 to 166 ms
  of pictures are decoded ahead. So one frame without an answer stops the picture for good, and a slow open or close stops all of them.
- A plain file goes through AVFoundation, which sends several frames at once. The report's completion trace shows this path: for 48 of
  its 59 pictures a later frame had been consumed before the picture came.
- -12903 and -12911 make WebKit open a new decoder and go on from the last key frame. Any other error except
  `kVTVideoDecoderReferenceMissingErr` ends the video; the page then loads it again, which looks like a start from the beginning.

| State | Ours | v1.3.11 | Now |
| --- | --- | --- | --- |
| an accepted frame gets no answer | session failure with a held or synchronous call (W-641); WebKit's calls are asynchronous and answered at once, so it hardly met this (inferred) | yes | repaired |
| a good sample is refused with -12909 | one to three bytes behind the last unit | yes | repaired (W-637) |
| a sample without a picture, or cut off | refused with -12909, as Apple's decoder on a Mac (measured) | as Apple | as Apple |
| the size or the codec changes | `dcan` says no; flush, new decoder, release of the old one | works | host test `webkit` |
| a seek, or a layer shown again | pictures up to the place are decoded without output, one by one; the picture stands meanwhile. 1080p takes about 2 ms of the core at 240 MHz (calculated) | works | host test `webkit` |
| a jump to a CRA picture in a running session | its RASL pictures are decoded with the wrong references; Apple's decoder drops them with -17694 (measured). WebKit asks for no output of them (inferred) | yes | open, harmless |
| a decoder is opened | about 70 to 95 ms for a 4K stream; about 300 ms for the first of a boot, with the firmware load (measured, console). Longer than WebKit's pictures ahead | yes | open |
| the GPU is late | the decoder is done, the desktop's picture is late (below) | yes | open |

A length field is four bytes for most streams; fewer bytes than that behind the last unit are no unit. Apple's decoder takes such a
picture, H.264 and HEVC; we refused it. They are left out now, as is an empty unit. `refused-samples` in `machdep.piano_video_vt_state`
counts refused frames and names the newest: codec, size, reason, status, bytes, frames before it, process. Tests: `vt_cancel_host webkit`;
on a tablet `tooling/native/piano-video-page`.

The same report and Stage Manager: of 100,980 timed pictures the GPU driver counts 13,118 as late (13 %). WindowServer took 456 s of GPU
time, 4.5 ms for each, WebKit's GPU process 63 s; the display ran at 144 Hz, 6.9 ms a picture. In 49 of 87 samples over 18 minutes
the GPU was at 1050 MHz or more; it reached 91.5 °C and its limit went down to 967 MHz. The display itself dropped 6 of 100,745. So the
frames lost at a window switch fit the GPU's time (inferred); the counters do not say at which moment a picture was late.

**Every accepted frame is answered (W-641).** In VideoToolbox 27.3 (read from the binary) an error in the `dfrm` reply only ends
the DecodeFrame call. The picture stays tracked and the session's count of outstanding frames stays up; only a `Demt`, or a
transport error, which the guest completes itself, takes it down. Until 2027-01-02 a failed or cancelled session answered a held
asynchronous admission and the synchronous originals with an error reply alone, and `VTDecompressionSessionWaitForAsynchronousFrames`
then never returned. Measured on tablet 1: an H.264 stream that starts at a P picture, stage 77, -12911, three minutes until it was
ended. Now a held admission is accepted when the session fails, and every token without a picture gets one terminal `Demt` with the
error; a synchronous caller's reply follows its `Demt`. The guest looks the token up before it acts and ignores one it no longer
has, so the terminal `Demt` is safe in every state. A held reply that reaches its 900 ms is accepted too and no longer fails the
session; stage 77 is left to the eight-second deadline of a synchronous request. Tests: `vt_cancel_host answers`.

**The first format report (W-641).** As in Linux iris, inputs go to the firmware while the first source change is awaited, and the
wait has no limit: `iris_vdec_qbuf` (`iris_vdec.c:435`) queues at once on a streaming queue, and input pauses only when the report has come
(`iris_state.c:187`). Until 2027-01-02 we submitted one access unit, waited one second and failed with stage 70. Invalidate and
a client that leaves end the wait at once through the usual teardown. One guard is left: a finish that waits with no report gives
up after 1000 ms, stage 70, because no input follows it. The number is `HW_RESPONSE_TIMEOUT_VALUE` (`iris_platform_common.h:15`), which
iris uses in `iris_wait_for_session_response` (`iris_utils.c:78`) when it stops or closes a session. Consequence: an app that stops feeding
and neither finishes nor invalidates waits as long as it likes, as on Linux. The five-second progress limit of a session that
already decodes is our own and unchanged.

**How an H.264 stream may begin (W-641).** The first picture must have only I slices; anything else gets -12909 at once, the answer
HEVC gives. Measured on a Mac with Apple's decoder: a start at an I picture that is no IDR plays, with and without a recovery
point SEI; a start at a P picture is refused, also with that SEI.

A client's IOSurface is reached with the client's own rights: the ID it names goes to `IOSurfaceRoot::lookupSurface` with
the task that opened the VideoToolbox user client, and a surface that task may not see is refused (`PianoVideoVT: surface N
refused to pid P`). No IOSurfaceRoot client is opened in that task: stopping one clears the creator of every surface the
task made, and its later lookups fail. Decoder, encoder and tile paths share `vt/PianoVideoVTCallerSurface.h`; each holds
one reference from lookup to release.

Each CPU destination write is bracketed by IOSurface's device lock and unlock, uses the layout the surface itself reports,
and cleans the written plane extents to PoC before unlocking and emitting Demt. A DSB and temporary memory-descriptor completion alone do not publish dirty CPU cache lines to a retained
noncoherent GPU import. The same transaction covers NV12 and P010, preserving the guest pool's display lifetime.
Host gradient/reuse checks cover byte visibility and padding; zero flicker or transparent frames in a valid continuous
camera recording remains a separate tablet acceptance gate. Decode completion alone does not qualify presentation.

V9d limits native HEVC admission to1920×1080, coded height≤1088 and Apple level≤120 (Level4), consistently in inventory,
dcap, dsta/dcan and the native-submit boundary. The wider parser and bounded4K/N10 layout remain available for analysis;
4K/Level6.1 is declined with UnsupportedDataFormat before a native reservation, PAS or HFI. This is a conservative
experimental envelope, not1080p HEVC tablet qualification. The single V9 RAM
qualification measures stock QuickTime AVC, Main8 and then Main10 with native/client identities, geometry, teardown
and optical motion, stopping on quarantine or unsafe handoff. Aerial selection, TSA/retiming, sustained cadence,
colour and looping remain separate runtime acceptance checks; the installed static wallpaper stays in place.

In the saved V9c firmware-addon run, WallpaperAerialsExtension's first4K Main10 session delivered one native frame and
closed successfully. Its next session returned the same valid PSC (depth10/profile2/level11/tier1/N8), then stopped
consuming commands before OPB_ENABLE. The Output-stage RAW START wait returned host timeout−20; no firmware error packet
or code was returned. N8 and the actual buffer sizes fit the768MiB/N10 layout. The physical cause of the firmware stall
remains unknown. V9c quarantine retained dependencies and prevented another bootstrap without a tablet reset; V9d keeps
that containment. Its early decline is intended to leave ordinary VT fallback available. Wallpaper motion and the actual
fallback factory must be measured separately; a zero native frame count does not qualify aerial playback.

V9d's1080p Main10 attempt failed earlier: host stage41 returned no-memory−15 while requesting the fixed768MiB backing.
No HFI packet was sent and ETB/EBD/PSC/decoded were all zero. The aggregate refusal did not identify which descriptor
failed. Its wallpaper capture showed no resolved motion across26.45seconds; the actual fallback factory was not recorded.
V9e removes the unnecessary maximum-size reservation while preserving every buffer capacity, both scratch generations,
Ncap10, invalid guards and quarantine. This allocation correction is host-checked;1080p HEVC remains tablet-unqualified.

#### The arena's pages on the unified memory line (IMPL-WP3; the RAM16G region0 pool is retired)

The arena uses layout-sized VM pages for each session. The VM adopts the
free DRAM below the window page by page (k27 0131). `VideoHw.h arenaPagePa`
checks each page through `piano_ram_page_managed` in `package/include/PianoRam.h`.
Both region1 below the old base and adopted region0 can supply arena pages.
The firmware's video carveout stays outside the arena. The bank's output
size follows the probed DRAM top (`dram-base + dram-size`).

**The arena's kernel VA (2026-12-09).** A session's arena was an `IOBufferMemoryDescriptor`, which is itself a kernel mapping of
the whole arena, plus a second whole-arena copyback mapping over the same pages. Both landed in `kmem_data_shared_range`
(2664.9 MiB on pad1), 1368 MiB of it for the aerial's 684 MiB 4K Main10 layout, so the third concurrent 4K arena was
`KERN_NO_SPACE` while RAM still had room (REA-ledger1's gate B). An arena is now its pages alone, as Linux iris allocates every
firmware-owned buffer (`DMA_ATTR_NO_KERNEL_MAPPING`, `iris_buffer.c iris_create_internal_buffer`). `VideoArena.h` `PageArena`
takes them from XNU's page-list entry (`vm_page_alloc_list`; KMA_ZERO zeroes each page), wires them one by one, publishes their
PA list (what the SMMU tables, `pa-runs` and the direct retarget always read), cleans each page to the Point of Coherence
(`flush_dcache64`) and describes them with one physical `IOMemoryDescriptor`. The arena takes no kernel VA. The only kernel
mappings are one view per CPU-touched buffer: both Bitstream slots always, and every RAW slot of a session that copies its
pictures out; a direct-output session takes the view of its arena RAW slot only when a picture without a destination is first
copied out of it. PERSIST, the DPB and the scratch buffers are never mapped (the firmware reaches them through the SMMU alone).
A parked arena is zeroed and cleaned again for its next session. At the release the views go first, then the descriptor, then
every page. Buffer counts, the layouts and the two-range IOVA placement are unchanged. Host: `tests/arena_pages_host.cpp` (a
counting double of the kernel's primitives).

One line per arena says what the session holds of the kernel's range:
`session arena allocated|reused bytes N pages P pa-runs R alloc-us U kernel-va-bytes K views V`. A direct 4K
AVC/HEVC/AV1 session holds 13.5 MiB (27 MiB VP9, 25.5 MiB above 4096 wide, both Bitstream slots); a 4K Main10 session that
copies out holds 252.5 MiB (its ten RAW slots beside them).

Tablet read-back for this change. None of it has run on a pad: the branch is held until r5u9x's 8K run shows
`allocation refused`.

- `machdep.piano_mem` Active still rises by the arena's bytes at a session open (wired pages now, not the kernel heap), and
  `kmem_data_shared_range` (`kmem_lines`) no longer grows by the arena there.
- Three concurrent 4K arenas allocate in one boot: three `session arena allocated` lines and no `session arena allocation refused`
  after them.
- `V4 mapping arena ... full-walk PASS` on every session, and `V9j3 native first-input` on every started session with no
  `first-error stage 30`.
- The regress row `video-arena-kva`, *kmem shared range use per live session <= 32 MiB*, is in `tooling/regress/checks.tsv` (ledger
  row 1, the aerial). With the aerial (direct 4K Main10) playing on pad1, `/usr/bin/log show --last boot` gives every arena line
  with `kernel-va-bytes` under 33,554,432 at `views 2`, and no `session arena allocation refused`. A session that copies out (VP9
  or AV1, or `machdep.piano_video_direct=0`) is not judged by the 32 MiB: its line names its RAW views. The row's healthy line is
  the host's form; no pad has printed it, so it is UNVERIFIED on the pad until a run does.

**Direct-output slot physical identity (2026-12-15).** `piano_video_native_output_arm` previously keyed direct RAW slots by `(surfaceID, bytes)`, so a VT pool that assigns a fresh `IOSurface` ID to recycled physical pages missed every frame: each frame took the fresh-install path (`createMappingInTask`, SMMU retarget, TLB sync, and full-plane `cleanToPoc` over an unpopulated kernel mapping, triggering one translation fault per page). `directKey` now fingerprints the destination's byte length and full physical page list instead of `surfaceID`, and reuse verifies the 4-page sample prefilter plus every page against the slot's installed SMMU level-3 leaves (`directTable`). Matching physical layouts reuse the slot's wired descriptor, kernel mapping and VPU leaves without re-mapping or re-cleaning in mode 2 (mode 1 still cleans on every arm), while any differing page (including interior pages whose 4 samples match) installs fresh; refusal, LRU eviction, busy-slot and restore paths are unchanged. Host-tested in `tests/direct_identity_reuse_host.py`; tablet lock-screen aerial verification (`machdep.piano_video_direct_state` installs vs reuses, CPU share and spindump) is pending.

**Direct-output RAW pool (2026-12-28).** The separate DPB/RAW pools left general layouts with four RAW slots, so a direct session had three destinations and a 12-surface aerial pool missed every frame (`installs 9653, reuses 3031` on pad1). A direct layout now asks for the whole `DirectSlots` registry (`stream::Raws`, slot 0 the arena's); `Layout::populate` sizes the surface-only pool from the 3582 MiB pixel window, keeping room for `kDirectConcurrent` sessions of that geometry (4K Main10 dpbCount 10: 30 RAW slots; 8K: 7-13), and `directSlotCount` no longer clamps to the firmware DPB count `psc.n`. The copy path keeps four RAW slots. Host: `tests/direct_aerial_slots_host.py` (three live 4K sessions, 12 surfaces each: 3 direct slots 900 installs/0 reuses; 29 direct slots 36 installs/864 reuses).

### 18. Encoder qualification

The native VideoToolbox encoder and its public VideoToolbox probes replace the boot-time encode worker. [E1 integration results](video-encode-e1.md) record the earlier proof.

### 19. Bounded VT AVC encoder

At level 6 with the VT service published and a successful boot reservation the
encoder inventory and dispatch are on. No argument is needed: `piano-video-enc`
and `piano-video-vt-enc` default to 1 (§6), and adding them with the value 1
changes nothing. With either switch off, `encs` version 6
reports an empty array and encoder requests are refused.

- Inventory publishes one `avc1` record with host ID
  `com.apple.videotoolbox.videoencoder.ave.avc` (why Apple's name: §21), rating 400, and a truthful
  `VTSupportedProfileArray`: the five admitted H.264 profiles (Baseline,
  Constrained Baseline, Main, High, Constrained High) at AutoLevel plus the
  level-specific names through 5.2 (33 entries, so VideoToolbox filters
  before selection). `esta` admits 128×128 through 4096×2160 (the coded
  geometry is the codec-aligned crop, which H.264 writes as frame cropping on
  the right and at the bottom; an odd side becomes the even one below it, as on
  a Mac; the sizing closure is the Linux
  `iris_vpu33_buf_size` restated as pure functions). Sizes beyond the 256 MiB
  backing's 1920×1080 envelope need the RAM16G wide reservation and return
  -12915, so VideoToolbox degrades to software for that session. Frame rate
  is the client's `ExpectedFrameRate` (1–60; non-integral hints run at the
  nearest integral rate). Linear video-range `420v` input. Average bitrate
  (100,000–40,000,000 bit/s) and keyframe interval (1–300) are set before
  hardware preparation; color primaries, matrix and transfer are unspecified.
  Per-frame options: Boolean `ForceKeyFrame`. Extra attachments are
  unsupported.
- The property contract maps the rate keys onto the HFI RC table:
  `ConstantBitRate` runs CBR (HFI stage 1, peak at the target, BIN re-sized
  by the closure; incompatible with `AverageBitRate`, which VT also refuses
  as a combination), `Quality` 0–1 runs CQ (`HFI_RC_CQ` with
  `HFI_PROP_QUALITY_MODE` 0–100), plain `AverageBitRate` runs VBR.
  `ProfileLevel` selects the profile/level tables (entropy follows the
  Linux rule: CABAC by default, Baseline profiles CAVLC).
- Prepare and implicit first-frame setup reserve the same Iris owner as
  decode. A held owner returns `kVTVideoEncoderNotAvailableNowErr` (-12915).
  Input copies use the owning task's IOSurface lookup, a wait for the GPU
  work that draws the surface, the read-only device lock, checked plane
  extents, a kernel map that is only read, and private padded RAW storage.
  Mixed write-back RAW is cleaned to PoC before ETB. Returned bitstream is
  invalidated before any CPU read.
- Encoded samples carry AVCC, inline `avcC`, original presentation time and
  duration, and dependency attachments. The framer validates the session's
  own profile/level/geometry (no fixed 1080p constants). `Eemt` queue
  entries fit the 16 KiB guest limit. The worker keeps pumping HFI through
  backpressure and retires each emitted frame on its final ACK.
- `ecfr` compares the inclusive cutoff in rational time with epoch ordering.
  When firmware progress requires a drain, Iris fences the submitted batch
  and resumes both ports in the same session. That batch may also complete
  frames beyond the cutoff. Invalidate settles accepted frame obligations
  before its status reply. Removal and client death join the worker and
  release the owner after a confirmed close or quarantine the core.

The scripted host coverage and arm64e build cover the checked implementation.
Sustained hardware throughput at 720p/1080p60/4K, CBR/CQ behavior, and the
application selection matrix still require runtime qualification.
[PianoVideo host runner](../../package/PianoVideo/tests/run-bringup-host.sh)

### 20. Experimental VT HEVC Main encoder

With the two encoder switches above, `piano-video-enc-hevc` (default 1, §6)
publishes `hvc1` in the version 6 inventory as
`com.apple.videotoolbox.videoencoder.ave.hevc`.

- The HEVC path admits 96×96 through 3840×2160 at the client's frame rate
  (1–60; non-integral hints run at the nearest integral rate), linear
  video-range `420v`, HEVC Main or Main-Still 8-bit, Main tier, level 5.0
  (the firmware default; VT names only AutoLevel strings), and the shared
  RC table (VBR/CBR/CQ per §19). It accepts `HEVC_Main_AutoLevel` and
  `HEVC_MainStill_AutoLevel` with a target bitrate of 100,000–25,000,000
  bit/s. HEVC, AVC and decode contend for the same Iris owner; sizes beyond
  1920×1080 need the RAM16G wide reservation (-12915 otherwise, so
  VideoToolbox degrades that session to software).
- With the HEVC encoder enabled, `machdep.piano_video_enc_10bit` defaults
  to 1 and the inventory advertises `HEVC_Main10_AutoLevel`. A new session
  requesting Main10 negotiates P010 input (`x420` at `Epba`) and sets
  `HFI_PROP_LUMA_CHROMA_BIT_DEPTH` to 10. HEVC sessions with no explicit
  ProfileLevel use 8-bit Main. Set the sysctl to 0 to disable Main10 for
  new sessions. The sizing closure carries the ten-bit variants of the
  Linux formulas. Device qualification of the vpu35_p4 10-bit raw
  configuration is pending. The HDR10 static SEI (mastering display +
  content light), HEIC stills (grid enable + thumbnail mode) and MV-HEVC
  (per-frame VIEW_ID) remain refused: their vendor property IDs are not in
  the mainline HFI header (RE-10BIT-HEIC-MVHEVC.md; a follow-up RE reads
  them from the vendor kernel module).
- Codec 4 uses codec-aligned coded dimensions (32-row LCUs; 1080p is
  1920×1088 with eight rows of bottom crop, so no standalone VPSS). The
  internal buffers come from the same pure sizing closure as AVC at the
  session's rate control and stage; the reference 1080p VBR stage-2
  allocations in bytes are BIN 21,661,184, COMV 458,752, NON_COMV 345,600,
  LINE 973,824, reconstruction 12,636,160 and ARP 204,800.
- The first output access unit must be an IDR with joined VPS, SPS and PPS.
  The generalized framer checks the session's profile/depth/level syntax,
  crop, limited range and timing at the session's frame rate. Color
  primaries, transfer and matrix are unspecified. Repeated parameter sets
  must match. Samples include inline `hvcC` (8- or 10-bit depth fields as
  parsed), four-byte NAL lengths, and the original guest timing.

Host coverage exercises the HFI script (per rate control), the sizing
closure against the Linux-derived tables through 4K/DCI, sample framing at
720p/1080p/4K and MainStill, and the VT lifecycle including the 10-bit
negotiation. The macOS host test also builds a CoreMedia sample from the
emitted format record and NAL data. Iris firmware output, stock 27.3 PV
reconstruction and application throughput require runtime qualification.

### 21. How a Mac app asks for an encoder (W-651)

GitHub #65 (UU Remote) and a probe on tablet 1 on 2027-01-02: an app that only requires a hardware encoder got ours, but three other ways
to ask failed. A Mac answers all of them (measured on an M5 Pro, macOS 27.2.1).

| The app asks | Before | Cause |
|---|---|---|
| `EnableLowLatencyRateControl` | create -12902 | VideoProcessing allows low latency only when the list of encoders has `com.apple.videotoolbox.videoencoder.ave.avc` or `.ave.hevc`, with or without `paravirtualized:` in front. Ours was listed under a name of our own |
| `EncoderID` = `...ave.avc` / `...ave.hevc` | create -12908 | the ID is compared whole. Apple's record of these names (AppleVideoEncoder.bundle) is valid only with Apple's encoder in the IORegistry, and VideoToolbox puts `paravirtualized:` in front of every name a host publishes |
| H.264 1400x934 | frame -12912 | our own check of the firmware's SPS allowed no cropping on the right and none at the bottom but 1080's. The firmware was right: coded 1408x944, cropped to the picture, as Linux asks it to |

Both sister projects met the first two before us; what follows takes over their way: the encoder's side from
[onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) (`28042d8d`), the property of the bus from the OPPO Pad Mini
project (`f4ff6db`). Files: `package/PianoVideo/UPSTREAM-low-latency-0102`.

**The names.** PianoVideo publishes Apple's two names (`vt/PianoVideoVTEncoderNames.h`), which appear as `paravirtualized:<name>`, as in Apple's
own virtual Macs. This opens the low latency gate.

**Apple's low latency encoder on ours.** `h264.rtvc` and `hevc.rtvc` are rate controls in software. They open a hardware encoder and decide
type, quantiser and reference pictures of every frame themselves.

- *Which encoder they open.* In a virtual Mac the `paravirtualized:` one, and VideoProcessing knows a virtual Mac by `compatible` of
  `/arm-io` beginning with `arm-io,vmapple`. Our device tree gives that node no `compatible`, so `publishGuestBus` sets `arm-io,vmapple` at
  run time, just before the VideoToolbox service appears, and only when the node has none. The device tree of the boot stays as it is.
- *What comes with every H.264 frame.* A map of quantisers, `UserQpMap`, 16 bytes for each macroblock: 130560 bytes at 1920x1080 (measured
  on a Mac; HEVC has none). We do not use it, but the other options are in the same property list. Our reader took lists of 16 KiB at most,
  so on tablet 1 (2027-01-03) every H.264 frame failed with -12902 while HEVC worked. The list now has only the message's own limit.
- *Who else reads it.* In the whole shared cache of macOS 27.2.1 only VideoProcessing has the string. Of the kexts only AppleVirtualPlatform
  has it, and it matches the whole string `arm-io,vmapple1`, which ours is not.
- *What our encoder does for it.* `EnableUserRefForFacetime` turns the firmware's rate control off (one key frame, then only what the app asks
  for). `UseLongTermReference` gives two long-term slots, `NumberOfTemporalLayers` up to two layers. Every frame brings its options:
  `SliceQP`, `UserFrameType`, `MarkCurrentFrameAsLTR`, `ReferenceL0`, and for HEVC the reference picture set. They go to the firmware as
  properties before the picture they belong to. With `AttachDPB` the sample carries `DecodedPictureBuffer`, the list of pictures the encoder
  holds; without it the rate control throws the sample away. A frame that names a picture the encoder no longer holds fails with -12902, and
  the rate control then asks for a key frame.
- *In the stream.* H.264 with two layers has a prefix NAL (type 14) before each slice. `avc1` has no place for it, so it is left out.

**PianoVideoEncoders.bundle** (`tooling/native/piano-video-encoders`, installed in `/Library/Video/Plug-Ins`, which VideoToolbox scans in every
process) leads the two names without the prefix, `ave.avc` and `ave.hevc`, to the same encoder. It encodes nothing. Both have rating -1:
VideoToolbox takes them only by name, so an app that asks for nothing special gets the encoder exactly as before.

- *Version 2.* Apple's AppleVideoEncoder.bundle has records with the same names and version 1, and its folder is read first. CoreMedia's
  registry puts a higher version in front and drops an equal one (`_figRegistryAddResultItem`, 27.3). Ours had version 1 at first and was
  never asked: -12908 on tablet 1, with no word in the log. `test-stage.py` compares the two.

- *Why it is accepted.* VideoToolbox takes an encoder bundle only when its signature satisfies `anchor apple` (or an Apple certificate).
  Security's rule for that is also true for code whose CDHash is in the trust cache (AMFI call 95; `reqinterp.cpp`, `inTrustCache`), and
  `stage.py` puts both slices there. A stock Mac ignores the bundle. The service's sandbox profile permits that call.

**Key frames an app asks for.** `kVTEncodeFrameOptionKey_ForceKeyFrame` is the string `EncoderForceKeyframe`. Our encoder looked for
`ForceKeyFrame` and so never saw the wish: a viewer who joined late or lost a packet waited for the next regular key frame. Corrected.

**Odd sizes.** A Mac's encoder asks for pictures of the size the app named, 1401x935, and codes the even one below it, 1400x934 (measured).
Ours asked for 1400x934, got the app's picture of 1401x935 anyway, and refused it with -12902. It now asks as a Mac's does and leaves out the
last column and row.

**What was refused.** `machdep.piano_video_vt_state` has one line for each kind of refusal, and none when there was none:
`encoder-refused <message> <setting or cause> status <code> count <n> pid <pid>`. The message is the one between VideoToolbox and the driver:
`eset` a property set, `ecop` one read, `efrm` a frame (its options, its references or its picture), `+enc` and `esta` the start.
`vtenc-probe --asks` prints these lines when an ask fails.

**What is not there.** More than two long-term pictures or layers. Sizes below 128x128 (H.264) and 96x96 (HEVC) go to the software encoder; a
Mac's hardware takes 64x64. The OPPO project appends a filler NAL of 1024 bytes to each picture, because its rate control refused samples
with -12703 without it; OnePlus needs none, and neither do we until a tablet shows it.

**Evidence.** On a Mac with "running in a guest" answered yes and our names in the list, -12902, -12908 and the order of the bundle's
arguments came back; the bundle built from this source was loaded there with 27.3's scan option. Low latency over our encoder is proven by the
sister projects on their tablets (by their own account) and by host tests here: the kernel side gets the option lists of a low latency session
and answers with the samples and the list of pictures. Apple's rate control was also run on a Mac with our reader of its options, our choice
of references and our list of pictures put in place of its encoder's: 120 of 120 frames with H.264 and HEVC, with one layer and with two;
with the limit of 16 KiB put back, every H.264 frame failed with the tablet's error. On tablet 1 (2027-01-03, v1.3.12-rc8) the plain
questions, 1400x934, key frames and HEVC low latency passed. **H.264 low latency, Apple's names and odd sizes are pending on a tablet.**

**Tablet row.** `vtenc-probe --asks` asks in 28 ways, four frames each with the third asked for as a key frame, and prints
`VTENC result PASS` only when every one gets a Mac's answer: the encoder, the size, all four frames, key frames exactly at one and three.

**What can be lost until a restart.** `machdep.piano_video_vt_state` and the kernel log tell them apart:

- *The encoder itself.* After a video core that could not be stopped, or a quarantined session, admission ends until the next boot: the list is
  empty in every process started later.
- *The list in a process.* VideoToolbox reads it once per process. An app that looked while the list was empty (early in the boot, or a core
  being restarted) has no hardware encoder until that app starts again; the system need not be restarted.
- *Not lost:* `encoder-held` counts sessions that are running and is given back when each closes, also when the app dies. `encoder-parked-aerial`
  counts moving wallpapers stopped to make room; they return by themselves.

### 22. HEVC the chip has no mode for: 4:4:4 (W-668)

Screen Sharing's "High Performance" mode to a newer Mac showed a black window (GitHub #71). That Mac sends HEVC Main 4:4:4. The chip decodes
4:2:0 only, so PianoVideo answers -12910, and the viewer allows no software decoder (`RequireHardwareAcceleratedVideoDecoder`).

**Nobody asks first.** AVConference offers 4:4:4 on every Mac with an Apple chip: `-[VCHardwareSettingsMac isAppleSiliconMac]` is a constant,
and so is the list of pixel formats behind it (27.3.1). It looks at no list of decoders and no capability, so there is no answer of ours that
would make the other Mac send 4:2:0. `VTIsHardwareDecodeSupported` and the capabilities of our HEVC decoder were true before and are unchanged.

**What happens now.** When a decoder refuses a stream, `VTDecompressionSessionCreate` takes the next one of its list. For "hardware required" the
list had one HEVC decoder. It has a second now, rating -1, so it comes after ours and after Apple's software decoder:

1. PianoVideo publishes it next to its own (`softwareHevcEntry`, `vt/PianoVideoVTContract.h`). Its capabilities say what it is: 4:4:4, not
   hardware.
2. The same name belongs to PianoVideoEncoders.bundle (section 21), in version 2, which goes before the record from the driver.
3. VideoToolbox has the bundle's decoder run in Apple's decoder service (`VTDecoderXPCService`). `PianoVideoDecoderCreate` hands back Apple's
   own software decoder (`com.apple.videotoolbox.videodecoder.hevc.vcp`).

**A program has to see the bundle.** A decoder that VideoToolbox knows only from the driver's list runs in the asking program, always:
`vtRegisterVideoDecoderWithSpecificationArgumentWithInfoKeysAndValues` gives each of them `AllowSandboxedDecode` = false, whatever the driver
says. Then the second request ends in the driver too, which refuses it as it refused the first. That is what v1.3.12-rc11 did in
`avconferenced` (Screen Sharing, FaceTime): its sandbox may not read `/Library/Video/Plug-Ins`. VideoToolbox searches one other folder,
`/System/Library/Video/Plug-Ins`, and every sandbox may read `/System`. So the kernel shows the first folder over the second, before launchd
starts: a read-only union view like the graphics driver's (k27 0249, with `sheng-gpu-addon=1` and only when the bundle is installed). Apple's
own plug-ins stay visible. At the start the kernel prints `piano-video-plugins: stage 5 status 0`; 5 means that both are there. Files changed
under the view are certain to show after a restart.

Two things change with it. Apple's encoder names of section 21 now also work in programs with a sandbox (-12908 before). And VideoToolbox
checks a decoder from `/Library` against the trust cache before it lists it, but not one from `/System`: a decoder that someone with root
rights put in `/Library/Video/Plug-Ins` is listed without that check. What may be loaded as code is still decided by the kernel.

A link in place of the folder would do the same without a new kernel, but the installers up to v1.3.12 refuse a linked folder, so a return to
an earlier version would stop half-way.

4:2:0 stays on the chip, which is always asked first. The second decoder takes whatever HEVC the chip refuses: 4:4:4, 4:2:2, or 4:2:0 at a
moment when no video core is free. A program that insisted on hardware got an error for these. A program that did not insist gets Apple's software
decoder as before.

**What it costs.** 3840x2160 at 60 in 4:4:4, as four strips of 3840x544 at 68 Mbit/s: 1.6 processor cores of an M5 Pro, and 1.0 to 1.3 ms a strip at
full speed, where 4.17 ms is enough (measured with Apple's software decoder). On tablet 1 it is 3.2 of its eight cores, without a lost picture.
A 4:4:4 picture costs power and warmth that a 4:2:0 picture does not.

**The green strip.** With 4:2:0 and four strips, the bottom quarter stayed green. The decoder is not the cause. VideoProcessing copies the strips
into one picture of 2160 rows, and the fourth ends at row 2176. An Apple GPU writes the part that lies inside; our Metal driver refused the whole
copy (read from its source). That belongs to DirectMetal and reaches a tablet with its next pack.

**Evidence.** On a Mac whose hardware decoder was kept from the test program, with the bundle loaded from `/Library/Video/Plug-Ins`' place in
VideoToolbox's search: "hardware required" gave -12913 without the record and 60 of 60 pictures with it, also through VideoProcessing's own
session, which Screen Sharing uses. `hevc_software_host` decodes a 3840x544 tile of each kind and checks the pixels;
`vt_cancel_host` and `test-stage.py` check the two records, `tooling/k27/test-video-plugins-view.py` the view.

On tablet 1 with v1.3.12-rc11: a program without a sandbox that insists on hardware decoded 2400 of 2400 pictures. In `avconferenced`'s sandbox
it got -12910, and the driver's log named the program itself, not the service, as the one that asked. With the folder's name exchanged in the
test program for one with Apple's 20 plug-ins and ours, the same program in the same sandbox got its picture, 4:2:0 stayed on the chip, and the
list kept its 44 decoders; with an empty folder it failed as before. CoreFoundation's bundle search found Apple's bundles and ours in the
existing view over `/System/Library/Extensions` from inside that sandbox. **The view itself is pending on a tablet.**
