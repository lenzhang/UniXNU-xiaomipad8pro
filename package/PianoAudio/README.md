# PianoAudio

The speakers and microphones of piano for native macOS 27: four FourSemi FS19xx smart amplifiers on the I2C hub's SE0
(`i2c@980000`, 0x34-0x37) fed by the LPAIF secondary TDM interface (gpio121-124), DMICs on the LPASS VA macro, all streamed
through the audio DSP's AudioReach graph manager (GPR on the GLINK channel `adsp_apps`). PianoPower owns the DSP; PianoAudio is a
client of it (`package/include/PianoAdspContract.h`) and never starts, stops or restarts it or votes its rails.

- `piano-audio=1`: a read-only survey: the main TLMM's configuration and level of the fourteen audio pins (bus, the amplifiers'
  reset and interrupt lines, the TDM pins) and the apps SMMU's stream-match entries of the DSP's PCM streams 0x1001/0x1041 (global
  page only). Every MMIO access is a load.
- `piano-audio=2` registers `adsp_apps` and asks APM for the audio framework state on the selected GPR ports.
  The live driver waits for SPF readiness across channel changes.
- `piano-audio=3`: also the macOS devices "Speaker" and "Mic" (IOAudio2Devices, the VM-era audio kext's shape) on the null transport: their
  own clock, silence both ways, nothing reaches the hardware.
- `piano-audio=4`: also the LPASS clocks, the DSP's resources: the TDM bit clock, the VA macro's votes and mclk requested and
  released through PRM; the VA macro's identity and the LPI DMIC pins loaded while they hold.
- `piano-audio=5`: also the amplifiers: GENI hub SE0 at 400 kHz, resets released, DEVID x 4, the owner's stock preset through the shared
  firmware loader's pin `PianoAudio/fs19xx.fsm` (a RAM image's addon, or the ESP's `EFI/UniXNU/firmware/PianoAudio/fs19xx.fsm`; then
  `build-esp.py --audio-preset`'s `EFI/UniXNU/piano-fs19xx.fsm`), configured powered down and muted, held in reset at the end. Runs
  alone without the DSP.
- `piano-audio=6`: also the speaker graphs with a silent stream (the amplifiers stay down) and the microphone graphs opened and
  closed: the TDM pins, the SMMU bypass of the PCM streams, the buffers in the audio slice of `package/include/PianoDspMemory.h`.
- `piano-audio=7` with `piano-audio-tone=1`: also the tone walk, one speaker at a time (1 kHz, -20 dBFS, 600 ms each, gain 160, a 5 s
  watchdog; attended). Without `piano-audio-tone=1` nothing is powered up below level 8.
- `piano-audio=8` prepares local amplifiers, TDM pins and DMA. Only the explicit tone walk also runs the diagnostic plans.
  The Speaker opens its graph on StartIO. Gain is 160 with full scale at -20 dBFS.
- `piano-audio=9` enables the daily speaker settings, including master volume and mute. The FS19xx gain limit is 231 on
  passthrough and 243 only with the FourSemi protection pair running.
- `piano-audio=10` also enables microphone capture through Piano's DMIC routes.

The built-in IOAudio2 devices each expose one read-only source alongside volume and mute. Four silent 480-frame
WRITE_DONE completions establish the speaker clock. Subsequent completions pull and clear periods of the mapped
stereo ring. Muting preserves that clock. Each 7,680-frame wrap updates the zero timestamp from the minimum observed
offset. Capture retains its own ring and clock.

The owner serializes graph commands and unwinds each plan in reverse. A full inbox counts and drops the excess packet.
An unconfirmed close leaves the plan and map handle for cleanup on the next open. After channel loss the owner resets the
amplifiers, abandons the lost DSP's clocks and waits for a new channel and SPF response before reusing DMA. A new session
reprobes the four slots before resuming requested streams. A latched electrical fault still keeps its slot in reset.
The focused host replay in a composed tree is `nice -n 19 bash package/PianoAudio/tests/n49-host.sh`.

See [the driver guide](../../docs/drivers/audio.md) for hardware details, bring-up results and installed-profile release coverage.

| File | What |
|---|---|
| `PianoAudio.cpp` | the IOService on IOPlatformExpertDevice; the boot arguments, the survey thread and its log lines, the level dispatch |
| `AudioSurvey.h`, `AudioHw.h` | level 1: what it reads (no store in the file), the decoders and verdicts; the facts with their sources |
| `PianoGpr.{h,c}` | the GPR packet codec and the APM readiness probe (UniXNU-sheng's, renamed) |
| `PianoAudioReach.{h,c}` | piano's APM/PRM packets: the TDM speaker graphs, the VA capture graphs, PRM clocks, map/write/read, answers (from sheng's) |
| `AudioSequence.{h,c}` | one DSP command at a time with its answer checked, the reverse unwind; the speaker, PRM and microphone plans; the period pump |
| `AudioDspLink.{h,c}`, `AudioDsp.cpp` | level 2: the guard on PianoPower's health, the receive inbox, the readiness exchange, the GPR port sets; the levels loop |
| `AudioSession.{h,c}` | levels 4-7 as one state machine over the pieces (the rules of `audio.md` §10.1-10.2 as code); `keep` hands the hardware to levels 8-10 |
| `AudioLive.{h,c}` | levels 8-10: the devices' rings and flags, the speaker and mic paths over two sequencers, one command at a time, the drift controller, the master volume |
| `AudioVa.{h,c}` | level 10: the VA macro's DMIC path and the LPI DMIC pins as register values |
| `Fs19xx.{h,c}` | the amplifiers: registers, probe, the `fs19xx.fsm` container (read at run time, never committed), the safety filter, the power sequences, status |
| `AudioAmps.{h,c}` | the four amplifiers, each on its own: reset, the preset's verdict, the test gain, the way down, loss and recovery, the `machdep.piano_audio_amps` line |
| `AudioPreset.{h,c}`, `FatVolume.{h,c}` | the preset read from the ESP (FatVolume: PianoPower's, copied) |
| `AudioSha256.{h,c}` | the stock preset's published size and digest |
| `AudioSafety.{h,c}` | the output chain (slots, DC blocker, gain <= 0 dB, peak limiter, fades, ceiling <= -1 dBFS), the test tone, the walk, the stream guard, the PCM ring |
| `AudioPins.h`, `AudioBoard.{h,cpp}` | the pin values (TDM, reset lines, the bus) and the LPASS loads; the kext's hardware for levels 4-6 |
| `GeniI2c.h` | amplifier bus clocks, FIFO commands and ACK handling on hub SE0 |
| `SmmuStream.h` | the SMMU bypass of a stream, copied from PianoDwc3 |
| `AudioDataSource.h`, `AudioPeriod.h` | fixed selector dictionaries; playback timestamps, their slow correction and the catch-up after a long stall |
| `AudioPcm.{h,c}`, `PianoAudioDevice.cpp` | the PCM transport interface and the null transport (the dsp transport is in `AudioDsp.cpp`); the IOAudio2Device classes (provenance: `UPSTREAM`) |
| `tests/` | `audio_host.cpp`, `gpr_host.c`, `audioreach_host.c`, `sequence_host.c`, `fs19xx_host.c`, `amps_host.c`, `amp_bus_host.cpp`, `pcm_host.c`, `dsplink_host.c`, `session_host.c`, `live_host.c`, `va_host.c`, `preset_host.c`; `synthetic_fsm.h` (a made-up preset container) |

Build: `tooling/k27/build-native-piano-audio.sh` (all host tests, the copies checked against their originals, the objects, the import
check, `check-audio2-family.py`). PianoAudio follows PianoA830 (GCC lock and RPMh), PianoPower and NativeUfs
in `configs/k27-native-kexts.txt`. Its descriptor names all three libraries. The build pins the stock preset by size and SHA-256
and stages the owner's copy in the ignored `out/firmware/`. See `UPSTREAM`, `LICENSE` and `NOTICE.full-audio-1227.md` for sources and licences.

## Amplifier bus

The Linux boot DT selects hub SE0 on GPIO64/65 with 2.2 kΩ pull-ups and 2 mA drive. At level 5 the driver requests the
interconnect and GCC clocks, checks for resident I2C firmware and programs the FIFO before releasing the amplifiers.
Each write occupies one TX word. A register read holds the bus across a register write and repeated START.
The engine generates SCL while the audio owner polls for completion. The register retry policy stays in Fs19xx and AudioAmps.

The levels log and `sysctl machdep.piano_audio_amps` report per-boot transfers, errors, no-acks and `reset N/T`.
A combined read counts once. Every repeat counts separately. N counts NACKs among T transfers in the soft-reset window
(I2CR reaching its final byte and the immediate PWRCTRL read). Those transfers remain in the raw totals.
Compare the startup log with the sysctl after first playback. See `docs/drivers/audio.md` §8.5 for qualification.

## Reversible system sleep (host verified; tablet acceptance pending)

`piano-audio-sleep=1` opts level 8–10 into one PianoAudio power-tree owner.
A CPU assertion blocks sleep until the live hardware and the enabled k27 0064
cancellation interface are ready. Each off request parks existing HAL readers,
keeps their client intent and controls, fades/drains periods, and waits for the
normal graph STOP/UNMAP/plan-owned clock release. Powered-down muted amplifiers
keep their configuration. The same owner zeros the now-unmapped buffers and
parks; it does not reset or restart the shared ADSP, or alter shared LPASS votes.
On wake it remuxes pins, clears stale FIFO/sound state, rebuilds fresh plans on
demand with generation tokens, and reanchors existing HAL status pages with a
new seed. No HAL device, UID, control, user client or mapping is recreated.

The 8-second drain budget includes charger quiet. An unresolved command, undo
error, unhealthy DSP, or reader barrier failure cancels sleep and holds the CPU
assertion. Uncertain DMA backing is retained; an unacknowledged MEM_MAP is never
aborted just to claim park. That failed boot does not claim successful rearm.
Initial on, off-before-on and repeated PM state requests are idempotent.

`machdep.piano_audio_ledger` is a read-only, bounded 128-event speaker ledger.
It records IO epoch boundaries, short reads/skips/slips and park/rearm, with
exact missing frames and last producer, HAL, pump and monitor context. Refills
only publish atomic memory words; the reader formats CSV outside that path.
The header reports overwritten events, concurrent slot overwrite returns EAGAIN,
and producer context unavailable during publication uses `producer_late_us=4294967295`.
No PCM is recorded. Times ending in `_ms` share the tick's mach-absolute domain;
`hal_host` is mach ticks. `slip` is signed two's complement in the unsigned CSV.
A software short read is not a DSP hardware empty indication. Existing counters,
FIFO geometry, timing, gain and mic algorithms remain unchanged.

Host tests exercise three duplex sleep cycles, quiet overlap, ordered undo,
control retention, a pending MAP reply, lost MAP retaining ownership, ledger
wrap, and existing HAL/FIFO/safety cases. The tablet must still prove actual
s2idle entry, timer wake and acoustic output after each wake.

## Live microphone noise suppression

Level 10 defaults to `piano-audio-mic-quad=0 piano-audio-mic-ns=1` and requests LPASS ADSP Endfire on the DMIC0/DMIC2 pair. Set `piano-audio-mic-ns=0` for direct capture. Build with the [private calibration and audio runtime pack](../../tooling/audio/README.md#private-endfire-calibration). The graph and models use `AUDIO_DMA_MIC_NS_PARAM` separately from the speaker protection area.

`machdep.piano_audio_mic_ns` selects direct capture with CPU suppression on the virtual input (0), preferred Fluence (1), or direct capture with both suppressors bypassed (2). Read `machdep.piano_audio_mic_ns_active` for the applied hardware state and `machdep.piano_audio_mic_ns_state` for loader progress and the last failure. Missing calibration, quad capture and a cleanly unwound DSP refusal leave direct capture available. A new request clears the refusal latch. The owner never reuses a mapping with unresolved DSP ownership.

See [PianoMicNS](../PianoMicNS/README.md#live-comparison) for live switching, telemetry and the matching HAL bundle.
