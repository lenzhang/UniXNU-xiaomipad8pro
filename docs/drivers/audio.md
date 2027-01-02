# Audio: four FS19xx speakers on TDM, DMICs on the VA macro, through the ADSP's AudioReach: PianoAudio

## Daily status (2026-11-27)

- **Speakers.** The installed v13.1y12q daily profile carries working playback, volume and mute, with DSP speaker
  protection at gain **243** and stock Dolby **Movie** processing. Audible playback was verified on installed v13.1u
  on November 21. The November 27 read-only v13.1y12q baseline confirmed timing profile 0
  (`ring7680/period240/zero7680/ioring7680`), output safety offset 480 and input latency 2640. Speaker protection
  (`piano_audio_spk=3`) and MiPlay (`piano_audio_miplay=1`) both reported `ready=1` and `gain=243`. GLINK reported
  `owner_consistent=1` and `tx_blocked=0`. The recording-during-playback stutter was fixed on the installed line on
  November 21. The active concurrent playback and recording ledger is pending.
  [November 27 duplex baseline](../results-2026-11-27.md#audio-duplex-baseline) · [Duplex analysis](audio-duplex.md)
- **Microphone.** The daily line exposes the raw **Mic** as the default input and a CPU RNNoise **Mic (noise reduced)**
  device. Both devices were verified on installed v13.1y12l on November 26. The noise-reduction recording test ran on RAM
  `mic-ns4b` on November 23. **RAM qualification on `y12t-obs1` (2026-11-27)** passed the unattended AVFoundation
  app check with the calibrated −36 dBFS stimulus. It captured **1002.09 Hz** with zero clipped samples and 22.21 dB
  SNR and SINAD, resolving the clipping at −18 dBFS on `v131y12t-qual1`. The C920 acoustic playback check passed at
  18.09 dB SNR and 39.48 dB above the quiet control. Hands-on QuickTime and Voice Memos recording and playback on
  the installed system remain open.
  [November 27 mic RAM results](../results-2026-11-27.md#calibrated-microphone-and-c920-playback) · [Mic check](../tools/mic-check.md)

[November 26 installed checks](../results-2026-11-26.md#install) · [Support status](../STATUS.md) · [Hardware backlog](../BACKLOG-hardware.md)

## Host lifecycle audit (2026-11-28)

The host model used the following daily profile.

```text
piano-audio=10 piano-audio-ceiling=1 piano-audio-idle=15000 piano-audio-sleep=1
piano-audio-mic-route=4 piano-audio-spk=3 piano-audio-gain=243 piano-audio-miplay=1
```

| Path | Finding and fix |
| --- | --- |
| HAL I/O and sleep | A StopIO or close from one connection could stop the other connections on the same device. A StartIO waiting for the stop could race transport shutdown. The device lock now orders per-connection I/O leases and keeps starts behind the last stop until the engine exits and the transport is stopped. PM can park running readers or wait for a reader already exiting. Wake reanchors the existing ring with a fresh seed and clears its per-epoch diagnostics. The 48 kHz host clock advances monotonically within each seed. Startup and short capture reads produce silence for the missing frames at the scheduled positions. DSP timestamps are diagnostic fields. |
| Speaker idle and controls | A control could race another registry or selector write, and the published initial volume could disagree with an explicit boot volume. Updates and notifications are serialized and the initial value comes from the transport's boot setting. The worker rechecks demand after the amplifier unmute and checks for new PCM promptly after teardown. The daily-profile test scrubs mute and volume across 15-second idle and duplex sleep, checks all four gains, and checks that the ceiling and requested protected MIPLAY graph are restored. Idle speaker teardown leaves a running Mic's votes and map in place. |
| Capture and abrupt client exit | Warm reopen could consume the preceding client's FIFO backlog, and DSP graph start used to reset the HAL reader's cursor. The HAL owns FIFO discards and primes on each new capture boundary. A closed HAL input stops receiving PCM while a warm graph or a tap may still run. Cancelling a capture start lets the submitted command complete before graph and VA cleanup. The noise-reduced plug-in releases a client's tap hold on removal, handles repeated StartIO and StopIO idempotently, and yields silence if I/O overlaps teardown. |
| AudioReach recovery | The protection monitor could wait forever for a missing reply during stop. A persistent GLINK enqueue refusal could also block both paths. Enqueue and reply waits now expire separately, and the worker services timers after a bounded receive batch. A late period completion from a retired graph is ignored even when the DSP reuses the same handle and slot. An earlier recoverable timeout permits later sleep once the current resources are released. |
| Ownership and failure | A lost MEM_MAP handle or unconfirmed UNMAP retains the affected DMA backing and prevents graph fallback from reusing it. An uncertain shared VA vote prevents microphone reacquisition. A PianoPower link or charger-domain generation change stops DSP traffic, closes delivery, and holds the amps in reset. The current client contract observes charger PDR and link health. Audio-domain-only restarts surface as GPR faults or command timeouts. A stalled drain cancels sleep within the existing eight-second budget. PianoPower owns the shared ADSP and its rail votes. PianoAudio releases the PRM resources requested by each acknowledged plan. |

Movie selection is in the pinned blob. The existing extractor's `--profile Movie` output
matched the supplied Movie blob and the staged `spk-dolby.bin` byte for byte. The
arm64e object's embedded pin records matched all four staged files. The driver
loads the same calibration on each clean protected restart, with gain 243
available during protection and a 231 cap on passthrough. Existing per-boot
fallback policy applies after a DSP refusal.

## Fix-image gate

**HOLD under OWNER-1037.** Host validation covers the source, simulated DSP
transport, generated objects, and firmware pins. A future attended RAM session
must qualify actual idle power-down and timer wake during playback, capture, and
duplex operation, with mute and volume changes before and after wake. Check
QuickTime and Voice Memos through start, abrupt exit, and reopen, then compare
acoustic output, microphone continuity, all four amp readbacks, Movie graph
restoration, and DSP clock and map release. Hardware acceptance and deployment
are pending owner authorization.

- The PianoAudio runner uses ASan, UBSan and `-Wall -Wextra -Werror` for all suites, including the capture FIFO and duplex timing replays, threaded GLINK stress, and FAT32 preset load.
- The arm64e build uses the 27.3 native kernel for import resolution and the 27.3 mac17j collection base for the IOAudio2Family vtable and superclass check.
- Host integration checks cover the signed arm64e PianoMicNS bundle, noise-reduced plug-in I/O and lifecycle stress, control capture and microphone boundary helpers, and the shared firmware loader and calibration extractors.
- **2026-12-10 sleep readiness and level 6 status polling.** A terminal startup refusal releases the CPU readiness assertion once the owner has unwound and cleaned up. The PM callback acknowledges later requests without waiting for an owner. A live graph that refused startup can also park once its unwind completed. An unresolved DSP map retains its backing. (The poll's own rules changed on 2026-12-27, next entry.)
- **2026-12-27, historical GPIO implementation before GENI.** One missed amplifier answer no longer costs the boot its sound (host-tested). Tablet 1 lost speaker and Mic for a whole boot because level 6's status poll read one amplifier twice, 5 ms apart, and got no answer. Two causes, one change. The bus: `AudioBoard.cpp` `wr32` now ends in `dsb sy` like the keyboard and backlight drivers, and `BitI2c.h` moves SDA half a half-bit after SCL's falling edge (as Linux's `i2c-algo-bit`), so an edge order the amplifier can read as a START or STOP does not occur; the bit time is unchanged. The two pins also stay on their pull-ups from before the amplifiers leave reset, as Linux's `hub_i2c0_data_clk` does. They used to be given back unbiased after each burst, and the board has no pull-ups: both lines sank low between bursts, with all four amplifiers listening. The life cycle (`AudioAmps.c`): each amplifier stands alone. A failed transfer is taken again up to 3 times, 5 ms apart; an amplifier that still does not answer is held in reset and the others go on. It is brought up again (reset, probe, preset, read-back) at the next start of the speaker device and on a timer from 2 s doubling to 64 s, only while the speaker path is down and the Mic idle. An electrical fault in STATUS keeps an amplifier off for the boot. A slot without a started amplifier gets zeros; with fewer than four the speaker uses the passthrough graph (cap 231). Levels 5 and 6 keep what works, and the Mic no longer depends on the amplifiers. `sysctl machdep.piano_audio_amps` and the ioreg property `piano-audio-amps` show it: `usable 0xf lost 0x0 fault 0x0 boot tl:ok tr:ok bl:ok br:ok retries N losses N recoveries R/A last-loss none reset-errors N starts N failed N misses/transfers tl:M/T tr:M/T bl:M/T br:M/T bus transfers N errors N line-recoveries N`. `starts` and `failed` count the live path's power-ups; `misses` leaves out the unanswered transfers every bring-up has (soft reset, the first DEVID polls), so a healthy boot has `usable 0xf`, `losses 0`, `failed 0` and four zeros; `bus errors` counts them all. With `usable 0x0` the Speaker device is still published: this line is the truthful state. Tablet gate: cold boots with that line read after each, see the row "sound alive".
- **2026-12-27 W-248 follow-up.** Both tablets lost transfers. The older logs include an unanswered preset write and a power
  reading that changed after a successful configuration. The driver now reads back power, mute, gain, clock, speaker coefficient
  and known routing fields. A different value repeats the write. A missing answer to the verification repeats the read. The
  self-clearing reset request is checked by its outcome. OTP access keys and opaque preset commands only have an ACK check.
  A failed slot gets a separate bring-up at boot. During a muted start, it gets one local shutdown and power-up replay while
  its peers stay muted. Each new playback epoch allows one immediate recovery per lost slot when the graphs are down and the mic
  is idle. Confirmed electrical faults stay latched. No boot argument is needed.
  The amplifier line now inserts `tries/recoveries/final-failures/mismatches` with four slash-separated counts per slot before
  `misses/transfers`. Tries count configuration and power-up attempts including replays. Recoveries count successful retries
  of those operations, unmute or a level 6 power correction. Final failures count slot losses and exhausted recovery attempts,
  including losses repaired later. Mismatches count answered comparisons that differed. A mismatch can occur without any bus error.
  The former GPIO wire model took 37.2 ms to power up with the strong pull-up and 43.4 ms with a weak pull-up, over the previous
  35 ms target. Each owner pass still performs at most one transfer. Check first playback and duplex timing on both tablets.
- **2026-12-27 GENI amplifier bus.** Level 5 and playback now use the same 400 kHz hardware controller as the Ubuntu boot DT.
  The s97 register checks and repeats remain in place. See §8.5 for raw and reset-window NACK counts. Tablet qualification is pending.
- **Stage 1 buffered playback.** `piano-audio-lpi=1` enables a 52-period speaker queue and a drain timer with a 200 ms reserve. The queue uses a separate region within the audio carveout. Playback-only owner waits can reach 320 ms between refills, subject to amplifier status and protection deadlines. StopIO, an output epoch change, mute, zero volume and system sleep wake the owner to mute and retire the old stream. Nonzero digital volume changes apply as newly submitted PCM reaches the output. Capture retains its short service interval. Host coverage includes protected playback and duplex transitions. Tablet idle power, timer wake and xrun qualification remain open.
- **2026-12-10: level 5's boot path takes a transient bus error within a budget (host-tested; the pad gate is open).** An FS19xx answers DEVID and then gets no acknowledge on its next transaction, or on one write of its preset, while it flaps out of reset: pad2 failed level 5 on 7 of 19 boots 2026-12-08..10 (one REVID read, "not all four amplifiers answered"; six preset writes, "configuring an amplifier failed"; the same image passed on its next boot), pad1 0 of 17, and such a boot has no speakers. `Fs19xx.c`: REVID is polled like DEVID (every 5 ms, up to 100 ms), and the preset's reads and writes (the speaker coefficient, each unit's write, its read-modify-write read, a wait's read) take a failed transfer again at most 3 times, 10 ms apart. Fail-closed: a budget spent is the failure one transfer was (the amplifier absent, or its configure failed: since 2026-12-27 only that amplifier is held in reset), and an amplifier that stays silent is not rescued. Every try is one transfer of the bus, so `bus software I2C (N transfers, N errors)` counts it: the error count of a passing boot may stay. The live path (start, mute, gain, shutdown, status) is untouched. Host guard: `tests/fs19xx_host.c` `testBootRetry` (the transient and the spent budget at each retried operation, every try counted, nothing written past a spent one). Pad gate (pad2): at least 10 RAM boots and the installed system's boots, each `level 5: passed`.
- **2026-12-10: level 5's read-back after the configure takes a transient bus error within a budget too, and a spent budget configures the amplifier once more (host-tested; the pad gate is open).** The third shape, on the image with the retry above (pad2, KC S32, 11:17): all four amplifiers probed and configured, then the top left one did not answer its status reads: `level 5 FAILED: a status read failed; all four held in reset`, no speakers that boot (`bus software I2C (330 transfers, 7 errors)`), while the same image passed at 13:05. `Fs19xx.c` `fs19xx_read_status`: the first status read after `fs19xx_configure` takes each of the six registers again at most 3 times, 10 ms apart (the preset's budget, every try counted); a budget spent is not the verdict at once: the amplifier comes up again on its reset line (asserted 10 ms, released, 5 ms: `audio_amps_probe`'s own sequence for that one amplifier, driven through the bus owner's `Fs19xxBus` `reset_line`; a soft reset is a request over the I2C interface that stayed silent and cannot stand in for it), is probed and configured once more (its second and last configure) and read again the same way; not answering then, or with no reset line to drive, it is Failed and level 5 holds it in reset (all four, before 2026-12-27). No start before the read-back: `fs19xx_start_prepare` refuses an amplifier that is still unchecked (nothing of the start is written; Failed, as a failed start leaves it) where it used to clear the mark. On the tablet every retry is one line of its own whatever the boot's error count (the `bus: ... no ack` lines stop after eight errors; this one does not): `retry: 0x35 read of register 0x00 unanswered: taken again in 10 ms (try 1 of 3, the status read-back)`, the same for a preset read or write, and `retry: 0x35: the status read-back spent its budget: reset line 10 ms, probe, configure again`; at most 32 lines per step, then one closing line. `bus software I2C (N transfers, N errors)` is up by the tries (an amplifier brought up again: 74 transfers more on the stock preset). Host guard: `tests/fs19xx_host.c` `testReadBack` (each register's transient, pad2's three-of-six shape, the budget spent and answered, spent twice, the amplifier gone, the probe silent, the second configure's write silent), `testRecovery` (the I2C interface lost: only the reset line brings it back, with the group's timings; a line that cannot be driven, none at all, a reset that never completes), `testUncheckedStart` (no start before the read-back), `testNotes` (one line per retry, past eight bus errors, bounded); `tests/amps_host.c` the same through the group (one slot recovered on its own line, a start before the read-back refused). Pad gate (pad2): as above, each boot `level 5: passed`, each retry a `retry:` line.

## Historical audio bring-up

The level ladder, DSP and amplifier notes, and later experiments below record the test state at the time of each run.

Status, 2026-11-12: `package/PianoAudio` levels 1-10 are built, host-tested and linked into the native KC, each inert below its
level and all of it inert without `piano-audio`. **On the tablet** (11-12 queue): level 1's survey passed (audio1), level 3 published
Speaker and Mic as IOAudio2Devices on the null transport (audio3), and level 2 reached `APM ready (status 1) after 1 queries from
port 0x1 (set 0, Ubuntu), 22 ms after the first` with PianoPower's lines unchanged (au2, §8.8); levels 4-10 have not run yet. Level 1 is
the read-only survey, level 2 the DSP link, level 3 the macOS devices on a null transport, level 4 the LPASS clocks through the DSP's
resource manager (PRM), level 5 the four amplifiers (GENI SE0, the owner's stock preset, configured powered down and muted),
level 6 the speaker graphs with a silent stream and the microphone graphs opened and closed, level 7 the tone walk behind an explicit
`piano-audio-tone=1`. New on 11-12 (§8.9): **level 8** the macOS Speaker on the DSP (the speaker plan comes up with the first sound and
goes down after 3 s without one; gain 160 and full scale at -20 dBFS), **level 9** the daily level (gain up to 231, full scale up to
-1 dBFS, the kernel's master volume and mute), **level 10** the Mic (the capture plan with the VA macro's DMIC path); and the preset is
now a pin of the shared firmware loader, so a RAM image carries it in its addon and no ESP write is needed (§10.3). See §8.8 for the release coverage.

### 1. Purpose and gate

Speakers and microphones for native macOS. Gates no login milestone (plan §4(d).6: "Wi-Fi, Bluetooth, audio, sensors, later");
it is the last piece of a tablet that can replace Ubuntu for media and calls. Today the native boot runs `coreaudiod` and
`audiomxd` (11-11 07:26 run: pids 282, 292, the HAL's driver helpers) but the HAL finds no device.

The finding of this page: on piano the whole path is DSP-driven and the DSP is already up natively (PianoPower level 2), every
protocol piece has a hardware-verified BSD donor (UniXNU-sheng's GPR/AudioReach on SM8550; the VM-era audio kext for the macOS
device on this very macOS 27), and the piano-specific work is small but risky: the four FS19xx amplifiers (bus, reset, the vendor
preset), the TDM sink instead of sheng's I2S, a DMA buffer the DSP can address, and speaker safety without any speaker protection.

### 2. Hardware facts

Sources: DT = `out/inputs/piano-boot.dtb` (Ubuntu's running DT); UBU = `xiaomipad-8pro-mainline` `device/audio/` (README, m4, UCM,
`card.json`), `firmware/piano-audio.json`, `tools/speaker-playback-check.py`; INV = the local bring-up notes (`ubuntu-hardware-inventory.md`, not published)
§8; SHENG = UniXNU-sheng `porting.toml` area "audio" (SM8550, same DSP family, same hypervisor); RUN = `logs/native-runs/20261111-072646-loop`
(PianoPower level 2). All register values of level 1 are in `package/PianoAudio/AudioHw.h`.

| Item | Value | Source | State |
|---|---|---|---|
| Speakers | **four**, each with its own **FourSemi FS19xx** smart amplifier (`foursemi,fs19xx`), I2C 0x34 bottom left, 0x35 top left, 0x36 bottom right, 0x37 top right (landscape, camera up; bottom pair "confirm by ear" in UBU) | DT, UBU | verified (DT) |
| Amplifier bus | `i2c@980000`, the I2C hub's SE0 (`qcom,geni-i2c-master-hub`, wrapper `geniqup@9c0000`), 400 kHz, only these four devices; pins gpio64/gpio65 `i2chub0_se0` (their first function in the SoC's pin table), 2 mA, pull-up; the engine's clocks `se`/`core` (GCC) and `s-ahb` (the wrapper), interconnects `qup-core`/`qup-config` (RPMh votes) | DT, Linux pinctrl-sm8750 | verified (DT); state at hand-over: needs-boot (level 1); **GENI FIFO** (§4) |
| Amplifier lines | reset (active low): 0x34 gpio128, 0x35 gpio129, 0x36 gpio107, 0x37 gpio108 (107/108 are eGPIO-capable: muxing them to a TLMM function claims them, as Linux's msm pinctrl does); interrupt (level low): gpio66, 84, 81, 67; no supply in the DT; Ubuntu holds reset 10 ms, releases it, then polls DEVID every 5 ms for up to 100 ms (the first power-up after a cold boot answers late) | DT, Linux fs19xx.c / pinctrl-msm.c | verified (DT); levels: needs-boot (level 1) |
| Amplifier identity | DEVID (reg 0x03) 0x2900 on all four; STATUS (0x00) bits BOVDS, PLLS, OTPDS, OVDS, UVDS, OCDS, CLKS, OTWDS, BOPS, BOLDS, INDS, VDDPS; gain 0.375 dB steps, 255 max | UBU | verified (source) |
| Amplifier preset | `foursemi/piano/fs19xx.fsm`, 4348 bytes, from the stock **odm_a** partition: per-amplifier register tables (TDM slot registers 0x1a/0x1c, 0xbd/0xbe, scene masks), CRC16; the same file on every unit of the build. **Correction (2026-11-21):** the preset itself carries no per-unit data (the stock amplifier driver reports re25 0, its internal default), but this unit *is* calibrated: Android's speaker protection on the DSP sends a per-unit Re25 for each of the four speakers from the persist partition (`fsalgo_rdc.bin`, written by the factory calibration tool) together with the ACDB's FSADSP tuning; see section 12 | `firmware/piano-audio.json` | verified (metadata; the pinned size and SHA-256 and the parser checked locally against the Ubuntu install's copy: stock, four blocks of 36 common and 140 scene units); read at run time through the firmware loader's pin `PianoAudio/fs19xx.fsm` from a RAM image's addon or the ESP (§10.3), never committed |
| Speaker link | LPAIF **secondary TDM** (`SECONDARY_TDM_RX_0` = q6apm-lpass-dais dai 40): 48 kHz, 4 x 32-bit slots, mask 0xf, bit clock 6.144 MHz from the SoC (internal sync), long sync, data delay 1; slot 0 TL, 1 TR, 2 BL, 3 BR; the DSP's TDM sink module 0x0700100E on LPAIF interface 1; bit clock = q6prm clock 0x25 (the DT's `bclk` of dai@28) | DT, UBU | verified (DT, source); the sync mode is UBU's one guess |
| TDM pins | main TLMM gpio121 `i2s1_sck`, 122 `i2s1_data0`, 123 `i2s1_ws`, 124 `i2s1_data1`, 8 mA (the sound node's pinctrl); i2s1 is each pin's first function (mux value 1) | DT, Linux pinctrl-sm8750 | verified (DT, source); mux at hand-over: needs-boot (level 1) |
| SoundWire / WSA / RX | WSA macro `0x6b00000` + SoundWire `0x6b10000`, WSA2 `0x6aa0000` + `0x6ab0000`, RX macro `0x6ac0000` + `0x6ad0000`, TX SoundWire `0x7630000`: all `disabled`. **No SoundWire and no WSA88xx on piano's speaker path** (Project-SunUEFI's early WSA884x guess was replaced by FS19xx on TDM) | DT, SUN | verified |
| Microphones | DMICs on the **VA macro** `codec@7660000` (okay); four DMIC pin pairs on LPASS LPI pins gpio6/7, 8/9, 12/13, 17/18, 4 mA; `qcom,dmic-sample-rate` 2.4 MHz (divider 4); capture `VA_CODEC_DMA_TX_0` (dai 110), 2 ch 48 kHz; UCM: DEC0 <- DMIC0 (side top), DEC1 <- DMIC2 (side bottom), gain 124 (+40 dB); DMIC4 main/top, DMIC6 back in the piano ODM mixer map. TX macro `0x6ae0000` okay (Linux's aux device) | DT, UBU | verified (DT); four mics: inferred (stock ODM mixer overlay via UBU) |
| LPASS clocks and power | no LPASS clock controller for the application processor in the DT: every macro clock is a **q6prm** clock of the DSP (macro vote 0x66, dcodec vote 0x67, mclks 0x39 TX/VA, 0x40 RX, 0x42 WSA, 0x44 WSA2); the DSP's domains lcx/lmx; LPASS NoCs ag/lpiaon/lpicx. PRM's own IDs differ from the DT indices: **the VA macro's `mclk` is DT 57 = `LPASS_CLK_ID_TX_CORE_MCLK`, PRM 0x30c** (not the VA core mclk 0x307), set to 2 x 9.6 MHz = 19.2 MHz, attribute 1; `macro`/`dcodec` are the hardware-core votes 1 and 2, enabled macro, dcodec, mclk in that order; the TDM bit clock DT 37 = PRM `SEC_TDM_IBIT` 0x202, attribute 1, requested by the machine driver's `set_sysclk` before the graph is prepared | DT, Linux q6prm(-clocks).c, q6dsp-lpass-clocks.c, lpass-va-macro.c, q6apm-lpass-dais.c, sc8280xp.c | verified (DT, source); granted: needs-boot (level 4) |
| DSP services | `remoteproc@6800000` (PianoPower boots it); GLINK edge `lpass` (pid 2); `gpr` on channel `adsp_apps`, domain 2; services 1 q6apm (protection domain `avs/audio` in `msm/adsp/audio_pd`), 2 q6prm | DT | verified (DT) |
| Audio PD natively | with PianoPower level 2 the DSP **opened `adsp_apps`** (nobody serves it yet) next to glink_ssr, pcie_drv, mhi_sat, LOOPBACK_CTL_LPASS, fastrpcglink-apps-dsp; the locator answered tms/servreg, pddump, pdr; `msm/adsp/audio_pd` -> `avs/audio` is in PianoQrtr.c's domain table | RUN line 1173 | **verified (hardware)** |
| DMA | the q6apm dais' SMMU streams `0x1001` (mask 0x80) and `0x1041` (mask 0x20); SHENG: the DSP takes a **32-bit** address with the stream index (1) in bits 32 and up, the audio streams in SMMU pass-through through a bypass bank (0x1001, 0x1081, 0x1061 there; programming a *translating* context for them reset that board every time), buffers in low DRAM mapped write-combined. Piano's XNU window is 0x8c0000000 and up: no kernel allocation is DSP-addressable. **Decided**: PianoDspMemory.h's audio slice, 0x9bb00000 + 8 MiB (the `camera-2@9bb00000` carveout). This leaves the CDSP carveout whole for its PAS loader. The first 128 KiB hold speaker periods at +0 and capture periods at +64 KiB; the four exact ids 0x1001/0x1081/0x1041/0x1061 through bypass banks (SmmuStream.h, as PianoSensors does for its streams) | DT, SHENG, `el1-hyp-notes.md`, `sensors.md` §5 | verified (DT) / inferred (SHENG); entries at hand-over: needs-boot (level 1); the DSP reaching the slice: needs-boot (level 6) |
| USB-C audio | Type-C mux DIOO DIO4485 (`dioo,dio4485` 0x42 on `i2c@a8c000`, mode + orientation switch; Android's DT names fsa4480); the stock overlay's symbols name a WCD939x reset and `wcd_usbss`, the running DT has no WCD codec; Ubuntu offers no wired audio | DT, INV | verified (DT) / unknown (a WCD939x fitted?) |
| Bluetooth audio | WCN7860 Bluetooth (Ubuntu: audio works) | INV | later (a Bluetooth page) |

### 3. Ubuntu as the specification

Kernel `yzddmr6/linux-sm8750-piano` `piano/v1.1.0` (GPL-2.0, behaviour only): `sound/soc/qcom/qdsp6/q6apm.c`, `audioreach.c`
(graph open/prepare/start, the TDM interface configuration of module 0x0700100E, the WR_SH data commands), `q6apm-lpass-dais.c`,
`q6prm.c` / `q6prm-clocks.c`, `topology.c`; `drivers/soc/qcom/apr.c` (GPR); `sound/soc/codecs/lpass-va-macro.c` (DMIC clock,
decimators, the forced 150 Hz high-pass); the FS19xx codec driver (also Project-SunUEFI `0005-audio.patch`: preset parse, reset,
power-up order); the piano machine driver (TDM slots, `set_sysclk` of the bit clock). The order (ASoC's, inferred): DSP graph
prepared, bit clock on, amplifiers configured and powered up once the stream runs, powered down after (reset low on unbind).

Topology (BSD-3-Clause, `device/audio/Xiaomi-Pad-8-Pro.m4`, `card.json`): playback MultiMedia1 1-4 ch S16 48 kHz -> stream subgraph
0x4001 (WR_SH, PCM decoder, logger; **no DSP volume**, the upstream one reaches +18 dB) -> device subgraph 0x4005 (logger, MFC,
TDM sink, instance base 0x6050); capture `VA_CODEC_DMA_TX_0` device subgraph 0x4008 -> stream 0x4003 (2 ch). The one bug found on
piano: the WR_SH output port must be 1 (with 0 the DSP rejected GRAPH_OPEN with error 1). Gain lives in the amplifiers: UCM and kernel cap 231 (-9 dB) in third-party upstream `xiaomipad-8pro-mainline` a43f79c
(kernel pin `1c21cb9895d69c1c5e83ceae68952fedf522644a`), unattended tests 160 (-35.6 dB) with tones of at most -20 dBFS for 3 s and a 5 s watchdog.
Status (v1.1.0 README): all four speakers play, internal microphones record; "no speaker protection; keep the volume cap".

### 4. UniXNU templates, and what can be borrowed

| Piece | Where | Licence | Use |
|---|---|---|---|
| GPR header codec, APM/PRM packet builders (graph open/prepare/start/stop/close, SET_CFG, MEM_MAP, WRITE/READ buffers, PRM clock and hardware votes), their host tests (182 checks) | UniXNU-sheng `package/ShengGpr.{h,c}`, `ShengAudioReach.{h,c}`, `tests/gpr_host.c`, `audioreach_host.c` (00ba909) | BSD-2-Clause-Patent | **levels 2-8, 10**, copied with UPSTREAM (done: `PianoGpr`, `PianoAudioReach`); the speaker device graph changed from I2S sink 0x0700100A to TDM sink 0x0700100E (+ MFC, loggers), the mic graph from codec DMA TX3 to VA TX0 |
| Bring-up order and the period engine: SMMU pass-through, pins, buses, amplifiers, `adsp_apps`, SPF ready, graphs, buffer map, four 10 ms periods in flight, answers copied on the DSP thread and served on its own | sheng `AudioProbe.cpp` (hardware-verified: tone 155/151 periods, capture 200/200, Voice Memos smooth) | BSD | design of levels 2-8 (`AudioSequence`'s plan and pump follow it); its CS35L43/WCD938x/MI2S specifics are not piano's |
| The running DSP and its client interface `piano_adsp_channel()` / `piano_adsp_send()` (sheng's `ShengAdsp.h` renamed: the same interface sheng's audio uses for `adsp_apps`) | `package/PianoPower` `PianoAdsp.h`, PianoQrtr.c (the audio PD's locator entry) | BSD (this repo) | level 2+: now `package/include/PianoAdspContract.h`, imported by name, PianoPower not edited by audio (§10.1) |
| GENI I2C master (FIFO) | PianoDp DIO4485, Linux master hub register definitions | GPL-2.0-or-later implementation | Level 5 and playback use `GeniI2c.h` on hub SE0 with the DT pull-ups and 400 kHz timing. |
| SMMU bypass of a stream (a bank with translation off, VA64, the stream's S2CR pointing at it; an exact entry the firmware left is kept or redirected) | `package/PianoDwc3/SmmuStream.h` (hardware-verified for the USB stream; PianoSensors and PianoWifi carry copies) | BSD (this repo) | level 6: copied as `SmmuStream.h` (namespace only), for 0x1001/0x1081/0x1041/0x1061 |
| FAT reader over a byte read callback | `package/PianoPower/FatVolume.{h,c}` (PianoPower's firmware, PianoSensors' pack) | BSD (this repo) | level 5: copied, the preset read from the ESP |
| macOS device: `IOAudio2Device` + `IOAudio2DeviceUserClient` shape (registry description, status page and ring memory types, selectors 0-12, hog mode, per-device period engine), UIDs "Speaker"/"Mic" | the VM-era audio kext (477 lines, its virtio-snd transport 382; provenance `package/PianoAudio/UPSTREAM`) | BSD-2-Clause-Patent | **level 3** (done, `PianoAudioDevice.cpp`, UPSTREAM; the native kext rule forbids linking a kext from outside this repository, not adopting its code as this repo's package); virtio-snd replaced by `AudioPcm.h` (null now, the DSP at level 8) |
| AudioServerPlugIn `ShengAudio.driver` + `ShengAudioService` (IOUserClient, shared rings, one timeline) | sheng `hal/ShengAudioPlugIn.c`, `ShengAudioService.cpp`, `ShengAudioAbi.h` | BSD | fallback of §5 |
| SM8750 GPR from XNU at EL1 under Gunyah: replies, WRITE_DONE 4100/4100, I2S on gpio121-124, 116 x 128-byte intents, GRAPH_OPEN 296 bytes | hackios-xnu-kernel-k90 `annibale_audio_reach.c` | APSL-2.0 | facts only (no sound confirmed there) |
| Module/parameter IDs, payload layouts (the TDM interface parameter) | linux-msm audioreach-topology (BSD-3-Clause; the Project-SunUEFI submodule is empty here), AudioReach engine headers (BSD-3-Clause-Clear) | BSD | the topology's ids are pinned in `PianoAudioReach.h`; the TDM parameter's layout from Ubuntu's kernel (specification) |

Nothing in scope implements FS19xx, a TDM sink or the VA macro under a BSD licence: those are written fresh from §3.

Taken over on 2026-11-11 (records in `package/PianoAudio/UPSTREAM`): sheng's GPR codec unchanged (`PianoGpr.{h,c}`), sheng's
AudioReach writer with piano's graphs (`PianoAudioReach.{h,c}`), the VM-era audio kext's IOAudio2 top half under this repository's names
(`PianoAudioDevice.cpp`); PianoPower's client interface is now the contract `package/include/PianoAdspContract.h` (charging.md §9).
For levels 4-7 (the same night): this repository's `SmmuStream.h` (PianoDwc3) and `FatVolume.{h,c}`
(PianoPower) as byte-for-byte copies but for their provenance lines (the build script refuses a copy that drifted); sheng's
`AudioProbe.cpp` as design facts only (PRM requests from the PRM's own port; the audio streams through a bypass bank).

### 5. IOKit family / ABI: the macOS side

Level 1 is a plain `IOService` on `IOPlatformExpertDevice` (`com.apple.kpi.*` only). Later: what does the HAL talk to?

**What the KC offers.** The base vma2 KC (`kc27.bin`, 26A434) has `com.apple.iokit.IOAudioFamily` 800.1 (25 KB executable),
`IOAudio2Family` (a 2.5 KB shell, a dependency of IOAVFamily), `AppleUSBAudio` (needs IOAudioFamily) and `AppleVirtIO` (with
`AppleVirtIOSound`). The native KC keeps 48 kexts: only `IOAudio2Family` (with IOAVFamily) of these; `AppleIISController` is an
ARMPlatformStandIn stand-in. (Since 2026-12-25 the USB host stack brings `AppleUSBAudio`, `IOAudioFamily` and Apple's own
`AppleAudioClockLibs` into the collection.) No AppleHDA, no `IOUserAudio`/AudioDriverKit support; `IOUserServer` exists.

| Option | For | Against | Verdict |
|---|---|---|---|
| A. IOAudioFamily driver (`IOAudioDevice`/`IOAudioEngine`, KDK headers) | documented kernel API; AppleUSBAudio would come along | not in the native KC (the keep list is the k27 tree's); whether this build's HAL still drives IOAudio engines is unshown | not now (revisit for USB-C audio) |
| B. **`IOAudio2Device` top half** (the VM-era audio kext) under the stock HAL (`HALS_IOA2Manager` in audiomxd/coreaudiod, VirtualAudio's built-in Speaker/Mic classes) | **ran on this macOS 27** in the VM (sound, mic, 2 h soak), and natively it loaded and published Speaker/Mic (11-10/11 runs before the native kext rule); kernel only: no plugin bundle, no trust-cache entry, no HAL-directory overlay; host time is already 24 MHz natively (k27 0042), so none of sheng's host-clock patching | the user-client ABI is private (the ABI notes in `PianoAudioDevice.cpp`), tied to this OS build; VirtualAudio's speaker class loads Apple's speaker DSP chain of another product (EQ/limiter, not protection for these speakers) | **recommended** |
| C. AudioServerPlugIn (sheng's) + IOUserClient rings | public plugin API; hardware-verified on iPadOS 27 | natively: the bundle in the Data seed and its CDHash in the trust cache (the GPU plugin's staging), sheng's iOS workarounds (Thunderbolt transport type, the host-clock constant) to re-check on macOS; more parts | fallback if B misbehaves |
| D. AudioDriverKit dext | Apple's current model | needs a dext runtime, sysextd approval and entitlements; no IOUserAudio kernel side found | no |

Under B, PianoAudio publishes "Speaker" (stereo out) and "Mic" (mono or stereo in), 48 kHz S16, as the VM-era audio kext did. The kernel
maps stereo to the four 32-bit slots (L -> TL + BL, R -> TR + BR in landscape; rotation-aware mapping later), applies the volume
digitally, and owns every safety limit (§10.2) below whatever the HAL does.

**Built (level 3).** `PianoAudioDevice.cpp` is the VM-era audio kext's top half: `PianoAudioDevice : IOService` and `PianoAudioUserClient :
IOUserClient`, their metaclasses linked at run time under `IOAudio2Device` / `IOAudio2DeviceUserClient` (the family's subclass
contract is closed and its names are taken), one IOResources nub per device ("piano-audio-out", "piano-audio-in"), published once
IOBSD is up. Below it, `AudioPcm.h`'s transport interface replaces virtio-snd: `running(output, input)`, `play(stereo, frames)`,
`capture(frames, channels)` and the transport's own latency, called from each device's engine thread one 5 ms period at a time. Today
only the null transport exists (it takes every period and gives silence); level 8's DSP transport is `audio_output_period` (§7.1)
into the ring the period pump drains. The KC builder's vtable check covers subclasses of a kept kext's class; these derive from
kernel classes (compiled against the same headers), so `tooling/k27/check-audio2-family.py` checks instead what the run-time link
relies on, in the KC base: IOAudio2Family is kept, defines both classes, and their `superClass` pointers are exactly
`IOService::gMetaClass` and `IOUserClient::gMetaClass` (chained fixups of 26A434's `kc27.bin`). It passes.

**Built (levels 8-10).** From `piano-audio=8` the devices are published on the **dsp transport** (`AudioDsp.cpp`, `AudioLive.h`)
instead of the null one. The Speaker's engine thread keeps its own clock and hands each 5 ms period to `play()`, which only puts it
into a stereo ring (4096 frames) while the speaker path runs, and otherwise notes whether it had sound. The live thread (PianoAudio's
levels thread, after levels 4-6 passed and the session kept the hardware) brings the speaker plan up at the first period with sound,
starts the amplifiers muted at the playing gain, unmutes them after four silent periods came back, then fills each 10 ms DSP period
from the ring through the safety chain (L -> TL + BL, R -> TR + BR; the DC blocker; the master gain scaled so that full scale lands
on the level's ceiling; the peak limiter (section 19), the clamp as the last guard; the 20 ms fades). Four periods (40 ms) are queued at the DSP and the
ring is held near 20 ms; the published output latency is 2880 frames (60 ms) on top of the engine's own. The device and the DSP run
on two clocks (the host's and the TDM's): the ring's slow average is held where it settled, give or take 240 frames, by dropping or
repeating single frames (none while the clocks agree: host-tested at 0 and +-200 ppm). When the device stops, plays only silence or
is muted (level 9), the chain fades to silence. The amplifiers mute after the fade plays and power down with its bit clock
still running. The speaker idle window is 3 s. New sound brings the path up again. A device that only plays silence leaves it down. The HAL's own volume works on the samples before they reach the kernel (VirtualAudio, as on
the iOS-family stacks; to be confirmed by ear, §10.19); the kernel's master volume and mute (level 9) are the boot argument
`piano-audio-volume=P` and the Speaker device's properties `piano-audio-volume` (0..100) / `piano-audio-mute` (a boolean), ramped
by at most 1/32 a period. Level 10 does the same for the Mic: the capture plan (the VA clocks, the mic graphs, the VA macro's DMIC
path between the prepares and the starts) while the device or tap runs, with a 500 ms idle window. The VA source
is selectable. The Mic receives the mono mix (or, with mic-dual1, the DEC0/DEC1 pair — below) with the first 100 ms silenced.

### 6. Boot args

| Boot arg | Default | Effect |
|---|---|---|
| `piano-audio=N` | 0 (probe() declines, nothing mapped) | 1: the read-only survey; 2: also the DSP link (§8.2); 3: also the macOS devices on the null transport (§8.3); 4: also the LPASS clocks (§8.4); 5: also the amplifiers, powered down (§8.5; without the DSP link level 5 runs alone); 6: also the graphs with silence (§8.6); 7: also the tone walk, only with `piano-audio-tone=1` (§8.7); 8: levels 4-6 (7 with the tone), then the macOS Speaker on the DSP for the rest of the boot, gain 160, full scale at -20 dBFS (§8.9); 9: also the daily level; 10: also the Mic; > 10: runs 1-10 |
| `piano-audio-gain=G` | 160 / 231 | levels 8-10: capped at 160 at level 8, default/cap 231 (-9 dB) from level 9 (243 = -4.5 dB is accepted and applied only while speaker protection runs, section 12); daily profile explicitly uses `piano-audio-gain=231 piano-audio-ceiling=1` |
| `piano-audio-ceiling=DB` | 6 | level 9 and up: full scale lands DB dB below full scale (1..40; 1 = -1 dBFS, the highest); level 8 is fixed at -20 dBFS |
| `piano-audio-volume=P` | 100 | level 9 and up: the kernel's master volume in percent (-0.5 dB a step, 0 silent); the Speaker device's `piano-audio-volume` / `piano-audio-mute` properties change it at run time |
| `piano-audio-vol-floor-db=DB` | 60 | vol-floor1: the master volume's floor in dB, 36..72 as -DB (AudioLive.h's curve dB(p) = -DB x (1-p/100)^log2(DB/9): 50% stays at -9 dB and 100% at unity at every floor; -36 is the old squared curve, -60 puts the first step at -58.4 dB); 0% stays silent and muting is separate. The Speaker's published dB map (AudioLevelDictionary.h) and the MIPLAY pregain follow the same numbers. `machdep.piano_audio_vol_floor_db` (signed -36..-72) changes it at run time and re-applies the Speaker's current volume |
| `piano-audio-spk=1` | 0 | levels 8-10: the speaker path opens the stock speaker-protection pair (FSADSP SP_RX/SP_TX with V/I feedback) instead of the passthrough device graph, with the two private files (section 12); missing or mismatched files, or any FSADSP error, keep or bring the speaker back on the passthrough graph in the same boot. `machdep.piano_audio_spk` (root, 0, or odd: 1 + the round-2 variant bits of section 12) changes it from the next start of the speaker path; `machdep.piano_audio_spk_state` reads the state |
| `piano-audio-spk-probe=1` | 0 | At levels 9-10, this exact token registers `machdep.piano_audio_spk_probe` (root writes) and `machdep.piano_audio_spk_live` (read only). With speaker protection requested and ready, writing S (1..30) starts a silent probe with the amplifiers powered down. S+100 powers them up muted. The monitor sends battery voltage when available and reads live data. Sleep cancels the probe. Writes return ENOENT when the protection files are missing or invalid. Reading the control gives the remaining milliseconds. See section 14. |
| `piano-audio-miplay=R` | 0 | levels 8-10, inside speaker protection only: the stock Dolby/MiSound MIPLAY subgraph between the stream and the speaker graph's MFC, with its private file (section 12.1). R: 0 off; 1 perf mode 1 (Android's), 2 perf mode 2; +4 the Dolby pregain follows the master volume (else fixed 0 dB); +16 x (r + 1) the rotation r (0..3; else Android's 1). Any MIPLAY error brings the speaker back on the protection plan without it. `machdep.piano_audio_miplay` (root) changes it from the next start of the protection plan; its state is in `machdep.piano_audio_spk_state`. The rotation agent `piano-rotated` (docs/drivers/sensors.md 5a.2, at `piano-rotate=2+`) steers the rotation field alone through `machdep.piano_audio_miplay_rot` (any user's write, CTLFLAG_ANYBODY) whenever the display's rotation changes: it takes 0..3 (else EINVAL), keeps the perf and pregain bits of the request in force, never turns MIPLAY on (while off it reads -1 and refuses writes with EPERM), and reads back the rotation in force; an update that would leave the request as it is writes nothing (0/90/180/270 degrees as r 1/0/3/2, AutoRotate.c `par_audio_rotation`, matching Android's MiSound rows and Ubuntu's speaker-rotation routes) |
| `piano-audio-duplex-hold=0\|1\|3` | 0 | level 10, an A/B switch for the duplex stutter (section 13): 1 holds the LPASS macro and digital codec votes, 3 also the VA (TX core) mclk, in a plan of their own from before the first path (speaker or Mic) starts until both are down; the Mic's plan then skips them. `machdep.piano_audio_duplex_hold` (root) changes it, taken when both paths are down and one starts. 0: unchanged |
| `piano-audio-mic-gain=G` | 124 | level 10: the VA decimators' gain, Ubuntu's UCM control (0..124, 84 = 0 dB, 124 = +40 dB) |
| `piano-audio-mic-late-recovery=1` | 0 | level 10, mic-late1 (section 16): three late Mic periods (READ_DONE over 250 ms) latch the Mic OFF for the boot however far apart they are; with this exact token, 60 s of on-time READ_DONEs inside one capture run expire the counted stops (`live: mic: cleared N late stops after 60000 ms of clean capture`). Three inside one minute still latch it OFF |
| `piano-audio-mic-route=-1\|0\|2\|4\|6` | 0 | level 10: DEC0 DMIC and mono source. mic-array1 (2026-12-02): 0 is the default — the Ubuntu/stock endfire pair DMIC0 (side-top) + the fixed DEC1 DMIC2 (side-bottom). -1 selects the legacy DMIC0/DMIC2 mean, 4 the main/top mic (the pre-mic-array1 default: the explicit rollback spelling, identical behavior), 2 and 6 the other DMIC pairs. |
| `piano-audio-mic-route-diag=0\|1` | 0 | Allow a root operator to arm one bounded stereo window before the mono selection. |
| `piano-audio-mic-dual=0\|1` (boot arg; `machdep.piano_audio_mic_dual` root sysctl at run time) | 1 | level 10, mic-dual1 + mic-array1 (registered only when the Mic runs): 1 = the Mic FIFO carries VA DEC0 (DMIC0, side-top) and DEC1 (DMIC2, side-bottom) as two channels — the Ubuntu UCM "Mic" pair, same decimators, clocks, pins, gain and 150 Hz HPF as the mono path — and the Mic device publishes a 2-channel input stream at its next HAL reconnect (coreaudiod restart); 0 = the mono mix in both channels (the explicit rollback: the pre-mic-array1 boot exactly). Content-only: the tap ("Mic (noise reduced)") carries the interleaved pair for the plug-in's two-mic spatial suppressor (mono mode: the mono mix, the single-channel path), the pre-mix window and every route/level/mute contract are unchanged, one `inpt` level/mute covers both channels. The flip takes effect from the next capture period; `piano-audio-probe snapshot input` must show `channels=2` after the reconnect |
| `piano-audio-mic-ns=0\|1` (boot), `machdep.piano_audio_mic_ns` (runtime) | 1 | Level 10 prefers hardware Endfire on the VA pair. Mode 0 selects direct capture and CPU RNNoise in PianoMicNS. Runtime mode 2 selects raw on both devices. See section 17 for firmware and fallback. |
| `piano-audio-mic-quad=0\|1` (boot arg; `machdep.piano_audio_mic_quad` root sysctl at run time) | 0 | level 10, mic-quad1 (registered only when the Mic runs): 1 = the Android-parity 4-mic capture from the next Mic start — the LPASS TX macro's DEC0..3 <- DMIC0/2/4/6 on the RXTX TX0 codec DMA (mask 0xf), 3840-byte capture periods, a four-channel Mic ring and tap (AudioTap.h version 3), and a 4-channel published input stream at the next HAL reconnect (`channels=4` at `piano-audio-probe snapshot input`); the VA macro keeps clocking all four DMIC pairs and the VA decimators stay off. 0 = the VA capture path byte for byte (the rollback). mic-ns1's Endfire device-pp is refused for quad starts (it is a two-channel model: the passthrough runs), and the speaker path/IV-sense are untouched in both states |
| `piano-audio-smmu=0` | 1 | skip the SMMU stream scan (global page only); level 6 then leaves the SMMU alone (stream 0x1001 must bypass already) |
| `piano-audio-ports=N` | 0 | the GPR source ports (§10.10, `AudioDspLink.h`): 0 Ubuntu's (APM 1, PRM 2, data 0x10000000), 1 sheng's (APM and data 0x2001, PRM 2), 2 SunUEFI's (APM 3, PRM 7, data 0x10000000) |
| `piano-audio-ports-try=1` | 0 | level 2's readiness query walks the other sets, each once, while nobody answers (10 unanswered queries a set); an answer of any kind keeps the set; every query is logged with its port |
| `piano-audio-lpass-read=0` | 1 | level 4 without the VA macro's and the LPI pins' register loads |
| `piano-audio-preset-any=1` | 0 | level 5 takes a valid preset container that is not the stock file (the safety filter still applies) |
| `piano-audio-mic=0` | 1 | level 6 without the microphone graphs |
| `piano-audio-silence=MS` | 2000 | level 6's silent stream (at most 10000) |
| `piano-audio-tone=1` | 0 | **level 7 plays** (with `piano-audio=7`); anything else: level 7 is skipped and nothing is ever powered up |
| `piano-audio-tone-mask=M` | 0xf | the slots the walk visits (bit 0 TL, 1 TR, 2 BL, 3 BR) |
| `piano-audio-tone-ms=MS`, `piano-audio-tone-gap=MS` | 600, 150 | each slot's tone and the silence between; refused (level 7 skipped) above 3 s of tone in all or 4 s with the gaps |
| `piano-audio-tone-gain=G` | 160 | the amplifiers' gain for the walk, capped at 160 (-35.6 dB) whatever is given |
| `piano-audio-delay=S` | 0 | wait S seconds before the survey |
| `piano-audio-repeat=S`, `piano-audio-samples=N` | 0, 3 | resample the pins every S seconds, N times (one summary line each) |
| `piano-audio-dsp=0` | 1 | level >= 2 without the DSP link (e.g. to look at the macOS devices alone) |
| `piano-audio-dsp-wait=S` | live transport waits, diagnostics 300 | explicit timeout in seconds. The live transport retries silence or SPF not-ready at five-second intervals after the initial probes. An ADSP guard trip or exhausted explicit errors still stop it. |
| `piano-audio-settle=S` | 20 | delay after the charger domain comes up. PianoPower first configures the charger 1 to 4 s after that (quiet raised twice); with 0 level 6 ran into it and failed for the whole boot (RAM boot 2026-12-27). Both links must be up and PianoPower must have released quiet. |
| `piano-audio-device=0` | 1 | level >= 3 without the macOS devices |

The DSP link needs `piano-power=2` in the same boot (PianoPower starts the DSP; PianoAudio never starts or stops it): without it the
level logs "the DSP does not run in this boot" and registers nothing. The macOS devices do not need the DSP, nor does level 5 (it
then runs alone: `piano-audio=5 piano-audio-dsp=0`). Levels 4, 6 and 7 need level 2's "APM ready" in the same boot; level 6 needs
level 4 passed, level 7 needs levels 5 and 6 passed; levels 8-10 need levels 4, 5 and 6 passed in the same boot (and 7 not failed),
otherwise the devices stay on the dsp transport in silence.

### 7. Build, kernel collection

`tooling/k27/build-native-piano-audio.sh`: the host tests (below; the preset loader on an mtools FAT32 image, skipped without
mtools) and the shared firmware loader's (`run-firmware-tests.py`), the copies checked against their originals (FatVolume,
SmmuStream), the preset's pin (`firmware.py stage`: `PianoAudio/fs19xx.fsm`, 4348 bytes, the published SHA-256, the same two
facts as `AudioSha256.c`, which the script cross-checks; the owner's copy staged in the ignored `out/firmware/PianoAudio/` from
`PIANO_AUDIO_PRESET`, a local firmware input, or the adjacent Ubuntu project checkout),
the objects in `out/native-kexts/PianoAudio`, the import check and `check-audio2-family.py` (§5).
The descriptor `tooling/k27/kext/PianoAudio.json` names PianoA830 (GCC lock and RPMh interfaces), PianoPower (DSP)
and NativeUfs (partition reads). All three precede PianoAudio in `configs/k27-native-kexts.txt`.
Measured 2026-11-12 with levels
8-10 and the pin: `PIANO_A830_METAL=0 tooling/k27/build-native-image.sh` links 23 native kexts, none from outside this repository
(`check-native-kexts.py`: the self-test, the descriptors, the KC log), PianoAudio 1343 pointers, the collection's pins
`PianoAudio/fs19xx.fsm` and `PianoVideo/vpu35_4v.mbn`. Both the amp and graphs images verified two pinned firmware files in their addons.
`tooling/persist/build-esp.py` places the pinned preset at `EFI/UniXNU/firmware/PianoAudio/fs19xx.fsm` by itself (it stops when it
is not staged, unless `--allow-missing-firmware`); `--audio-preset FILE` still stages a copy at the older path (§10.3).

#### 7.1 The code (host-tested; levels 1-3 have run on the tablet, levels 4-10 wait for their runs)

| Piece | Files | What it does | Host test (checks) |
|---|---|---|---|
| Level 1 survey | `AudioSurvey.h`, `AudioHw.h` | §8.1 | `audio_host.cpp` |
| GPR codec | `PianoGpr.{h,c}` (sheng's) | the 24-byte header, decode with its bounds, basic results; the APM readiness probe (one query in flight, retries, give-up) | `gpr_host.c` (37) |
| AudioReach packets | `PianoAudioReach.{h,c}` | GRAPH_OPEN of the four piano subgraphs (§3: device 0x4005 LOG 0x6050 -> MFC 0x6051 -> TDM 0x6052; stream 0x4001 WR_SH 0x6001 (out port 1) -> DEC -> CNV -> LOG 0x6004 -> 0x6050; mic 0x4008 codec DMA 0x6080 (VA, TX0) -> LOG 0x6081; capture 0x4003 LOG -> MFC -> CNV -> ENC -> RD_SH 0x6024); SET_CFG of the loggers (0x19ab/0x19af), the MFC (48 kHz, 32 bit, FL FR LS RS), the TDM sink (`PARAM_ID_TDM_INTF_CFG` 0x0800101B: LPAIF 0, interface 1, internal sync, data out, mask 0xf, 4 x 32, sync mode 1, delay 1; HW endpoint 48000/32/4; frame size factor 1), the decoder/converter, the WR_SH media format; PREPARE/START/STOP/CLOSE; MEM_MAP/UNMAP; WRITE/READ V2; PRM clock (SEC_TDM_IBIT 0x202 at 6.144 MHz) and votes; the DSP address (32-bit physical with the stream index above; XNU memory refused); the answer parser. Packet sizes 68-504 bytes (capture GRAPH_OPEN 504, stream 456, device 392): all within 512 | `audioreach_host.c` (276; GRAPH_START and the PRM clock request byte for byte) |
| Sequencer | `AudioSequence.{h,c}` | §10.1's rule as code: one command at a time, each answer checked (port, domain, token, opcode, status, handle), the first error unwinds what was done (and a step that may have half run) last first, without the DSP only the local undos; piano's speaker plan (clock, device graph, stream graph, map, prepare x2, start x2, amplifiers on; stop = its exact reverse, amplifiers first while the bit clock runs); level 4's PRM plans (the bit clock alone; the macro vote, the dcodec vote, the VA mclk 0x30c at 19.2 MHz); the microphone plan (the VA clocks, the mic device and capture stream graphs, the capture map, prepare x2, start x2; level 6 runs it to the prepares; level 10's has the VA macro's DMIC path as a local step between the prepares and the starts); the period pump (N periods in flight, error statuses, unknown slots, late periods) and its capture form (READs of empty slots, READ_DONE with the bytes filled, bounded by the slot) | `sequence_host.c` (4441: an error, a timeout and an abort at every step of every plan against a DSP model; every packet from its port in all three port sets; the capture pump; the DMIC step's order and its failure) |
| DSP link | `AudioDspLink.{h,c}`, `AudioDsp.cpp` | the guard on PianoPower's health (§10.1), the receive inbox, level 2's exchange; the GPR port sets (Ubuntu's, sheng's, SunUEFI's) and the walk over them while nobody answers | `dsplink_host.c` (417) |
| Levels 4-7 | `AudioSession.{h,c}` | one state machine over the pieces: level 4's two PRM plans (the VA registers loaded while the votes hold), level 5 in one go, level 6 (pins, SMMU, buffers zeroed, the speaker plan with the amplifiers down, a silent stream, the status of the amplifiers every 100 ms: one that does not answer or reads powered up is read again up to 3 times, then held in reset while the stream goes on; the microphone plan to its prepares, undone), level 7 (the speaker plan with the amplifiers started muted at gain <= 160, unmuted after four silent periods came back, the walk through the safety chain into the DSP's buffer, the stream guard: 5 s watchdog, the group check every 100 ms, a refused or late period, quiet); PianoPower's health every tick: the guard off = no DSP command any more, the amplifiers muted, powered down and held at once; quiet = nothing new sent, a running stream stopped; at the end the amplifiers held in reset and the TDM pins given back | `session_host.c` (20123: a DSP model that plays one buffer per 10 ms and an amplifier model with reset lines in simulated time; every command of every level in order for the three port sets; at every amplifier write and every buffer: no power-up outside level 7's running graphs, no unmute before four silent periods, no unmuted gain above 160, no sample above -20 dBFS, only zeros while muted, at most 3 s of tone, the amplifiers down before a speaker graph stops; a refusal or a missing answer at the bit clock, the VA mclk, the stream start, the capture open, level 7's starts; a fatal report, a new link or charger generation, quiet, an amplifier's status change, a late or refused period, the watchdog, the owner's stop soft and hard, during the walk and during the silence; a missing amplifier, a preset that is not the stock file, a hostile preset, a damaged one, SDA/SCL swapped, a full queue; `keep`: the hardware left for levels 8-10 only after levels 4-6 passed) |
| Amplifier group | `AudioAmps.{h,c}` | the four in slot order: reset held 10 ms and released, probed; the preset's verdict (missing, too big, not the stock file unless `-preset-any`, a bad container); each amplifier stands alone: a lost one is held in reset and brought up again later (`audio_amps_recover`); start at min(gain, 160) muted, unmute, the group check against the first reading after the unmute, the way down (all four muted first, then each powered down), held in reset; levels 8-10's start at a gain capped at 160 or 231 and the DACs muted while powered | `amps_host.c` (105) |
| Preset source | `AudioBoard.cpp` `presetPinned`, `package/common/PianoFirmware*` (the shared loader), `AudioPreset.{h,c}`, `FatVolume.{h,c}` (PianoPower's) | the pin `PianoAudio/fs19xx.fsm` through `piano_fw_load`: the boot's addon, then the ESP's `EFI/UniXNU/firmware/PianoAudio/fs19xx.fsm` (size and SHA-256 checked by the loader); then `EFI/UniXNU/piano-fs19xx.fsm` read whole from the ESP (at most 64 KiB; the one path for a non-stock preset with `-preset-any`) | `preset_host.c` (22, on an mtools FAT32 image as `build-esp.py` makes the ESP); the loader's own tests |
| Levels 8-10 | `AudioLive.{h,c}` | §5's built paragraph: the shared state of the devices' threads (two rings, the running flags, the sound flag that wakes the live thread once, the master volume); the speaker path (down, starting, running: priming, unmuting, playing, fading, muting, quiet; stopping; off) and the mic path over two sequencers with one command in flight over both; the drift controller; the faults (a refused period or command: off for the boot; a lost amplifier: down and back on the others; late: down and back, the third time off; quiet: down and back; PianoPower's health: everything held, no command) | `live_host.c` (186279: the real session's levels 4-6 hand over, then the DSP model with its own playback and capture clocks, the amplifiers and both devices' engines: the plans in order for the three port sets, one command at a time over both plans, no unmuted gain above the level's cap, no sample above the level's ceiling, no slot changed while the DSP has it, no sound while an amplifier is muted, start at the first sound, down after silence, a stopped device or the mute, the hold, the drift at +-200 ppm, the master volume's ramp, a muted device waking the thread once, every fault, every speaker plan step refused and unanswered, the Mic with the DMIC path between the prepares and the starts, both paths at once, a full queue) |
| Speaker protection | `AudioSpkProt.{h,c}`, the protection paths of `AudioLive.c`, `tooling/audio/spk-prot-extract.py` | section 12: the V/I and speaker subgraphs' GRAPH_OPEN (out of band), the endpoints' and MFC's configuration, in-band packing of the ACDB parameters and out-of-band SET_CFG, Re25, battery voltage, live-data GET; the plan (V/I first, reverse stop), the monitor, the fallback to passthrough; the private files' format and checks | `spkprot_host.c` (both opens block by block, every packet byte for byte, the plan against a DSP model reading the out-of-band payloads, a refusal and a timeout at every step, packing, the files' checks); `live_host.c` protection runs (order, monitor, every fallback, files, switch, sleep); the tool's `--self-test` |
| VA macro DMIC path | `AudioVa.{h,c}` | level 10's register values: the LPI DMIC pins, the macro's clock, 48 kHz, selected DMIC into DEC0, DEC1 <- DMIC2, the decimators' power-up (the high-pass zero gate, 150 Hz, ~9 ms each), the gain, the DMIC clocks at 2.4 MHz last, the unmute; off in reverse | `va_host.c` (route masks, ownership, clock and mux order, pin restoration, readback failures) |
| Pins, SMMU, bus | `AudioPins.h`, `SmmuStream.h`, `GeniI2c.h` | TDM, reset and SE0 pin values, DSP stream bypass, hub clocks, FIFO commands, NACKs, four-amplifier start and shutdown | `audio_host.cpp`, `amp_bus_host.cpp` |
| Kext glue | `AudioBoard.{h,cpp}`, `AudioDsp.cpp`, `PianoAudio.cpp` | the stores of AudioPins.h's values to the TLMM, the GENI FIFO, the SMMU writes through SmmuStream.h, the audio slice mapped write-combined, the VA/LPI loads, the ESP read through NativeUfs; the levels loop on level 2's channel, inbox and guard (2 ms ticks while a stream runs), bounded (an owner's stop after 180 s plus the silence, without DSP commands 30 s later) | KC link + import check |
| FS19xx | `Fs19xx.{h,c}`, `AudioSha256.{h,c}` | 8-bit register / 16-bit big-endian I/O through the owner's bus; probe (DEVID polled 100 ms, 0x29xx only); the `fs19xx.fsm` container (size, CRC16, per-address blocks, lists) without copying it; the units (whole, field, delay capped 100 ms, wait) through the safety filter (PWDN and the DAC mute kept, gain <= 231); configure (soft reset, coefficient, common table, music scene, shut down); start (48 kHz / 6.144 MHz only, the capped gain before the unmute, shut down again on a bus error); mute; shutdown (every write tried); status reads and the group check that stops a stream; the stock preset's published size and SHA-256 | `fs19xx_host.c` (287: a four-amplifier register model flags any write that powers up, unmutes or exceeds the cap outside start; a hostile synthetic preset) |
| Safety chain | `AudioSafety.{h,c}` | stereo/mono -> FL FR LS RS; DC blocker (-3 dB near 38 Hz); gain <= 0 dB; peak limiter at the ceiling (section 19); fade-in from silence at every start, fade-out to silence; clamp at a ceiling <= -1 dBFS (compile time), -20 dBFS by default; the 1 kHz test tone (<= -20 dBFS, <= 3 s, 20 ms ramps); level 7's walk (the tone in one slot at a time in slot order, gaps of zeros; <= 3 s of tone, <= 4 s in all); the stream guard (DSP error, late period, amplifier status, quiet, 5 s watchdog); the PCM ring | `pcm_host.c` (no random full-scale input crosses any ceiling; the walk sample by sample) |
| macOS devices | `PianoAudioDevice.cpp`, `AudioPcm.{h,c}`, the dsp transport in `AudioDsp.cpp` | §5 | KC link + `check-audio2-family.py` |

### 8. Bring-up ladder, test plan and effort

RAM boots only, cable to the Mac, owner present, `piano-reset-after` as the backstop. Each level adds writes only after the previous
level's log was read. On SM8750 the LPASS clocks are DSP (PRM) resources, so the DSP link comes before the clocks; the speaker
"link" is TDM, which only clocks while the device graph runs, so link and graph open are one level. Effort = agent work + owner boots.

Renumbered 2026-11-11: the macOS devices moved down to level 3 on a null transport, so the HAL side is tested before any audio
write to the hardware; the hardware levels moved up by one (old 3-6 are now 4-7, old 7 is 8 = the devices on the DSP transport).

| Level | What | Pass | Effort |
|---|---|---|---|
| 1 (built) | survey: TLMM (bus, resets, interrupts, TDM pins), SMMU 0x1001/0x1041 | §8.1's log; nothing written | done; 1 boot |
| 2 (built) DSP link | with `piano-power=2`: `adsp_apps` registered (answering the DSP's open), PianoPower's health watched, `APM_CMD_GET_SPF_STATE` (§8.2) | "dsp: APM ready (status 1)"; no other command; charging unaffected | done (host); 1-2 boots |
| 3 (built) macOS devices | "Speaker" and "Mic" IOAudio2Devices on the null transport (§8.3) | the HAL lists both; `say`/`afplay` run to the end (silently); the engines' counters move | done (host); 1 boot |
| 4 (built) LPASS clocks/power | PRM through the sequencer from the port set's PRM port: the TDM bit clock 6.144 MHz (`SEC_TDM_IBIT` 0x202, attribute 1) requested and released; then the macro and dcodec votes and the VA mclk (TX core mclk 0x30c, 19.2 MHz), the VA macro's CORE_ID and the LPI DMIC pins loaded while they hold, all released in reverse (§8.4) | PRM answers 0 for every request and release; CORE_ID with the VA macro bit; `level 4: passed` | done (host); 1-2 boots |
| 5 (built) amplifiers | GENI hub SE0 on gpio64/65, resets held 10 ms and released, `fs19xx_probe` x 4; the owner's preset from the ESP (§10.3: the stock file only, `fsm_find` x 4), `fs19xx_configure` x 4, status read, all four held in reset again at the end (§8.5); runs without the DSP too | DEVID 0x2900 x 4, the preset "the stock file", container ok, "0 changed by the safety filter" or a plausible count, PWDN (PWRCTRL bit 0) set on all four | done (host); 1-2 boots |
| 6 (built) TDM link + graphs | TDM pins muxed (`sec-tdm-default-state`), the four PCM stream ids through bypass, the audio slice zeroed, the speaker plan with the amplifiers left down and 2 s of silence (their status every 100 ms), undone; the microphone plan to its prepares, undone; the pins given back (§8.6) | every command answers 0; the unwind answers 0 too; every period returned; the amplifiers' CLKS (and perhaps PLLS) bits appear while the device graph runs, PWDN stays set | done (host); 1-2 boots |
| 7 (built) test tone | only with `piano-audio-tone=1`: the speaker plan with the amplifiers started muted at gain 160, unmuted after 4 silent periods came back; the walk (1 kHz at -20 dBFS, 600 ms in each slot TL, TR, BL, BR, 150 ms apart: 2.4 s of tone) through the chain and the pump; the guard (5 s watchdog, the group check every 100 ms, a refused or late period, quiet, PianoPower's health); zeros, the amplifiers down, the plan undone, held in reset (§8.7) | WRITE_DONE for every period, STATUS equal on all four, audible on each speaker in turn (someone listens: the slot order by ear), `level 7: passed`, PWDN after | done (host); 1-2 boots, attended |
| 8 (built) macOS device on the DSP | §5's built paragraph: the dsp transport's ring, the speaker plan at the first sound, the pump, the chain, down after silence; gain 160, full scale at -20 dBFS (§8.9) | `say` and `afplay` play from all four speakers, quietly; nothing after the sound ends; `live: speaker: ... down` 3 s later | done (host); 1-2 boots, attended |
| 9 (built) volume/mute | the playing gain up to 231, full scale up to -1 dBFS (`piano-audio-gain`, `-ceiling`); the HAL's volume on the samples; the kernel's master volume and mute (`piano-audio-volume`, the Speaker's properties), ramped; mute = fade-out, the amplifiers muted, down after `-idle` | the volume slider and keys change the loudness (the HAL's); no click at start/stop; the caps hold at maximum | done (host); 1-2 boots, attended |
| 10 (built) microphones | the capture plan: the VA votes and mclk, the mic graphs, the VA macro's DMIC path (selected LPI pins and pair clocks, the macro clock, selectable DEC0, DEC1 <- DMIC2, the high-pass at 150 Hz, gain 124, DMIC clocks 2.4 MHz) between the prepares and the starts; the capture pump; the first 100 ms dropped; the Mic device on the dsp transport | `tools/mic-capture-check.py` criteria (live, not clipped, >= -60 dBFS, non-flat) on a recording; Voice Memos | done (host); 2-3 boots |
| 11 USB-C / Bluetooth | wired: USB host mode + a USB audio class path (option A's family) or the analog switch if a codec exists; Bluetooth with its own page | later | - |

Totals: levels 1-10 are built and host-tested; 1-3 passed on the tablet. Left: the boots of §8.8 (two unattended, then the attended
tone and desktop boots), the fixes they ask for, then USB-C / Bluetooth audio.

#### 8.1 Level 1 test image

```sh
PIANO_EXTRA_ARGS="piano-usb=2 piano-audio=1" PIANO_RESET_AFTER=300 tooling/k27/build-native-image.sh   # out/ram/boot-piano-macos-ram-A-bundled.img
python3 tooling/bootimg/verify-ram-images.py out/ram/build-A-bundled.json                                 # PASS
```

Read the lines live with `tooling/native/usb-console.py` (`piano-usb=2`), or `grep PianoAudio` in the run's `xnu-console.txt`.
Adding `piano-power=2 piano-power-write=0` also shows the DSP opening `adsp_apps` again (PianoPower's "open:" line). Expected (the
likely hand-over: nothing has touched audio since reset):

```
PianoAudio: start: piano-audio=1 smmu=1 delay=0 repeat=0 samples=3 (4 x FS19xx on i2c hub 0 0x980000, secondary TDM on gpio121-124)
PianoAudio: level 1: loads only, nothing written
PianoAudio: stage 1: TLMM: the amplifiers' bus, reset and interrupt pins, the TDM pins (read only)
PianoAudio: pin hub0 SDA gpio64: cfg ........ io ........: function N pull up 2 mA output disabled, out 0 in 1   (14 pin lines)
PianoAudio: amp Top Left 0x35 slot 0: reset gpio129 held in shutdown (driven low), function 0, reads 0; irq gpio84 GPIO, reads 1 (active low)   (4 amp lines)
PianoAudio: bus i2c hub 0 (i2c@980000): SDA gpio64 function N, SCL gpio65 function N: both on an alternate function (the hub's), pull-ups on, idle (both high)
PianoAudio: TDM (LPAIF secondary, i2s1): sck 0 data0 0 ws 0 data1 0: all four on GPIO (not muxed: a later level sets sec-tdm-default-state)
PianoAudio: stage 2: SMMU streams 0x1001/0x1041, the DSP's PCM buffers (read only)
PianoAudio: SMMU idr0 ........ idr1 60000053: N stream-match groups, 83 banks, 128 pages
PianoAudio: SMMU stream 0x1001: no stream-match entry (the firmware left none)   (or: group G smr ........ (id 0x1001 mask 0x80) s2cr ........ (bypass, bank B))
PianoAudio: SMMU stream 0x1041: ...
PianoAudio: stage 3: the LPASS blocks: not read (their clocks are the DSP's; nothing here says whether they run)
PianoAudio: LPASS not read: WSA2 macro 0x6aa0000 (DT disabled), WSA2 SoundWire 0x6ab0000 (DT disabled), ..., LPI TLMM 0x7760000 (DT okay)
PianoAudio: summary: resets(TL,TR,BL,BR) HHHH irq 1111 bus hub/idle tdm-muxed 0/4 smmu 0x1001 none 0x1041 none
PianoAudio: verdict: all four amplifiers are held in shutdown (reset driven low): level 5 must release them (reset high) before a bus probe
PianoAudio: stage 4: survey done
PianoAudio: survey done: N MMIO loads, 0 stores; 15 pages mapped, 0 map failures
```

Reset letters: H held (driven low), R released (driven high), U undriven (input), O other function. Read from it: who holds the
amplifiers in reset and where (the verdict line), whether the hub pins are muxed with pull-ups and idle before level 5 configures them, the i2s1 function number if any boot stage set it (else level 6 takes it from the SoC's
pinctrl table), and what the firmware left for streams 0x1001/0x1041 (pass-through bypass as on sheng, a hypervisor bank, or
nothing: this decides level 7's addressing). A hang right after "stage 2" means the SMMU global page is not readable from EL1:
rerun with `piano-audio-smmu=0` (the TLMM part reads the same pages PianoPower reads on every boot).

#### 8.2 Level 2: the DSP link (next tablet test)

Charged battery, cable attached, owner present; PianoPower's writes off for the first run:

```sh
PIANO_EXTRA_ARGS="piano-usb=2 piano-power=2 piano-power-write=0 piano-audio=2" PIANO_RESET_AFTER=600 tooling/k27/build-native-image.sh
python3 tooling/bootimg/verify-ram-images.py out/ram/build-A-bundled.json                                 # PASS
```

Expected, after level 1's lines (times vary; the DSP opens `adsp_apps` early, PianoPower's GLINK keeps that open until we register):

```
PianoAudio: stage 5: the DSP link: adsp_apps, PianoPower's health, the APM readiness query (nothing else is sent)
PianoAudio: dsp: channel adsp_apps registered (20 x 512-byte intents; the DSP opens it, we answer)
PianoAudio: dsp: channel adsp_apps not up (PianoPower stage S, dsp_up 0, charger_pd 0 gen 0, link gen 0, quiet 0)   (until the DSP runs)
PianoAudio: dsp: guard wait
PianoAudio: dsp: channel adsp_apps up (PianoPower stage 20, dsp_up 1, charger_pd 0x1fffffff gen 1, link gen 0, quiet 0)
PianoAudio: dsp: guard run                                                            (20 s after the charger domain came up)
PianoAudio: dsp: APM_CMD_GET_SPF_STATE 1 sent (so far: 0 answers, last state 0, 0 refused, 0 timeouts)
PianoAudio: dsp: APM ready (status 1) after 1 queries, N ms after the first; inbox dropped 0
PianoAudio: stage 6: the DSP link: APM ready
```

Pass: "APM ready"; PianoPower's own lines unchanged against a run without `piano-audio` (charger readings, no `fatal`, link
generation 0, quiet raised and released as before). Read from a failure: "not ready after 10 queries" (the audio PD not up: the
locator's `msm/adsp/audio_pd` line in PianoPower's log), "no answer within 300 s" with the channel up (the APM does not answer port
1: the ports question of §10.10), "stopped for the rest of the boot: ..." (the reason and the crash string; then charging is the
first thing to check). `ioreg -l | grep piano-audio-dsp` shows the summary.

#### 8.3 Level 3: the macOS devices on the null transport (next tablet test, independent of the DSP)

```sh
PIANO_EXTRA_ARGS="piano-usb=2 piano-audio=3 piano-audio-dsp=0" tooling/k27/build-native-image.sh   # or with level 2's arguments too
```

Expected: `PianoAudio: devices: Speaker and Mic as IOAudio2Devices on the null transport (silence: nothing reaches the hardware)`.
Then, in the booted system: `ioreg -l | grep -E '"device UID"|piano-audio-transport'` (Speaker, Mic, null); `system_profiler
SPAudioDataType` lists both; Sound settings offers "Speaker" as output and "Mic" as input; `say hello` and `afplay` of a short file
run to the end in their real time (silently); Voice Memos records silence. `piano_audio_dev_periods`/`_played` (kernel globals, in
the post-mortem) grow while something plays and stop with it. A failure line `none (stage -2: ...)` means IOAudio2Family's classes
were not found at run time (the static check passed, so the family kext did not load: `kextstat | grep IOAudio2`). Side benefit,
known from the VM-era audio kext: with a default output device WebKit's media player works.

#### 8.4 Level 4: the LPASS clocks through PRM

After level 2's lines (now with the port set: `dsp: GPR ports: set 0 (Ubuntu: ...): APM from 0x1, PRM from 0x2, data from
0x10000000` and `APM_CMD_GET_SPF_STATE 1 sent from port 0x1 ...`). Every command has a `->` line (step, opcode, bytes, token, port)
and a `<-` line (done, or the status); these are the lines the host test's DSP model produces, the kext prints them with the
`PianoAudio: ` prefix:

```
PianoAudio: stage 7: levels 4 and up on the DSP link
PianoAudio: levels 4-4: ports Ubuntu (APM 0x1, PRM 0x2, data 0x10000000); the DSP link is up; preset the stock file only; tone off
PianoAudio: level 4: the LPASS clocks are the DSP's: requested and released through its resource manager (PRM, port 0x2)
PianoAudio: plan TDM bit clock: 1 steps, one at a time (APM from port 0x1, PRM from port 0x2)
PianoAudio: dsp: -> tdm bit clock 6.144 MHz (PRM REQUEST, 76 bytes, token 0x1000, from port 0x2)
PianoAudio: dsp: <- tdm bit clock 6.144 MHz: done in N ms
PianoAudio: level 4: the TDM bit clock is granted (6.144 MHz); releasing it
PianoAudio: dsp: -> undo: tdm bit clock 6.144 MHz (PRM RELEASE, 64 bytes, token 0x1100, from port 0x2)
PianoAudio: dsp: <- undo: tdm bit clock 6.144 MHz: done in N ms
PianoAudio: plan VA macro clocks: 3 steps, one at a time (APM from port 0x1, PRM from port 0x2)
PianoAudio: dsp: -> LPASS macro vote (PRM REQUEST, 60 bytes, token 0x2000, from port 0x2)          ... <- done
PianoAudio: dsp: -> LPASS digital codec vote (PRM REQUEST, 60 bytes, token 0x2001, from port 0x2)  ... <- done
PianoAudio: dsp: -> VA macro mclk 19.2 MHz (TX core mclk) (PRM REQUEST, 76 bytes, token 0x2002, from port 0x2)  ... <- done
PianoAudio: level 4: both votes and the VA mclk granted: the VA macro's and the LPI DMIC pins' registers (loads only)
PianoAudio: lpass: VA macro CORE_ID ........ ........ ........ ........: revision M.m step s, a VA macro
PianoAudio: lpass: LPI gpio6: CFG ........ VALUE ........: function F, pull P, N mA, output disabled, in V   (8 lines: 6 7 8 9 12 13 17 18)
PianoAudio: dsp: -> undo: VA macro mclk 19.2 MHz (TX core mclk) (PRM RELEASE, 64 bytes, token 0x2102, from port 0x2)  (then the two votes)
PianoAudio: level 4: passed: the bit clock, both votes and the VA mclk granted and released
PianoAudio: levels done in N ms: 8 packets sent, 8 received, 0 ignored, 0 unanswered, 0 times the queue was full
PianoAudio: levels: 4 passed; bus unused (0 transfers, 0 errors); preset not read; SMMU not set; DMA not mapped
PianoAudio: stage 8: levels done
```

Read from a failure: `<- tdm bit clock 6.144 MHz: status 0x..` (the PRM refused: no other DSP command follows in this boot; first
suspect the PRM port, then the attribute), `no answer to tdm bit clock ... within 2000 ms: undoing what was done, that step too` (the
release goes out anyway: nobody serves that PRM port; rerun with `piano-audio-ports=1`, sheng's PRM port is the same 2, or
`piano-audio-ports=2` for SunUEFI's 7), `CORE_ID 00000000 ...` or `NO VA macro bit` with both votes granted (the votes do not clock
the macro: level 10's problem, not level 6's). A hang right after the `lpass:` announcement means a VA or LPI load stalled: rerun
with `piano-audio-lpass-read=0` (the clocks alone).

#### 8.5 Level 5: the amplifiers, powered down

The preset (§10.3) is the owner's own stock `fs19xx.fsm` (the file of the tablet's odm_a, as the Ubuntu install carries it at
`/lib/firmware/foursemi/piano/fs19xx.fsm`). The Ubuntu project checkout carries a copy at `firmware/foursemi/piano/fs19xx.fsm`
with the stock size of 4348 bytes and SHA-256, and
`tooling/k27/build-native-piano-audio.sh` stages it by itself into the ignored `out/firmware/PianoAudio/fs19xx.fsm` for the kext's
pin (`PIANO_AUDIO_PRESET=FILE` names another copy, and the build stops if the file fails the stock identity check).
A RAM image built with `PIANO_FW_ADDON=1` then carries it in its addon (the loader takes it from there before the ESP), so no ESP
write is needed. Without a preset, level 5 reports `preset: none: ...` and holds the four amplifiers in reset.

Expected (the level 1 lines first; then):

```
PianoAudio: level 2: the DSP link skipped (piano-audio-dsp=0)
PianoAudio: stage 7: level 5 alone (no DSP link: levels 4, 6 and 7 need it)
PianoAudio: bus: GENI I2C hub SE0 400 kHz FIFO, GPIO64/65 CTL 00002007/00002007
PianoFirmware: EFI/UniXNU/firmware/PianoAudio/fs19xx.fsm: the boot's addon, 4348 bytes (addon: ok)     (the shared loader's own line)
PianoAudio: preset: EFI/UniXNU/firmware/PianoAudio/fs19xx.fsm from the boot's addon: 4348 bytes, the stock file (the pin's SHA-256) (addon: ok)
PianoAudio: levels 4-5: ports Ubuntu (...); no DSP link (level 5 only); preset the stock file only; tone off
PianoAudio: level 5: the amplifiers: resets held 10 ms and released, each probed, configured from the preset, left powered down and muted
PianoAudio: reset Top Left gpio129: CTL ........ IO ........ as found (held) -> CTL ........, driven          (4 lines, one per reset pin)
PianoAudio: amp Top Left 0x35 (slot 0): DEVID 0x2900 REVID 0x..          (x 4: Top Right 0x37, Bottom Left 0x34, Bottom Right 0x36)
PianoAudio: preset: 4348 bytes, the stock fs19xx.fsm (OS3.0.303.0, SHA-256 as Ubuntu publishes it); container ok; ok
PianoAudio: amp Top Left: configured: N writes, N reads, N changed by the safety filter, 0 unknown units, N waits missed, N OTP key writes   (x 4)
PianoAudio: amp Top Left: STATUS 0x.... (...) PWRCTRL 0x...1 SYSCTRL 0x0000 VOLCTRL 0x.... DACCTRL 0x.3.. : powered down   (x 4)
PianoAudio: the amplifiers muted, powered down and held in reset
PianoAudio: level 4: skipped: needs the DSP link (piano-power=2, level 2's APM ready)
PianoAudio: level 5: passed: four FS19xx answered, configured from the preset, powered down and muted
PianoAudio: levels: 4 skipped, 5 passed; bus GENI SE0 (N transfers, N errors) no-acks N reset N/T; preset EFI/UniXNU/piano-fs19xx.fsm: ...; SMMU not set; DMA not mapped
```

Read from it: the four DEVIDs (0x2900; any other high byte is refused), the counters of the safety filter (the stock preset's own
power, mute and gain units, each one kept powered down, muted, capped), `waits missed` (a preset wait whose field never matched while
powered down: counted, not an error), STATUS (compared across the four, not judged alone).

Level 5 takes the shared GCC vote lock and requests the hub S-AHB, core and SE0 clocks. PianoA830 handles the active
`qup-core` and `qup-config` requests. The owner keeps these votes through live operation. SE0 must have I2C firmware at
handover, as the Ubuntu hub has no firmware file specified. A setup failure leaves the bus unavailable and fails level 5.
The FIFO carries the register first, then the high and low bytes on a write. A read uses a held WRITE and a repeated START
followed by READ. Hardware generates each data and clock edge. The owner can still be delayed between commands.

Read `machdep.piano_audio_amps` after first playback on each cold boot. Compare the cumulative counts to the levels line.
A transfer means one register operation, including each separate repeat. Errors include timeouts and protocol failures.
Only target NACKs count in `no-acks`. The controller ends a successful read with its own NACK. The `reset N/T` subset
covers an I2CR write reaching the final byte and the immediate same-device PWRCTRL read, whose replies Linux ignores.
Report raw no-acks/transfers and (no-acks − N)/(transfers − T). Probe misses stay in the latter.
Require ten cold boots with four working slots, levels 5/6 passing, audible first playback and zero raw target NACKs.
Linux documents an unanswered reset request but gives no numeric rate. The adjusted rate helps diagnose a miss.
A boot with no traffic cannot pass.

#### 8.6 Level 6: the graphs with silence, the microphone graphs opened and closed

Expected after levels 4 and 5 (as above, now on the DSP link):

```
PianoAudio: level 6: the TDM pins, the DSP's PCM streams, the buffers in the audio slice, then the speaker plan with the amplifiers left down and a silent stream
PianoAudio: TDM: gpio121-124 to i2s1 (function 1, 8 mA, no bias) (CTL 000000c4 000000c4 000000c4 000000c4)
PianoAudio: SMMU stream 0x1001: free slot G (smr 00000000 s2cr 00000000) bank 81      (or: existing entry ..., already bypasses)
PianoAudio: SMMU stream 0x1001: through a bypass bank now                             (x 4: 0x1081, 0x1041, 0x1061)
PianoAudio: plan speaker (level 6: the amplifiers stay down): 15 steps, one at a time (APM from port 0x1, PRM from port 0x2)
PianoAudio: dsp: -> tdm bit clock 6.144 MHz (PRM REQUEST, 76 bytes, token 0x3000, from port 0x2)
PianoAudio: dsp: -> open speaker device graph (GRAPH_OPEN, 392 bytes, token 0x3001, from port 0x1)
PianoAudio: dsp: -> device logger (SET_CFG, 68 bytes ...)  device MFC (72)  device TDM interface (144)
PianoAudio: dsp: -> open playback stream graph (GRAPH_OPEN, 456 bytes, token 0x3005, from port 0x1)
PianoAudio: dsp: -> stream shared memory format (88)  stream decoder and converter (136)  stream logger (68)
PianoAudio: dsp: -> map the period buffer (MEM_MAP, 60 bytes, token 0x3009, from port 0x1)
PianoAudio: dsp: <- map the period buffer: done in N ms (map handle)
PianoAudio: dsp: -> prepare device, prepare stream, start device (bit clock runs), start stream (64 bytes each)   ... each <- done
PianoAudio: plan: amplifiers on: not at level 6 (they stay configured, muted and powered down)
PianoAudio: stream: silence (the amplifiers stay down): 10 ms periods of 3840 bytes, 8 slots, 6 in flight, WRITE from port 0x10000000, buffer 0x9bb00000 (DSP address 0x19bb00000), handle 0x..., watchdog 4000 ms
PianoAudio: amp Top Left: first STATUS 0x0040 (CLKS) PWRCTRL 0x0001 DIGSTAT 0x0000 at +N ms     (x 4; "now" lines when a bit changes)
PianoAudio: stream: done after 20xx ms: ~200 periods sent, the same returned, 0 late, 0 errors; 0 frames of tone, peak 0 (ceiling 3276): undoing the plan, the amplifiers first
PianoAudio: plan: amplifiers off: all four muted and powered down
PianoAudio: dsp: -> undo: start stream (GRAPH_STOP ...), start device (GRAPH_STOP), map (MEM_UNMAP, 44 bytes), the two GRAPH_CLOSEs, the bit clock (PRM RELEASE)
PianoAudio: level 6: the microphone graphs: the VA clocks, open, configure, map, prepare; then all undone (no capture yet)
PianoAudio: dsp: -> open mic device graph (GRAPH_OPEN, 344 bytes ...)  mic device VA TX0 codec DMA (152)  mic device logger (68)
PianoAudio: dsp: -> open capture stream graph (GRAPH_OPEN, 504 bytes ...)  capture MFC, converter and encoder (168)  capture logger (68)
PianoAudio: dsp: -> map the capture buffer (MEM_MAP, 60 bytes ...), prepare mic device, prepare capture
PianoAudio: level 6: the microphone graphs are open and prepared; closing them
PianoAudio: TDM: gpio121-124 given back as found (CTL ........ ...)
PianoAudio: level 6: passed: the speaker plan up and down, a silent stream, the mic graphs opened and closed
PianoAudio: levels: 4 passed, 5 passed, 6 passed; bus GENI SE0 (...) no-acks N reset N/T; preset ...; SMMU 0x1001 bypass, 0x1081 bypass, 0x1041 bypass, 0x1061 bypass; DMA zeroed and unmapped
```

Read from it: whether the DSP takes piano's graphs (a refused GRAPH_OPEN with its status: the first suspect is the module list or
the WR_SH port, §3), the map handle (a DSP that cannot reach the slice through the bypassed stream refuses the map or later returns
no period: `STOPPED: late period`), every period returned in time (the DSP renders the stream: the clocks run), and the amplifiers'
STATUS while the device graph runs: CLKS (bit 6) appearing is the TDM bit clock reaching them (sync mode and slot width right enough
for their clock detector; §10.11 if not). A refused SMMU plan (`the stream sits in a masked stream-match group`) means someone left
the DT's masked entry: level 6 fails with no SMMU write; `piano-audio-smmu=0` then tries with the entry as it is.

#### 8.7 Level 7: the tone walk (attended: someone listens)

The tone walk requires an attended run on a charged tablet with the cable attached and `piano-audio-tone=1`.

Expected after levels 4-6:

```
PianoAudio: level 7: the tone walk: the speaker plan with the amplifiers started muted at gain 160, unmuted after 4 silent periods
PianoAudio: plan speaker (level 7: the tone walk): 15 steps, ...                         (the same 14 commands as level 6, tokens 0x7000...)
PianoAudio: plan: amplifiers on: all four powered up MUTED, gain 160 (-35.6 dB), 48 kHz from the 6.144 MHz bit clock
PianoAudio: stream: the tone walk (silence first, the amplifiers muted): ..., watchdog 5000 ms
PianoAudio: amp Top Left: first STATUS 0x.... (PLLS CLKS ...) PWRCTRL 0x0000 DIGSTAT 0x.... at +N ms    (x 4)
PianoAudio: stream: 4 silent periods returned: the amplifiers unmuted; the walk starts (slots 0xf, 600 ms each, 150 ms apart, -20 dBFS)
           (heard: a 1 kHz tone from the top left, the top right, the bottom left, the bottom right speaker, in that order, 0.6 s each)
PianoAudio: stream: done after ~3000 ms: ~300 periods sent, the same returned, 0 late, 0 errors; 115200 frames of tone, peak 3276 (ceiling 3276): undoing the plan, the amplifiers first
PianoAudio: plan: amplifiers off: all four muted and powered down
PianoAudio: the amplifiers muted, powered down and held in reset
PianoAudio: level 7: passed: the walk played through; the amplifiers down; the plan undone
```

The listener notes, per tone, which speaker sounded (landscape, front camera on top). Pass: four tones, one speaker each, in the order
TL, TR, BL, BR, none distorted, nothing after the last one (no click at the end either). A different order is a slot mapping to fix
(the preset's slot registers or the MFC's map: note it; nothing is unsafe about it). Stopped early: the `stream: STOPPED: <reason>`
line names it (watchdog, DSP error, late period, amplifier status, quiet, or the guard's line before it) and the amplifiers were muted
and powered down at that moment. Only one speaker: `piano-audio-tone-mask=1` (TL alone) and so on for a second run.

#### 8.8 The batched tablet test list (levels 1-10)

The installed-profile release proof exercises speaker playback and microphone capture with the staged firmware.

#### 8.9 Levels 8-10: the macOS devices on the DSP

Expected after levels 4-6 (and 7) passed, with `piano-audio=8` (the devices thread has published them on the dsp transport):

```
PianoAudio: levels 8-8: the Speaker on the DSP for the rest of the boot (SOUND from the speakers once levels 4-6 passed); the dsp transport
PianoAudio: devices: Speaker and Mic as IOAudio2Devices on the dsp transport (the speakers once levels 4-6 passed and the speaker plan runs; silence until then)
PianoAudio: the amplifiers stay configured, muted and powered down, the TDM pins muxed: levels 8 and up take them over
PianoAudio: levels 8-8: the macOS devices on the DSP (the hardware of levels 5 and 6 kept)
PianoAudio: live: level 8: the Speaker on the DSP: playing gain 160 (-35.6 dB, cap 160), ceiling 3276 (max 3276), master volume off (level 9); down after 3000 ms without sound; ports Ubuntu
                (nothing more until something plays: a device that runs with silence brings nothing up)
PianoAudio: live: speaker: sound from the Speaker device: the speaker plan (start 1)
PianoAudio: live: dsp: -> tdm bit clock 6.144 MHz (PRM REQUEST, 76 bytes, token 0x8000, from port 0x2)   ... <- done   (the 14 commands of §8.6)
PianoAudio: live: amplifiers on: all four powered up MUTED, gain 160 (-35.6 dB)
PianoAudio: live: speaker: stream up: 10 ms periods, 4 in flight, the ring's target 960 frames; ceiling 3276, gain 160; 4 silent periods first, the amplifiers muted
PianoAudio: live: speaker: 4 periods returned: the amplifiers unmuted, the sound fades in
                (heard: the sound, quietly, from all four speakers; left on TL + BL, right on TR + BR)
PianoAudio: live: speaker: silence: faded to silence, the amplifiers muted; down after 3000 ms more without sound
PianoAudio: live: speaker: no sound for 3000 ms: down after N ms (N periods, N with sound, 0 underruns, 0 skips, 0 frames dropped, 0 repeated; peak P of ceiling 3276): the plan undone, the amplifiers first
PianoAudio: live: amplifiers off: all four muted and powered down
PianoAudio: live: dsp: -> undo: start stream (GRAPH_STOP ...) ... (the six undo commands)
PianoAudio: live: speaker: down
```

`ioreg -l | grep piano-audio-live` shows the paths' states and counters (updated when a state changes); `piano_audio_live_word`
(post-mortem) the speaker's state | the mic's << 4 | the speaker's mode << 8 | its starts << 16. Read from a failure: `live: speaker:
the plan failed at <step> (status ...)` (a DSP refusal at bring-up: the same suspects as level 6, which passed in the same boot, so
first a state level 6 left behind), `STOPPED: late period` (the live thread did not refill in 250 ms: it comes back with the next
sound; three times and the path is off), `STOPPED: DSP error` (off for the boot: the line before it names the period's status), `amplifier status` (the path comes back
on the amplifiers that work; `sysctl machdep.piano_audio_amps` names the lost one), `underruns` growing while sound plays (the device's engine fell behind: the
`piano_audio_dev_late` count), `frames dropped` / `repeated` growing by more than a few a minute (the two clocks disagree more than
§10.18 assumes). Level 9 adds `piano-audio-gain` (up to 231) and `piano-audio-ceiling` (full scale at -DB dBFS, at most -1 dBFS):
the first daily image uses 176 and 6 dB (about 15 dB under Ubuntu's UCM level); the HAL's volume works on top. The kernel's master
volume and mute can be set by root or the console user through the Speaker device's properties (`piano-audio-volume`,
`piano-audio-mute`; IORegistryEntrySetCFProperties on the IOAudio2Device whose `device UID` is Speaker; the Mic's are
`piano-audio-input-level` / `piano-audio-input-mute`). Anyone else is refused (`AudioClientGate.h`). Only HAL hosts
(driver-host entitlement and platform code) may open either device's user client; root is refused too, as IOAudio2Family refuses it. Level 10's Mic logs
`live: mic: the Mic device runs: the capture plan`, the DMIC path's register line (`mic: LPI gpio6-9 to dmic1/dmic2 (CFG 00000244
00000044 00000244 00000044 ...); VA macro: TX0 CTL 00000024 CFG0 000000d0 VOL 00000028 ... DMIC CTL 00000005 00000005, gain 124
(+40 dB)`), `live: mic: capture up`, and at the device's stop `live: mic: the Mic device stopped: down after N ms`.

### 9. Fallback

`piano-audio=0` (the default): nothing runs, macOS has no audio device (as today); the HAL and audiomxd idle. Sound meanwhile:
Ubuntu (reboot), or later AirPlay/Bluetooth from macOS.

### 10. Open questions and risks

1. **Sharing the DSP with the charger firmware.** One DSP image hosts `charger_pd` and `audio_pd`; PianoPower owns the DSP's life
   (firmware, PAS, SMP2P, GLINK, QRTR, the locator). Risk: a malformed graph that crashes the DSP takes the charger path down with
   it and nothing restarts it natively (no SSR): charging stops until reboot (and the PMIC is not reset by a warm reset,
   `charging.md` §6). So: host-tested packets only, one command at a time with its answer checked, stop at the first error or
   SMP2P fatal bit, first runs with `piano-power-write=0` on a charged battery. What audio must not do: start, stop or restart the
   DSP, vote its rails, or touch AOSS or PAS. The separate RPMh requests in §8.5 serve the I2C bus.
   **The PianoPower calls audio uses** (`package/include/PianoAdspContract.h`, on main since 2026-11-11; the descriptor names
   `com.unixnu.driver.PianoPower`, the KC resolves them by name):

   | Call | Where | How |
   |---|---|---|
   | `piano_adsp_channel("adsp_apps", 512, 20, 0, &client, ctx)` | level 2 (`AudioDsp.cpp`), once per boot | answering the DSP's open (it opens `adsp_apps` early; GLINK keeps that open for a late registration); 20 x 512-byte intents as the DT's `qcom,intents` |
   | `piano_adsp_send(ch, packet, n)` | every DSP command | one GPR packet (24-504 bytes, under `PIANO_ADSP_MAX_MESSAGE` 1056); -1 (queue full) is retried at the next tick, never waited out |
   | `PianoAdspClient.state` / `.receive` | PianoPower's DSP thread | `state` stores a flag; `receive` copies the packet into the inbox (64 x 512) and returns: no lock, no sleep |
   | `piano_adsp_health(&h)` | every 20 ms tick | the guard: wait until `dsp_up`, our channel up and `charger_pd` 0x1fffffff in its current generation and no `quiet`; once started, `quiet` and a restart of the charger domain stop nothing (W-667, section 20); a restarted DSP is waited for again; off for the boot at `fatal`, a new `fatal_reports`, a `crash` string, another `version`, and once started a new `link_generation` or `charger_generation` |

   Not needed by audio: the QRTR client ports (GPR rides its own GLINK channel), `piano_adsp_quiet()` (read through the health).
   Asked of nobody yet, shared with the sensors (`sensors.md` §10.1 D): one owner and one fixed range of DSP-addressable low memory
   (§10.4). A DSP-down event is the health's link generation; nothing else is needed from PianoPower for levels 2-10.
2. **Speaker damage.** No speaker protection runs (stock runs one on the TDM feedback; Ubuntu caps instead). The rules, now code
   (§7.1): amplifier gain a compile-time cap and hard limit of 231 (`FS19XX_GAIN_CAP`, a build error above 231), the preset's own power, mute and
   gain writes filtered, tests at 160 with tones <= -20 dBFS and <= 3 s (`audio_tone_init` and `audio_walk_init` refuse more;
   `audio_amps_start` caps the gain at 160 whatever is asked), only with `piano-audio-tone=1`, a 5 s watchdog
   (`audio_guard`), start muted (the plan powers the amplifiers last, `fs19xx_start(.., muted)`, the unmute after four silent
   periods came back, the chain fades in from silence),
   stop = fade-out, zeros, then the amplifiers shut down before the graphs stop (the plan's unwind order); any DSP error, late
   period or amplifier status change trips the guard; a DC blocker and a digital ceiling (-20 dBFS until level 9, never above
   -1 dBFS); no DSP volume module (the upstream one reaches +18 dB). The HAL's Apple speaker chain (option B) is not trusted as a
   limiter. Heat: no thermal driver; sessions attended.
3. **The amplifier preset.** `fs19xx.fsm` (TDM slot registers, per-speaker tables) is the stock file of odm_a: read at run time
   from the owner's own tablet, never committed, never disassembled. The parser (`fsm_check`/`fsm_find`) and the identity check
   (`audio_preset_is_stock`: 4348 bytes and the SHA-256 Ubuntu publishes for OS3.0.303.0.WPYCNXM) are done; a file that is not the
   stock one is refused unless the owner overrides it (`piano-audio-preset-any=1`). odm_a is a logical partition in `super` (LP
   metadata) holding an Android EROFS image whose files may be LZ4-compressed: a reader for it is a new filesystem in the kernel for
   one 4348-byte file, so the file is staged instead. **Decided 11-12: a pin of the shared firmware loader** (`kc-space.md` §6):
   the kext carries `PianoAudio/fs19xx.fsm` (4348 bytes, the published SHA-256: facts already in this repository, so the pin is
   committed, not private), `build-native-piano-audio.sh` stages the owner's copy into the ignored `out/firmware/PianoAudio/`
   (the Ubuntu project's `firmware/foursemi/piano/fs19xx.fsm` matches the stock size and hash, and
   `PIANO_AUDIO_PRESET=FILE` can supply another copy). RAM images
   built with `PIANO_FW_ADDON=1` carry it in their addon (the fw-T0 run of 11-12 booted with the addon) and `build-esp.py` places it at
   `EFI/UniXNU/firmware/PianoAudio/fs19xx.fsm`; the loader checks the size and the hash before PianoAudio sees a byte, and
   `audio_preset_check` its container and identity again. The older ESP copy (`build-esp.py --audio-preset FILE`,
   `EFI/UniXNU/piano-fs19xx.fsm`) stays as the second source and the only one for a non-stock preset. Never committed, never in a
   published image: RAM images that carry it are local, like every image with firmware in its addon. (level 5)
4. **A DSP-addressable buffer.** The DSP takes 32-bit addresses with the stream index above (`ar_dsp_address`; the plan refuses
   anything else); XNU's memory is above 4 GiB on piano. **Decided**: PianoDspMemory.h's audio slice (0x9bb00000 + 8 MiB, the
   `camera-2` carveout, see `sensors.md` §5), of which the first 128 KiB are mapped write-combined at level 6 (speaker periods at +0, capture at
   +64 KiB), refused if it ever overlapped XNU's window; the four PCM stream ids through bypass banks (as sheng; a translating bank
   reset sheng's board). Open: whether the DSP's accesses through the bypassed stream reach the carveout (level 6's map and periods
   show it; the sensors' S2 shows the same for their slice). (level 6)
5. **PRM clock IDs and the TDM parameter.** The TDM bit clock is PRM's `SEC_TDM_IBIT` 0x202 (the DT's index 37 = 0x25), attribute 1,
   from Ubuntu's q6prm; **the VA macro's mclk is the DT's clock 57, `TX_CORE_MCLK`, PRM 0x30c** at 19.2 MHz (not sheng's VA core
   0x307; DT, specification), its macro and dcodec votes PRM's hardware cores 1 and 2. One attempt each with Ubuntu's values (sheng
   needed a second attribute on its SM8550 firmware for the TX mclk: if level 4 shows a refusal there, that is the first variant to
   try). The TDM parameter `PARAM_ID_TDM_INTF_CFG` 0x0800101B and its field order from Ubuntu's audioreach (specification only).
   (levels 4, 6)
6. **The amplifiers' bus** uses GENI SE0 on gpio64/65 (§8.5). Both pins stay muxed with pull-ups.
   The i2s1 function of gpio121-124 is 1. The reset lines stay driven low at the end of a level 5 run.
7. The DMIC supply (no regulator in the VA macro's DT node) and the 150 Hz high-pass / start transient (SunUEFI's notes). (level 10)
8. Option B's private ABI: pinned to this macOS 27 build; an OS update means re-checking the device's selectors, or option C.
9. USB-C wired audio: whether a WCD939x is fitted (stock symbols say maybe, the DT says no) and USB host mode first. (later)
10. **The GPR source ports.** Ubuntu's piano kernel sends APM commands from port 1, PRM requests from port 2 and data from dynamic
    ports (0x10000000 up); sheng (SM8550) sent APM commands and data from 0x2001 but PRM requests from 2, the PRM's own port (its
    first vote from 0x2001 was refused with status 1, `AudioProbe.cpp`), and the K90 (SM8750) used 0x2001 for the APM; Project-
    SunUEFI's patch says its piano ADSP answered only ports 3 (APM) and 7 (PRM) and dropped port 1. **Now a boot argument**:
    `piano-audio-ports=0|1|2` (Ubuntu's by default: the one stack that plays on this tablet), and `piano-audio-ports-try=1` lets level
    2's readiness query (a read-only question) walk the other sets while nobody answers; every query and every command is logged
    with the port it left from, and levels 4-7 use the set the link answered on. A PRM request that is processed but answered to a
    port nobody reads would leave a clock on: the sequencer releases a request that got no answer as if it had run. (level 2)
11. **The TDM sync mode.** Value 1 (long sync in the TDM API) is Ubuntu's guess between the stock ACDB's two entries (1 and 0);
    `ArTdm.sync_mode` is a field. First suspect if the amplifiers' CLKS/PLLS bits do not settle at level 6.
12. **Packet sizes.** The capture stream's GRAPH_OPEN is 504 of GPR's 512 bytes; any added module needs a second packet or a
   larger intent (the DSP's receive intents for `adsp_apps` are its own; the K90 saw 128-byte intents on its firmware, which
   PianoPower's GLINK would have to split or request). (levels 6, 10)
13. **Stream-match groups and banks have no common owner yet.** Level 6 takes free stream-match groups and bypass banks the way
   PianoSensors (level 2) and PianoWifi (level 3) do, each kext from its own scan; two of them planning in the same instant could
   pick the same group (`video.md` §4.2 asks for one registry with a lock word). Until it exists, the audio runs of §8.8 do not
   combine `piano-audio>=6` with `piano-sensors>=2` or `piano-wifi>=3`. (level 6)
14. **LPASS loads.** Level 4 loads the VA macro's CORE_ID and the LPI DMIC pins only after both votes and the mclk were granted (sheng:
   register access needs the two votes); a load from a block that is still unclocked may stall the bus. `piano-audio-lpass-read=0`
   is the way around it. (level 4)
15. **The start order and the gain.** `fs19xx_start` follows Ubuntu's order (power up, then the gain, then the unmute): for the
   few hundred microseconds between the first two the amplifier holds whatever gain the preset left, capped at 231 by the filter,
   but its DAC is muted then (the unmute comes only after four silent periods, at gain 160). The host tests check every unmute and
   every write while unmuted against 160. (level 7)
16. **Time spent shutting down.** The way down mutes all four first, then powers each down with Ubuntu's 35 ms: about 150 ms on
   the audio thread before the graphs stop. Every period queued meanwhile is zeros (the buffer is zeroed at a stop for trouble).
17. **The tone level.** -20 dBFS at gain 160 (-35.6 dB) is Ubuntu's unattended limit; nothing here can make it louder (the walk's
   peak, the chain's ceiling and the gain cap are compile-time limits). Heat: 2.4 s of tone, once per boot. (level 7)
18. **Two clocks.** The macOS devices run on the host clock (mach time, 24 MHz), the DSP on the TDM's (6.144 MHz from LPASS). Both
   probably derive from the same crystal, so their ratio may be exact; if not, the ring's slow average moves and single frames slip
   (dropped or repeated, at most one a period, counted in `live: speaker: ... N frames dropped, N repeated`). 200 ppm costs about 10
   slips a second after a first 25 s; a device whose clock follows the DSP's (the engine paced by WRITE_DONE) would need none, at
   the cost of a HAL timeline with jitter. (levels 8, 10)
19. **The HAL's volume.** The devices publish no volume control (the VM-era device did not either): VirtualAudio is expected to
   scale the samples itself for the built-in speaker route, as the iOS-family stacks do (K90 research notes), so the volume slider
   and keys work above the kernel. If the attended run shows a greyed slider instead, the next step is the IOAudio2 "controls"
   dictionary (its keys read off the HAL as the device keys were, §5) with SetControlValue (selector 2) driving the master volume
   that `piano-audio-volume` sets today. (level 9)
20. **The first sound after silence.** The speaker plan comes up at the first period with sound (14 commands, the amplifiers' start
   over the former GPIO bus, four silent periods): about 150 ms of that sound are not heard; sounds within `piano-audio-idle` of the
   last keep the path up and lose nothing. A longer idle (`piano-audio-idle=30000`) trades that for the amplifiers and the DSP's
   graphs running 30 s after every sound (battery). (level 8)
21. **The VA macro's registers** (level 10) are facts read off Linux's VA macro and LPI pin drivers (offsets, fields, the power-up
   order with its waits); the DT's LPI node falls back to sm8650's pin table, whose DMIC functions are index 1 on gpio6-9. Not checked
   on hardware: the first level 10 run logs the registers as written and read back; a capture of zeros with every READ_DONE in time
   points at the macro (clock, mux, DMIC clock), one of noise only at the DMIC pins. An access while the DSP's votes are released
   could stall the bus: the DMIC path is set and undone only inside the capture plan, between the votes' request and release, and
   never after PianoPower's health went off. (level 10)
22. **A hard stop of levels 8-10** (the owner's stop without DSP commands) leaves the DSP's clocks and votes as they were (only the
   local undos run: the amplifiers held in reset, the DMIC path off). Not reached in normal use (the live paths run until the DSP's
   health stops them, and then the DSP is gone anyway). (levels 8-10)

### 11. Licence note

This repository's own packages are GPL-2.0-or-later (the vendored parts keep their own licences, NOTICE.md). Linux (q6apm, audioreach, gpr, q6prm and q6prm-clocks, q6dsp-lpass-clocks,
q6apm-lpass-dais, lpass-va-macro, the FS19xx driver, the piano machine driver sc8280xp.c, pinctrl-sm8750, pinctrl-msm, the LPASS
LPI pinctrl and its sm8650 table, ASoC's power sequence order) and Project-SunUEFI's kernel patches are GPL-2.0: specification only
(behaviour, IDs and register positions as facts; `AudioVa.c`'s offsets, fields, values and order are such facts, written fresh);
no code, comment or table is copied. hackios-xnu-kernel-k90 is APSL-2.0: facts only. UniXNU-sheng and
the VM-era audio kext are BSD-2-Clause-Patent and are reused with `UPSTREAM` records; AudioReach's topology macros and
engine headers (BSD-3-Clause / BSD-3-Clause-Clear) supply IDs and layouts with attribution. No Qualcomm or FourSemi binary is
reverse engineered. The DSP firmware, the amplifier preset and any topology or ACDB file are data read at run time from the
owner's own tablet (or a staged copy under the ignored `out/`), never committed; the host tests use a synthetic preset container
with made-up register data and models of the DSP and the amplifiers, no recorded vendor data.


#### Mic delivery controls (source and host validation, 2026-11-17)

The existing level-10 path now publishes independent input/main level and mute
controls (`inpt`, mono channel 1). Selector 2 preserves the caller's scalar
representation and sends the input-scoped `cval` update. The input callback
never changes speaker volume, the VA gain, graph, clocks or HAL ring geometry.
Digital level/mute runs after the mono FIFO read and before the mapped input
ring; muted capture continues draining. Raw 1..100 maps linearly from -35.64
to 0 dB; raw 0 is exact silence (the finite advertised dB floor is -36 dB).
At raw 50 the multiplier is 4125/32767, approximately -18 dB. Mute is exact zero.

Capture completions check origin, slot/token/handle, bounds and stereo-frame
alignment. Valid short and zero-byte replies are counted by actual returned
size; padding is never treated as PCM. Bounded per-run diagnostics distinguish
DEC0/DEC1/mono data, settle zeros, FIFO losses, active versus idle-tail drops,
HAL delivery, requested mute and unavailable/fault silence. HAL and DSP runs
have separate counters; stop/restart is covered by the host model.

`tooling/native/piano-audio-probe.c PHASE input [LEVEL [MUTE]]` selects UID
`Mic`, reads input controls/format/timing and optionally writes/reads back the
input controls. Missing controls or failed writes fail the probe. With no
`input` argument it retains the output snapshot behavior. These changes are
host-verified; actual app recording, physical PCM and resource release still
require the instrumented level-10 tablet acceptance.

#### Selectable mic route

The stock piano mixer maps main/top to DMIC4, back to DMIC6, side-top to
DMIC0 and side-bottom to DMIC2. DEC1 always uses DMIC2. Route 2 uses the
DMIC2/3 clock and pins once. The audio graph still returns two S16 channels
per 10 ms period. Route -1 averages DEC0 and DEC1 with signed truncation
toward zero. Each explicit DMIC route sends DEC0 alone to the mono FIFO.
The input control and HAL timing contracts are the same for all routes.

`machdep.piano_audio_mic_route` and `machdep.piano_audio_mic_route_diag` read
back the requested values. A write queues a request while the input engine
is stopped and the mic graph, VA, mapping and votes have been released.
Writes return `EBUSY` during input or release and `EINVAL` for unsupported
values. The owner thread applies requests at that boundary with no MMIO.
Read `machdep.piano_audio_mic_route_state` for requested/applied settings,
generation and `stopped 1` before opening input. If StartIO wins the race
with application of a pending request, that input run uses the previous
applied route. Output can run throughout the switch. The console records
`mic-route1: apply`, `mic-route1: start`, `mic-route1: on`, the pin and
decimator readbacks, and `mic release:` with generation.

With diagnostics enabled and applied, a root operator can write 1 to
`machdep.piano_audio_mic_route_record` while stopped to arm one pre-mix
window for the next input run. It excludes the first 100 ms and is bounded
by eight seconds from DSP capture-up and 384,000 stereo frames. The completed
window can be copied with `sudo sysctl -b machdep.piano_audio_mic_route_pcm`.
An unarmed boot and an in-progress window produce zero bytes. Writing 0
to the record control when stopped discards the window. A changed route or
diagnostic setting also clears it. See `tooling/native/piano-mic-diag.md`
for local decoding and the distinction between pre-mix, driver and app evidence.
Host verification covers the route changes. Physical mic acceptance requires
a live run and a separately authorized application recording.

#### mic-dual1: the two-decimator Mic (2026-11-30)

The capture graph, DMA and period pump were already stereo (DEC0 and DEC1,
two S16 channels per 10 ms period); the driver mixed them to mono at the last
hop and published a 1-channel input stream. With `machdep.piano_audio_mic_dual=1`
(root; registered once the Mic path can run) the Mic FIFO carries DEC0 and DEC1
as two channels and the device publishes 2-channel S16 48 kHz — the stock
`va-mic-dmic` pair (Ubuntu UCM `Mic`: VA DEC0 <- DMIC0, side-top, DEC1 <- DMIC2,
side-bottom, gain 124, 2-channel capture; Android records the same pair as
`speaker-dmic-endfire` and exposes `LAYOUT_FRONT_BACK`). Nothing in the hardware
path changes: same VA bring-up, pins (LPI gpio6-9 at 4 mA), 2.4 MHz DMIC clock
(divider 4), decimator gain and 150 Hz high-pass gate on both decimators, same
capture plan and pump; only the period's last hop differs.

The mode is a content switch, safe to flip live: the FIFO and every counter stay
frame-based, the producer takes the new content from the next capture period, and
a one-channel reader (the HAL engine of a connection made before the flip)
compacts channel 0 — the pre-flip delivery exactly. The device latches its
published channel count only where a HAL connection is established (attach, each
user-client start), so the published format and every engine run of a connection
agree by construction; the flip is observed at the next Mic reconnect (restart
coreaudiod) and witnessed by `piano-audio-probe snapshot input` (`channels=2`,
`bytes_per_frame=4`) and the device's `piano-audio-input-channels` registry
property. One `inpt` level/mute still covers every channel (the controls map
channel 1 and 2; the delivery gain/mute multiplies both), mute stays exact zero
on both. The tap behind "Mic (noise reduced)" carries the interleaved pair
(DEC0, DEC1) when mic-dual1 is on — the plug-in's two-mic spatial suppressor
runs on it (below) — and the mono mix when it is off; the pre-mix window keeps
raw DEC0/DEC1, and VPIO consumers are unchanged.
Host: live_host's dual scenario (mid-run flip through the real worker, per-channel
decimator values on their own channels, no plan restart) and the direct
two-channel delivery/level/mute/chunking checks; `va_host` already pins the pair
itself (DEC0 mux per route, DEC1 <- DMIC2, 150 Hz HPF, gain register 124 = +40 dB,
DIV4). A tablet check records 10 s from both mics with the speakers muted and
compares the channels' levels (the study's `20261130-gap-audio-mic/ANALYSIS.md`).

### mic-array1: the endfire pair by default, two-mic noise suppression (2026-12-02)

The REA audit (`MIC-ARRAY-UBUNTU-ANDROID-REA.md`) found both references capturing the
2-mic endfire pair by default — Ubuntu's UCM (`DEC0 <- DMIC0 + DEC1 <- DMIC2`, 2ch 48 kHz)
and the stock ODM mixer (`handset-dmic-endfire`) — while this driver captured one DMIC
(route 4) delivered mono, and "Mic (noise reduced)" suppressed that one channel with
RNNoise alone. Three changes, no hardware-path delta:

- the boot defaults: `piano-audio-mic-route` absent now means 0 (the endfire pair;
  `piano-audio-mic-route=4` is the unchanged rollback spelling) and the mic-dual1
  stereo delivery is on from the shared state's init (`piano-audio-mic-dual=0` or the
  bare token is the rollback to the mono mix). The Mic publishes 2 channels at its next
  HAL reconnect, as mic-dual1 already did.
- the tap ABI (AudioTap.h version 2): the ring holds one or two interleaved samples per
  frame; the header names the layout (`channels`), the writer publishes it before each
  period's count, and a reader re-anchors when it changes (mic-dual1 flipped live).
  Mono taps read exactly as before.
- "Mic (noise reduced)" runs a two-mic spatial stage on the pair: per 10 ms block it
  finds the endfire alignment (the lag in +-32 frames maximizing the channels'
  correlation), takes the Wiener gain of the coherent hypothesis (aligned sum: speech
  on the array axis) against the residual one (aligned difference: diffuse noise), and
  applies it to RNNoise's output of the stronger channel — coherent speech passes at
  ~unity (fast release), diffuse noise takes up to 12 dB beyond RNNoise (slow attack,
  floored). A dead mic (smoothed energy far below the other's, hysteresis) falls back
  to single-channel RNNoise on the live one at unity; the mono tap bypasses the stage
  entirely, bit for bit today's path. The device stays 1-channel mono: no format,
  latency or allocation change (the stage is one bounded pass per block).

Host: micns_host's stereo suite (coherent speech preserved against the mono path,
diffuse noise suppressed strictly more, each mic silent alone, the layout flip
re-anchoring) and live_host's tap scenario against the stereo writer. Tablet: the
mic-dual1 gates (`channels=2` at the probe, the continuity gates) plus one
`mic_route_diag` window at route 0 showing DMIC0 populated.

### mic-quad1: the Android-parity 4-mic capture on the TX macro (`piano-audio-mic-quad=1`; host-tested, not yet on the tablet)

The stock Android record surface is not the VA macro's two decimators but the
LPASS **TX macro** (`0x06ae0000`) with up to four: the piano ODM's quad device
(`PAL_DEVICE_IN_HANDSET_MIC`, backend `CODEC_DMA-LPAIF_RXTX-TX-3`) captures
`TX DEC0..DEC3 <- DMIC0/2/4/6` at 48 kHz/16-bit through the RXTX TX0 codec DMA
(channel mask 0xf), and every stock DMIC line reaches both macros — the DT
documents the fan-out, and the DMIC clock control sits in the VA macro for both.
`piano-audio-mic-quad=1` (boot arg; `machdep.piano_audio_mic_quad` root sysctl at
run time; default 0 = the VA capture path byte for byte, the rollback) switches
the mic plan to that surface from the next Mic start:

- the hardware route (`AudioTxMacro.h/.c`, mirroring the VA path): while the held
  PRM votes and the 19.2 MHz TX core mclk stand, the VA macro clocks all four DMIC
  pairs (VA `DMIC01/23/45/67_CTL` at DIV4, the DMIC reset released — the VA
  decimators and their muxes are not touched) and the TX macro's first page is
  brought up: mclk bit, FS counter (clear, then enable), FS broadcast, muxes
  `DEC0..3 <- 0x10/0x30/0x50/0x70` (DMIC0/2/4/6, MSM-DMIC sources), each decimator
  powered up with the same 150 Hz high-pass gate sequence as the VA path, at
  Android's 0 dB (the UCM scale's 84 — the ADSP does the level management), then
  unmuted last. The TX macro's soundwire `SWR_DMICn_CTL` dividers stay untouched
  (they serve soundwire DMICs only), and the speaker path's secondary-TDM lanes
  (IV-sense) are a different interface: nothing shared.
- the AudioReach device graph (`ar_config_mic_device_intf`): the same mic device
  subgraph on `lpaif_type=1` (RXTX), `intf_index=1` (TX0), channel mask 0xf, with
  device and stream formats 48000/16/4 (`ar_mic_defaults_quad`). Capture periods
  widen to 3840 bytes (8 slots = 24 KiB, still below the mic-ns staging area at
  +96 KiB — pinned by `_Static_assert` in AudioSession.h for both widths).
- the kernel delivery: the Mic ring re-inits to four channels at the Mic start
  (the storage is always sized for it), `audio_live_capture` serves the 4-channel
  layout (narrower callers compact the ring's first channels), the tap ABI bumps
  to version 3 (ring up to four interleaved samples per frame, the seqlock layout
  generation unchanged) and the Mic device publishes `channels=4` at its next HAL
  reconnect ("Mic (noise reduced)" keeps processing the endfire pair — the quad's
  first two samples; the beamforming follow-up uses all four). mic-ns1's Endfire
  device-pp is a two-channel model: quad starts keep the direct passthrough
  (logged), and a quad/sysctl flip takes effect at the next Mic start.

Host: `txmacro_host` (the TX macro register model: values, order, the VA clock
part writing no VA decimator registers, teardown), `audioreach_host` (the
`1/1/0xf` codec-DMA triple and the 4-channel formats), `tap_host`/`micns_host`
(the 4-channel layout read/flip and the plug-in's pair selection, ASan-clean) and
`live_host` (the quad Mic run: 3840-byte READs, 4-channel ring delivery, and the
default-off byte-identity regression). Tablet (one RAM boot with the arg): the
console shows `mic-quad1: TX DEC0..3 <- DMIC0/2/4/6, RXTX TX0 mask 0xf`,
`piano-audio-probe snapshot input` reports `channels=4`, and `spk-prot1`/MIPLAY
behave unchanged while quad capture streams.

### Capture V2 completion layout

`READ_V2` (`0x0400100b`) sends a 32-byte payload to capture endpoint
`0x6024`: mapped address, handle, size and four zero metadata words. A 10 ms
48 kHz stereo S16 period is 1920 bytes; each slot is 64-byte aligned.
`READ_DONE_V2` (`0x05001005`) has a 56-byte payload. Its word at +20 is the
session timestamp's low word; V2 has no data-offset word. PCM starts at the
returned address. The parser requires the full response and retains timestamp,
flags, frame count and metadata diagnostics while accepting bounded short reads.

This follows the published AudioReach SPF `rd_sh_mem_ep_api.h` at
`Audioreach/audioreach-engine` commit `d416046c2acc858400adcc605b86954c63c34cae`.
The third-party Linux kernel pinned by `xiaomipad-8pro-mainline` at `a43f79c`
declares an extra offset in its response struct, but its capture callback uses
only address/status. Our former parser used that extra field and rejected
successful completions when it treated a timestamp as an out-of-range offset.
The host suite checks exact request bytes, full response fields, truncated
responses and short PCM delivery; hardware acoustic acceptance remains pending.


#### Capture FIFO startup and clock reconciliation

A real level-10 tablet run confirmed two-decimator PCM, mono delivery, exact input
mute zeros and clean capture release/restart. The startup-learned FIFO waterline
could nevertheless cause continuous single-frame drops and missing samples when
completion batching changed. Acoustic gain/mute/recovery acceptance subsequently
passed, but sparse missing samples remained. The fixed center had omitted the
pre-write average's batch bias: four 480-frame completions can raise the sampled
mean 720 frames above its trough. With a 240-frame deadband, a 960-frame center
could therefore permit a zero trough. The Mic now derives its 1920-frame center
from a 960-frame trough reserve, the 240-frame band and that 720-frame bias; it
waits for this center plus the first consumer batch before delivery. Startup waits
are counted separately; subsequent missing frames remain failures. Bounded reports
include primed state, smoothed fill and target. The internal mono FIFO grows from
4096 to 8192 frames to retain a full completion burst and phase/filter transients
above the new center. A return is discarded only when its actual samples plus a
possible repeat cannot fit; the old center-relative cutoff could discard fitting
PCM. The DSP queue, mapped ring and speaker controller retain their geometry.
Published input latency becomes
2640 frames (55 ms), including the 240-frame engine latency; the separate safety
offset remains 480 frames. Host models replay the recorded short-return counters
and bounded completion batching; the revised reserve still needs a 60-second
tablet capture to establish hardware continuity.

#### Speaker output epoch startup

The default 240-frame reader now requires accepted nonzero PCM from the current
StartIO epoch and a 2880-frame FIFO budget before releasing audible output. The
budget covers four 480-frame refill slots plus the existing 960-frame reserve;
silent completions alone do not establish PCM lead. Quiet refills can accumulate
this budget, and stale trimming retains the pending burst plus its reserve.
Only the consumer discards frames before the published epoch boundary. The first
four PCM periods are excluded from drift calibration; cancellation still uses
the fade, drain and mute sequence. Raw short-read counts retain their post-StopIO
Fading/Muting classification. Ledger events 6/7 record the primed boundary and
initial refill lead without changing the existing CSV layout.

Host checks replay the recorded wake-3 FIFO boundaries, cold/warm starts, rapid
restart, silent cancellation and ring wrap. This sparse replay proves the
software invariant for those boundaries, rather than reconstructing unrecorded
DSP timings. The full state-machine model also checks active U=0 and visible
tail U. Tablet acceptance is pending aud-prime1; the batch480 experiment retains
its previous trim policy and is not enabled by that image.

#### Daily amplifier gain policy (host verified; tablet A/B pending)

The daily gain default is 231, matching the pinned third-party UCM/kernel policy above. 2026-11-21: 243 (-4.5 dB, Android's FSM_Volume) is applied only while the stock speaker protection pair is the speaker's graph (section 12; `live_gain_cap`), and every passthrough start, including the one after a protection fallback, re-caps at 231. The core's hard limit is 243 (`FS19XX_GAIN_HARD_LIMIT`, a build error above it); preset writes stay capped at 231 by the filter.
This removes 14.625 dB of amplifier attenuation relative to the former 192 cap; acoustic improvement is inferred until measured.
The limit is not a proven long-term safety threshold. Level 7/8 tests retain gain 160, their tone limits and watchdog;
the PCM ceiling (at most -1 dBFS), DC blocker, fades, all-group mute/off and DSP/bus fault shutdown remain in force.

`machdep.piano_audio_gain` selects 192, 231 or 243 at runtime (root writes; other values return EINVAL); 243 plays only under protection, 231 otherwise.
It reports the requested policy. The audio worker applies one amplifier write per slice after PCM refill, then obtains
the normal sliced status snapshot. `aud-gain231-v1: active` reports all four VOLCTRL/gain/status readbacks on first
active playback and after a change, bounded to eight group snapshots per boot. No I2C runs on the sysctl thread.
At 231, family 0x29 VOLCTRL must read 0xe7c0; at 192 it must read 0xc0c0. Temperature is not part of this status snapshot.
Use one boot, the same fixed-level source and system volume 100 for both captures; report microphone dBFS and their
difference, clipping and microphone gain/AGC limits alongside driver underruns and amplifier faults.

### 12. Speaker protection (piano-audio-spk=1; first tablet run 2026-11-21: START of the V/I graph refused, round 2 below)

`package/PianoAudio/AudioSpkProt.{h,c}` defines the graphs, packets, plan and input file checks. `AudioLive.c` drives the speaker path.

**What runs.** At each start of the speaker path with protection asked for, one plan (`AudioSpkProt.h`), one command at a time:
the TDM bit clock; one map of the speaker periods and a 32 KiB parameter area (slice +0 .. +64 KiB); the stock V/I subgraph
0xb00000d5 (TDM source 0x45c2 on secondary TDM TX lane 0 with our RX interface configuration, 48 kHz / 32 bit / 4 ch, channel map
48..51 -> LOG -> SPLITTER -> FourSemi SP_TX 0x40ee) opened, configured, prepared and **started first**; then the stock speaker
subgraph 0xb0000002 without its foreign inputs (MFC 0x4032 -> SP_RX 0x4046 in its own container -> SPLITTER 0x418e -> LOG -> TDM
sink on lane 1), the control link SP_TX 0x40ee:0x80000000 <-> SP_RX 0x4046:0x80000000 in both opens; every ACDB parameter of both
subgraphs' default calibration; Re25 (0x10001fa7, 36 bytes: u16 0, u16 4, four {u32 0, u32 Re25 Q12}); our stream subgraph linked to
the MFC; prepare, start, the amplifiers. Both GRAPH_OPENs (512 and 776 bytes of payload) and the 6180-byte SP_RX configuration do
not fit a 512-byte packet: they go out of band from the parameter area, as the stock graph services send them. Stop: the exact
reverse (the amplifiers first, the V/I graph after the speaker's). Gain cap 231 and every safety rule of levels 8-10 unchanged; no
MIPLAY/Dolby, no gain raise.

While it runs, every 2 s: the battery voltage (0x10001fb5, 16 bytes {1, uV, 0, 0}: PAL's battery monitor in V mode; from PianoPower's
`AppleSmartBattery` "Voltage", not sent while unknown) and a live-data read (0x10001fab, 96 bytes out of band: per channel {Re Q12,
temperature, ?, f0 Q8, Q, ?}), logged one line per channel: `PianoSpeakerProtV1 live chN slot N r0 X.XXX ohm (P% of Re25) f0 F Hz
q Q t T ...`. Pass criteria (analysis): GRAPH_OPEN and START accepted, r0 within about +-10 % of Re25 and stable, zero command errors,
the C920 level within +-1 dB of passthrough at gain 231 (`machdep.piano_audio_spk` switches between the two on one boot).

**Fallback.** Missing or mismatched private files: `PianoSpeakerProtV1: OFF: <why>`, the passthrough graph from the start. Any
refused or unanswered protection command (a plan step, the battery voltage, the live data, a live-data answer under another header)
or a refused or late period on that graph: the pair is undone in order and the speaker comes back on the passthrough graph in the
same boot (`PianoSpeakerProtV1: FALLBACK to passthrough: ...`); a new `machdep.piano_audio_spk=1` clears it. An amplifier fault
stays what it was (the path off for the boot).

**The private files** (never committed; their pins are PRIVATE: size and SHA-256 taken at build time, never printed):

| File | Made by | Content |
|---|---|---|
| `PianoAudio/spk-prot.bin` | `tooling/audio/spk-prot-extract.py params ACDB OUT` from the owner's `odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb` | 'PSPK', version 1, count, 0; per parameter u32 instance, u32 parameter id, u32 size, data padded to 4 (27 parameters, 6438 bytes, 6780-byte file for this ACDB; the 6180-byte SP_RX configuration out of band, the rest in two packets of 360 and 480 bytes) |
| `PianoAudio/spk-re25.bin` | `tooling/audio/spk-prot-extract.py re25 fsalgo_rdc.bin OUT` from the owner's persist copy | 16 bytes: four u32 Re25 in Q12 (ohm x 4096), CH0..CH3 = TDM slots 0..3 |

`tooling/k27/build-native-piano-audio.sh` pins and stages both from local firmware inputs or `PIANO_AUDIO_SPK_PARAMS` and
`PIANO_AUDIO_SPK_RE25` (`PIANO_AUDIO_SPK=0` builds without them). A RAM image's addon and `build-esp.py` then carry them
(`EFI/UniXNU/firmware/PianoAudio/`). A kext with these pins accepts only this unit's files: never publish such an image. Without them
the kext has no pin and `piano-audio-spk=1` logs OFF. `python3 tooling/audio/spk-prot-extract.py --self-test` tests the tool.

**Round 1 on the tablet (spk-prot1, v13.1k RAM, 2026-11-21).** The DSP accepted the PRM bit clock, the map, the V/I GRAPH_OPEN
(out of band, with the vendor modules and the IMCL link), the V/I endpoint, its parameters and PREPARE; it refused GRAPH_START of
the V/I graph with status 0x1. The fallback undid everything and the speaker played on the passthrough graph at the same level.
Two candidate gates (analysis section 7): the order (Android opens the speaker graph, SP_RX being SP_TX's control peer, before it
starts V/I; round 1 started V/I before the speaker graph existed) and the clock owner (both TDM endpoints get the ACDB's
`PARAM_ID_HW_INTF_CLK_CFG` {default id, default rate, attribute 4 = invert couple-no, default root}, while the CPU also requested
the same bit clock with attribute 1).

**Round 2.** The default order is Android's: clock; map; open speaker graph, its endpoint, parameters and Re25; the stream; open
V/I, endpoint, parameters; prepare and start V/I; prepare speaker and stream; start speaker and stream; amplifiers. The request
(`piano-audio-spk`, `machdep.piano_audio_spk`) is a bit mask, odd = protection: +2 no CPU bit-clock request (the endpoints own it),
+4 the CPU request with attribute 4, +8 HW_INTF_CLK_CFG not sent (the CPU owns a non-inverted clock), +16 the round-1 order (the
control); +2 and +4 exclude each other. `PianoSpeakerProtV1: variant N: ...` names the variant at each start.

**Unverified on the hardware:** whether the DSP accepts a GRAPH_OPEN built outside the stock graph services with the vendor modules
and the cross-graph control link; out-of-band commands from our map (the address form is the one the WRITEs already use); whether TX
needs its own PRM clock (inferred no); the live-data scaling of t and Q; the channel order of Re25 (inferred TDM slot order).

#### 12.1 MIPLAY: the stock Dolby/MiSound post-processing (piano-audio-miplay; host-tested, not yet on the tablet)

Android's speaker sound for media comes from Dolby DAP
running in the ADSP inside the deep-buffer graph's device post-processing subgraph MIPLAY 0xb000019f; its tuning is the speaker
tuning of Xiaomi's Dolby XML, which the Dolby HAL turns into DAP parameters and writes into the ACDB before the graph opens (so it
reaches the DSP with the subgraph's calibration). PianoAudio has had no MIPLAY at all. With `piano-audio-miplay` (default 0: the
protection plan exactly as before) the protection plan (`AudioSpkProt.h`) opens it between our stream and the speaker graph's MFC:
our stream -> SYNC 0x4375:6 -> SAL -> LOG -> MFC 0x4351 -> Xiaomi 0x4bdf -> Dolby DAP 0x411f (2 in, 4 out) -> Xiaomi 0x41d9 -> MiSound
rotation 0x4bc4 -> MiSound 0x4461 -> LOG -> VOL -> MFC 0x4377 (4 ch) -> MFC 0x4032 (speaker graph), one container, the stock ACDB's
graph data. Order: MIPLAY opened (out of band, 888 bytes) after the speaker graph's Re25, then its calibration (in band, the two big
parameters out of band), then the driver's own configuration in one SET_CFG: the MFC 0x4351's output 48 kHz / 24 bit / FL FR (PAL's
values), its channel mixer (one 4 -> 2 table taking our four-channel stream's FL and RS, which carry L and R), the MiSound rotation
(`0x1000a151`, the rotation tag's rows: u32 0..3; Android's 1) and the DAP's pregain; then the stream, linked to SYNC's port 6; MIPLAY
prepared and started after the speaker graph and before the stream; everything undone in reverse. No clock, endpoint or amplifier
change: the endpoints' clock ownership of the protection plan (variant 3), the gain cap and every safety rule are unchanged; the one
DSP owner sends one command at a time as before.

The pregain (+4): fixed 0 dB, or the master volume's attenuation (20 log10 of the Q15 gain, in 1/16 dB; -2080 muted), sent at the
start and, when the volume changed, ahead of the protection monitor's battery voltage every 2 s.

**Logs.** `PianoMiplayV1: ready: ...` or `OFF: <why>` at the start of levels 8-10; one line per speaker start: `PianoMiplayV1: speaker
start N: MIPLAY ON (request R: perf P, pregain ..., rotation K): ...` or `... MIPLAY off (request 0)` / `off (request R asked for:
<why>)`; `PianoMiplayV1: up: ...` when the stream runs; `PianoMiplayV1: pregain X/16 dB ...` per update. **Fallback:** any error of
a start or a run with MIPLAY (a refused or unanswered plan step, a monitor command, a refused or late period) undoes all of it and the
speaker comes back on the protection plan without MIPLAY (`PianoMiplayV1: FALLBACK to the protection plan without MIPLAY: ...`), until
a new request; an error of that plan then falls back to passthrough as before.

**The private file** `PianoAudio/spk-dolby.bin` (never committed; PRIVATE pin): made by `tooling/audio/spk-dolby-extract.py build ACDB
DAX MAP OUT [--profile Music]` from the owner's `Mi_acdb_cal.acdb` and `odm/etc/dolby/dax-default.xml` with a private map (the Dolby
FourCC -> DAP parameter table and the XML element of each); 'PMIP', version 1, count, the DAP's pregain parameter id, then the
entries as in spk-prot.bin: every parameter of MIPLAY's default calibration (131, 5894 bytes for this ACDB; 7484-byte file) with the
DAP's replaced by the profile's speaker values (Music: 75 speaker and 13 global). `verify ... --profile Movie` rebuilds the profile the
Android reference log ran and compares it with what the HAL sent (values, committed lengths); `--self-test` tests the tool on synthetic
data. `tooling/k27/build-native-piano-audio.sh` pins and stages it with the protection files from `PIANO_AUDIO_SPK_DOLBY` or a
local firmware input. Host tests: `tests/spkprot_host.c` (the file, the open, the configuration, the plan, every failure
unwind, the monitor) and `tests/live_host.c` (testMiplay*: order and model rules, off by default, no file, no protection, every plan
step's fallback, the running fallbacks, the pregain, the switch, sleep).

**Unverified on the hardware:** that the DSP accepts MIPLAY's GRAPH_OPEN, calibration and START outside the stock graph services (no
licence step is inferred); the output matrix's DSP form ([15, 4, 48 coefficients], inferred from the low-latency ACDB's own); perf 2;
the pregain's meaning (an indication or a gain); the rotation value against the channel order; the added latency.

#### Shared KC with per-unit speaker pins

A provisioned ADT can supply `piano-spk-prot-pin`, `piano-spk-re25-pin` and `piano-spk-dolby-pin` in `/chosen`. Each property carries a little-endian 32-bit length and the 32-byte SHA-256 of the corresponding file on that unit's ESP. The existing loader checks both before the graph can use the file. A build without these pins uses the tablet's own file (12.2). Speaker protection needs both the tuning and the unit's own 16-byte Re25. MIPLAY also needs its tuning file. Existing local builds may still supply embedded pins.

#### 12.2 The tablet's own file: what a published build uses (`W-537`; host-tested, not yet on a tablet)

A published kext carries no pin and no private file. Up to v1.3.7 that meant the passthrough graph on every user's tablet: gain cap 231
(-9 dB) where Android uses 243 (-4.5 dB), no speaker protection, no MIPLAY. The values are on each tablet, so the installer takes them there.

**The installer** (`tooling/installer/speaker_tuning.py`, one of the `device_files()` of `tablet.py`) runs at an installation, a
reinstallation and an update; an update from v1.3.7 fetches the new installer environment first, so it is covered. It mounts `odm` and
`persist` read-only (`persist` is also set read-only as a block device, and its journal is not replayed), takes the speaker protection's
parameters from `etc/acdbdata/Mi/Mi_acdb_cal.acdb` and Re25 from `audio/fsalgo_rdc.bin`, checks both with the tools of section 12, and writes
one file to the EFI partition, read back after the write. If anything is missing or has another form, the installation goes on, a file from
an earlier installation stays, and the log has one line, `speaker-tuning taken=none step=... error=...`. No content is ever logged.

**`EFI/UniXNU/firmware/PianoAudio/spk-own.bin`** (`AudioSpkOwn.h`), 256 KiB at most, little-endian:

| Offset | Content |
|---|---|
| 0 | `PSPKOWN1` |
| 8 | u32 sizes: protection parameters, Re25 (16), MIPLAY (0 = none); u32 0 |
| 24 | 16 bytes that mark the tablet: the start of SHA-256 over `piano-speaker-1:` and the lower-case hardware serial |
| 40 | the files, one after the other, each as in section 12 |
| end | SHA-256 of everything before it |

**The driver** reads it only where no protection pin exists, and checks the digest, the sizes, the tablet's mark against `/chosen`
`piano-hw-serial` (not compared where the device tree has none) and then each file's own format. A pin in the device tree was not used for it:
it would show a digest of 16 guessable bytes to every program, and would bind the file to one version's device tree.

**The gain cap.** Nothing about the order changed. The amplifiers are powered last, after the DSP accepted the start of the protection
graphs; 243 applies only while that pair is the running graph. Without the file, with a refused one, and after any fallback, the cap is 231.
243 is the value Android itself writes; nothing goes above it. To read: `machdep.piano_audio_spk_state`, `machdep.piano_audio_gain`,
`machdep.piano_audio_spk_live`, and `calibration: ...` in the driver's log.

**No Dolby for users yet.** MIPLAY's file is built from the tablet's own Dolby XML with the private map of section 12.1, which is not in this
repository or in any published image. The installer adds MIPLAY only when it finds `tooling/audio/dolby-map.txt`; otherwise it logs
`no_dolby=table`, and the speaker plays on the protection graph alone.

Host tests: `tooling/installer/tests/test_android_files.py` and `test_tablet.py` (new installation, update, missing, damaged),
`package/PianoAudio/tests/lateaudio_host.sh` (format, damage, another tablet, the low cap without the file) and `spk_own_file_test.py` (the
installer's file read by the driver's own parsers). All use made-up data.

### 13. Duplex: the Mic's PRM votes while the speaker plays (duplex-hold1, 2026-11-21; host-tested, not yet on the tablet)

With the Mic started while the speaker plays, the speaker dips (C920, 20 ms windows, down to -26 dB) for as long as the Mic's graph
stays up, also with the direct Mic probe (no coreaudiod input); the host's DSP queue never runs empty. The leading hypothesis
was the Mic plan's three PRM requests (the LPASS macro vote,
the digital codec vote, the TX core mclk 19.2 MHz) are the only LPASS-wide resources a Mic start changes, and off they arrive while
the TDM bit clock already runs. The A/B switch `piano-audio-duplex-hold` / `machdep.piano_audio_duplex_hold` (0 off, the default;
1 the two votes; 3 the votes and the mclk) brings them up in their own plan ("duplex-hold") before the first path begins, so they
precede the speaker's TDM clock, and releases them (mclk, then the votes) only once both paths are down; the Mic's capture plan then
skips the held steps (`ar_mic_live_steps_held`), so a Mic start or stop while the speaker plays sends no PRM command. One owner per
vote: a Mic run that started before the request keeps its own votes and the speaker's start logs "not applied". A refused hold
falls back to the plain plans (no hold until a new request; for the boot if its undo failed). Every speaker start logs
`duplex-hold1: speaker start N: hold H (requested R, Mic S): ...`, every Mic start `duplex-hold1: Mic start N: hold H, speaker S: ...`.
The single DSP/bus owner, one command at a time over all plans, the reverse unwind and every speaker-safety rule are unchanged; the
hold is released before a sleep parks. Host tests: `tests/sequence_host.c` (testHeldPlans), `tests/live_host.c` (testDuplexHold,
testHoldSleep: B and C order, 1 and 3, a late request, a refused hold, the owner's stop, sleep cycles, level 9 inert; the DSP model
flags a second owner of a vote and counts PRM commands while the speaker stream runs: 6 off, 2 with 1, 0 with 3).

### 14. Silent protection probe and per-amp feedback (spk-probe1, 2026-11-24)

The probe brings up speaker protection and its V/I monitor in silence. Both sysctls require the exact
`piano-audio-spk-probe=1` boot argument at levels 9-10.

- `machdep.piano_audio_spk_probe` queues a request for the worker, which accepts it when the speaker path
  is down and protection is requested and ready. It starts the normal protection plan with the same clock ownership, Re25, and optional MIPLAY. The stream sends silent
  periods until the deadline and drains. The amplifiers stay powered down or power up muted at the protection cap with S+100.
  Playback takes over using the normal speaker prefill and unmute rules. If the amplifiers are down, the probe first unwinds and
  playback starts the path with the amplifiers. A protection failure ends the probe and leaves any passthrough start to normal
  playback demand. The log records the probe outcome and the number of live reads.
- `machdep.piano_audio_spk_live` shows the probe's state, the last read's `age-ms`, and each amplifier's data in TDM slot order.
  The fields are `r0-permille` (r0 relative to that amplifier's Re25), `f0` (Hz), `q`, `t-dC` (coil temperature in 0.1 C),
  and `ok` (700..1500 permille and f0 200..2000 Hz) or `check`. The plausibility result is for observation only.

**PASS on RAM `v131y12u-ram1` (2026-11-27).** With `piano-audio-spk-probe=1`, a write of `8` to
`machdep.piano_audio_spk_probe` produced one run with zero refusals and four live V/I monitor reads. The monitor
was active at +4 s and idle at +14 s, with the speaker back down. All four FourSemi amps (`amp0`–`amp3`) reported
`ok` at **25.0 °C**. Protection and MiPlay each recorded one start and zero fallbacks. No sound was audible.
This was an opt-in RAM probe. The installed `v13.1y12q` check was read-only.
[Per-amp readings and timeline](../results-2026-11-27.md#silent-speaker-protection-probe)

The `testSpkProbe` host test in `tests/live_host.c` covers the request range, default-off and protection-off refusal,
both amplifier modes, the deadline with a muted device offering PCM, playback takeover, a busy speaker path,
protection failures, and sleep cancellation.

### 15. App-level microphone probe: piano-mic-probe (2026-11-29; host-tested, not yet on the tablet)

Daily-use item 7 needs an app to record the microphone. The driver path and the HAL already capture. Over ssh, every recorder so
far received zeros: tccd attributes an ssh-launched process to `sshd-keygen-wrapper`, which has no microphone grant and cannot
answer a prompt. `piano-mic-probe` (`tooling/native/piano-mic-probe`, userland unit `piano-mic-probe`,
`/usr/local/libexec/piano-mic-probe`) uses the app-level path. It records through AVFoundation's `AVAudioRecorder` and taps
`AVAudioEngine`'s input node, which is the route QuickTime Player and Voice Memos take through coreaudiod and its TCC check. It
does not use the TCC database. It carries its own grant, the same way `piano-bt-probe` does: an ad hoc signature with
`com.apple.private.tcc.allow = [kTCCServiceMicrophone]` and `com.apple.private.security.no-container`.

**Why the grant holds (static analysis of the 27.3 tccd, inferred until a tablet run).** In tccd's request evaluation, an
accessing process whose `com.apple.private.tcc.allow` array names the service gets authorization 2, reason 11 (entitled). tccd
logs "Granting ... via entitlement 'com.apple.private.tcc.allow'" and returns. This happens before the subject and responsible
process are consulted, and before any prompt or background-session policy. Only Accessibility, PostEvent and ListenEvent have the
stricter paranoid policy; Microphone does not. The branch is the one that gives `piano-bt-probe` its Bluetooth authorization 3 over
ssh. The microphone differs only in the requester. coreaudiod checks the client's audit token with `TCCAccessCheckAuditToken`, so
the probe is the accessing process there too. AMFI kills the entitled file unless its CDHash is in the boot's trust cache. The
stager adds it like every userland Mach-O.

| Mode | What it does | Exit 0 |
|---|---|---|
| `--tcc` | AVFoundation's authorization (`av_authorization` 0-3) and `record_permission`. Preflight only: never requests, never prompts | authorized |
| `--devices` | HAL devices (channels, rate, transport, defaults), the default input and output (latency, safety offset, volume, mute), AVFoundation's audio capture devices | a default input and output |
| `--record SECS FILE.wav` | `AVAudioRecorder`, default input, 48 kHz mono 16-bit WAV, meters each second, then the file's levels and spectrum | not silent, full length |
| `--loopback SECS` | One `AVAudioEngine` (two with `--dual`, or after a failed start): a 1 kHz tone at −36 dBFS (`--tone-dbfs`) to the default output from 1.5 s, while the input is tapped. It reports the levels, the tone bin against the local floor, a tone-off control window, and the latency from the tap's and the render block's host times. `--save FILE.wav` keeps the capture | tone ≥ 20 dB above floor, RMS > −50 dBFS, control < 10 dB |
| `--analyze FILE.wav` | The same analysis offline (`--quiet`, `--window`, `--tone-start`, `--ramp-ms`) | as loopback |

Each stage prints one `piano-mic-probe STAGE: key=value` line. The exit status is 3 when the probe is not authorized, before any
device opens. It is 5 for digital silence (what a denied client receives) and 6 below the criteria. The −36 dBFS default is
`piano-mic-check`'s calibrated stimulus: −18 dBFS clipped the mic.
[Mic check](../tools/mic-check.md)

Host tests: `python3 tooling/native/piano-mic-probe/tests/test-mic-analysis.py` builds the probe without the entitlement. It runs
`--analyze` on synthetic WAVs: a tone passes, with latency within 1.5 ms. Noise, coloured noise, silence, a quiet tone, another
frequency and a tone in the control window each fail with their reason. Five WAV layouts read alike, and broken files exit 7. The
tests also check the `--save` writer and the argument errors, the `--tcc` and `--record` preflight on the Mac (exit 3, no device
opened), and the `AVAudioEngine` graph in both topologies. That graph check is built with `-DPIANO_MIC_PROBE_DRY`: it prepares the
units but never starts IO.

### 16. Long-run switches: mic-late1 and mic-gain1 (2026-11-30; host-tested, not yet on the tablet)

Both are default off and change nothing without their boot argument. Analysis and gates: the private H11 analysis of 2026-11-30.

- **mic-late1** (`piano-audio-mic-late-recovery=1`). The speaker's per-boot late-stop latch was relaxed by `83497f40`/`61f27b02`
  after it was shown to turn the speaker off for good after three late periods spread over hours. The Mic kept the same latch
  (`mic_late_stops`, `AUDIO_LIVE_LATE_STOPS`): three late capture periods in one boot, at any spacing, and the Mic (and the tap of
  "Mic (noise reduced)") stay silent until a reboot. With the switch, each on-time READ_DONE in a running capture adds to a credit
  (reset at every capture start and by any late completion); 6,000 periods (60 s) expire the counted stops. Host test:
  `testMicLateRecovery` (tests/live_host.c), with READs left unanswered by the DSP model (`drop_reads_from/until`): no switch, three
  stops at 1.5 s, 4 s and 70 s latch the Mic OFF; with it the first two expire at about 64 s and the Mic still runs at 73.5 s; with
  it, three stops inside 30 s still latch it OFF.
- **mic-gain1** (available when the Mic is enabled). The decimators' gain was a boot argument only. Recordings of the tablet's own
  playback at volume 50 (vpio3, mic-ns1/2/4/4b) clip at the default +40 dB in nearly every 10 ms block, which caps any echo
  canceller. `machdep.piano_audio_mic_gain` lets one boot compare gains: the value is taken at the next VA bring-up (`vaMic`) through
  `audio_va_gain_pick` (tests/va_host.c), logged as `mic-gain1: VA decimators at G (+D dB) gen N (request R, boot B)`.


### 17. mic-ns1 hardware Fluence Endfire

The default level 10 request is 1, with VA route 0, dual 1 and quad 0. The graph processes DMIC0 and DMIC2
upstream of both the Mic and its tap. Dual controls how samples reach consumers and does not inhibit Endfire.
Explicit quad capture uses a four-channel TX graph and stays direct. Only the virtual Mic runs CPU noise suppression.
The new audio PD loader and graph transitions have host coverage. Hardware qualification is pending.

- **The chain** (AudioMicNs.h/.c, mirrors of the speaker-protection pattern): the mic device LOG `0x6081:1` feeds the device-pp's
  input MFC `0x417a:2`; through it the mic path runs [MFC → HPF → GAIN → HPF → mux], the mux fans the two references (LOG x2)
  into the Endfire NS `0x4180` (ports 2 and 4), and the NS runs [HPF → WNR → AGC → LOG] into a SPLITTER `0x46fb`, whose port 1
  feeds our capture stream LOG `0x6020:2` — the direct `MIC_LOG -> CAP_LOG` link is replaced by this two-hop chain (the capture
  stream OPEN connects the existing splitter to its own LOG). The echo-reference MFC `0x417b`
  is left unconnected (record NS, no hardware EC — the macOS VPIO substitutes, as without the device-pp). Fourteen modules in one
  container `0xe0000048`, every id, port count and link verbatim from the stock ACDB's graph data (also its subgraph properties,
  including two unnamed ones, and its perf mode 1).
- **The tuning** is not in the kext: the private file `PianoAudio/mic-ns.bin` ('PMNS' format, the shape of `spk-prot.bin`) holds
  every parameter of the subgraph's default calibration from the owner's own ACDB, made by
  `tooling/audio/mic-ns-extract.py params ACDB OUT` (`check FILE`, `--self-test` against a synthetic device-pp ACDB; the real
  file: 54 parameters, 8564 bytes, the two Endfire models — `0x800106f` 2956 B and `0x8001071` 4096 B — among them). Two entries
  are never written: the input MFC's output media format (the ACDB's placeholder; the driver sends its own 48 kHz / 16 bit /
  2 ch FL FR after the file's parameters, `mic_ns_mfc_config`) and the persistent parameter `0x80011d8` (the DSP serves it from
  its PPTC store). The models ride out of band in the mapped parameter area (the MIPLAY way), the small tuning parameters go in
  band, packed into SET_CFGs (`spk_set_entries` reused); like `spk-prot.bin`, the file is pinned as PRIVATE at build time, staged
  by the image tools, never committed or printed.
- **The plan**: the capture plan's shape with the device-pp inserted — map the capture half (one MEM_MAP of
  `[+64 KiB, +128 KiB)`: the capture periods and the device-pp parameter area; never the speaker half `[+0, +64 KiB)`, which the
  speaker plans map themselves: the ADSP refuses a map overlapping a live one with status 0x1, which silenced every speaker start
  while the Mic ran until 2026-12-13; the sequence's single map handle stays the capture pump's), open mic device .. its
  configuration and logger .. open device-pp (out of band) .. its parameters .. the MFC's format .. open capture stream (direct)
  .. its configuration and logger .. prepare mic, prepare device-pp, prepare capture .. the VA macro's DMIC route .. start mic,
  start device-pp, start capture; undone in exact reverse (the device-pp stopped and closed between the stream and the device).
  The duplex-hold prefixes work unchanged (`ar_mic_ns_steps_held`).

#### Firmware and graph lifetime

PMNS provides calibration. The stock ADSP module database resolves `0x07001033` to
`fluence_ef_module_fvxiii.so.1`. During CAPI initialization, `eai_util_create` queries the runtime version.
The firmware resolves the eAI service and both LPAI libraries on demand, even for this non-neural graph.
These runtime lookups are absent from the module's ELF dependency list. Stage the
[matching audio pack and calibration](../../tooling/audio/README.md#private-endfire-calibration) together.
When both are pinned, the first hardware request starts a separate audio PD listener on the shared ADSP
FastRPC channel once the sensor listener has initialized. The listener serves only the verified audio pack.
A missing or damaged pinned pack keeps capture direct. A build without that pin can still try a DSP that
supplies the module independently.

PianoPower checks, clears and unmaps a dedicated 4 MiB aligned heap in PianoAudio's reservation before
requesting the LPASS and ADSP_HEAP VM assignment. PianoSensors keeps the separate 3 MiB RPC arena mapped.
Only a successful assignment permits the one static attach. No retry or HLOS reuse of the heap follows a lost
reply. The Linux reference reserves 12 MiB. The smaller heap, VM permissions, module loading, graph support,
gain and acoustic quality still need hardware evidence.

`machdep.piano_audio_mic_ns` is a preference. The worker drains READs and stops, closes and unmaps the old plan
before opening a different graph. A change during setup waits for the outstanding command, then unwinds the
completed prefix. A late listener upgrades a direct run. A refused DSP plan retries direct only after clean
teardown. An uncertain mapping or undo failure disables capture. Rewriting 1 retries a refused graph.
Mode 0 and runtime mode 2 share the direct plan. Only the tap backend changes between them.

`machdep.piano_audio_mic_ns_active` tracks a running Endfire capture. `machdep.piano_audio_mic_ns_state`
reports calibration readiness, listener status (−2 external, −1 failed, 0 pending, 1 listening), PD stage, error,
file counters and the last failed graph step or READ guard. The `rpc` field shows the latest reverse call.
`rpc-errors` counts nonzero replies and `last-rpc-error` survives subsequent successful calls. Match the
sequence number to the PianoSensors `audio-pd` log to see the method, return code, file probe, read range
or memory request. An optional lookup can fail even during a successful load. A negative PD stage identifies the failed
FastRPC phase. Stage −3 includes heap assignment, −4 static attachment. The last graph error persists through
a successful direct retry. The capture-run number counts graph attempts, so an initial setup refusal can yield
capture run 2 and tap run 1. Verify all three START replies and steady READs, then check the
[PianoMicNS backend](../../package/PianoMicNS/README.md) in a separate virtual-input recording.

### 18. A short noise now and then while sound plays (W-546, 2027-01-01; host-tested, not yet on the tablet)

A v1.3.7 user heard one. The report could not say why: its state list had nothing about playback, its log filter left out PianoAudio's
lines, and the driver did not count an empty DSP queue or a late HAL write on the WRITE_DONE path (`underruns` there only means
that the device gave no period).

**Found and fixed on the host**

- **A long stall tore the sound later.** With the DSP's four periods (40 ms) played out, its clock is late for good, and the clock
  correction takes back 250 us per 160 ms. After a stall of about 180 ms or more (130 ms with a HAL buffer of 2048 frames) the
  reader was a lap behind in the 160 ms ring and, creeping back, met the HAL's writes: torn periods for 9 to 32 s (buffers of 256 to
  2048 frames), starting within 2 s or, after 240 and 430 ms, 40 and 57 s later. `piano_output_catch_up` (AudioPeriod.h) now passes
  over the periods nobody will hear once the lag exceeds the queue by one period. At most four silent periods remain in the 250 ms
  after such a stall.
- **A stall while a start primes did the same.** Answers that came together made the owner ask the device for one period per free slot,
  so it read up to three periods ahead of the HAL: torn sound for up to 11 s. `fill_period` now asks for one period per period the DSP
  took after the anchor.
- **Loud music was clipped before the volume.** The DC blocker raises a limited master's flat tops (2 to 4 dB here) and cut them at 16
  bits, at every volume and uncounted: an error of -18 to -35 dB on made-up loud mixes. The chain now cuts once, at the ceiling, after the
  volume. At full volume the ceiling still cut them; section 19 replaced that cut.

Whether one of these is what the user heard is not known: nothing in the report shows a stall.

**`machdep.piano_audio_play`** (since boot; Monitor's report carries it with `piano_audio_owner_stats` and `piano_audio_amps`, before
and after a recording). A number that grows while the noise is heard names the side:

| Grows | Side |
| --- | --- |
| `dsp-empty`, `one-left`, `refill-gap-max-ms` | our refill was late. `rx_to_service_max_us` and `pass_max_us` in the owner's stats tell a late wake from a long pass |
| `hal-late` | the HAL or its app wrote after the frames were due (HAL buffers over about 2600 frames may count without a fault) |
| `dsp-clock-gaps` without `dsp-empty` | the DSP's output stopped by itself: its clock, its memory |
| `stops`, `starts`; the amplifiers' retries and losses | an amplifier or a DSP answer took the speaker down |
| `ceiling-cut` | the level: samples cut at -1 dBFS. The limiter leaves none (section 19): growth is a fault in it |
| `limited-ms` | no fault: the milliseconds in which loud peaks were turned down at full volume; `limited-most` is the most, in 1/1000 |
| nothing, with clicks in the recording | after the DSP (the amplifiers' own protection), or before the HAL (the app, its rate conversion) |
| `periods` does not grow | the sound did not go to the speakers (Bluetooth, AirPlay, a display) |

**Tablet check, 10 minutes.** Two levels, each 150 s idle and 150 s under load. 1060 Hz at -12 dBFS; system volume at 50 %. On the
host: `python3 tooling/audio/tone-clicks.py make tone.wav`; copy it and `PianoGpuBench.app` (`tooling/native/piano-gpubench/build.sh`)
to the tablet. A phone's recorder lies 20 cm from a speaker (lossless if it can, no noise reduction), one recording per level. In the
tablet's desktop session:

```sh
see() { echo "== $1 $(date +%T)"; sysctl machdep.piano_audio_play machdep.piano_audio_owner_stats machdep.piano_audio_amps; }
for level in 0.2 0.8; do
  printf 'start a recording, then Return: '; read -r go
  see "$level idle"; afplay -v $level tone.wav & sound=$!
  sleep 150; see "$level load"
  load=; for i in 1 2 3 4; do dd if=/dev/zero of=/dev/null bs=64m 2>/dev/null & load="$load $!"; done
  PianoGpuBench.app/Contents/MacOS/PianoGpuBench --bench3d 140 --fps 120 --out bench.txt & load="$load $!"
  wait $sound; see "$level end"; kill $(echo $load) 2>/dev/null   # echo: zsh does not split $load
  echo 'stop the recording'
done
```

Then for each on the host: `afconvert -f WAVE -d LEI16 phone.m4a rec.wav && python3 tooling/audio/tone-clicks.py find --skip 5 rec.wav`
(`--skip`: the seconds at both ends without the tone). Pass: no click and no gap, and only `periods`, `with-sound` and `starts` grew.
A click with a number that grew names its cause by the table; a click with none points past the DSP or at the app. Repeat on
v1.3.7 (recording only, it has no such counters) if this build is clean. Then play one loud song at 30 % and at 100 %: `ceiling-cut` stays still at both, `limited-ms` at 30 %.

### 19. Loud music at full volume: a peak limiter instead of a cut (W-599, public pull request #66, 2027-01-02; host-tested, not yet on the tablet)

**The cause**, found by the author of #66 on a tablet: at full volume `ceiling-cut` grew by about 300 samples in 5 s with `peak` at the
ceiling, at a slightly lower volume by none. A loud master has flat tops at full scale. The DC blocker, a high-pass, tilts them, so their edges leave it
1.7 to 4.1 dB above full scale (made-up masters, 44.1 and 48 kHz). At full volume full scale is the ceiling, and the edges were cut off.
These speakers resonate at 573 to 658 Hz (measured, [November 27](../results-2026-11-27.md)): they play hardly any of the bass that causes
it, but all of the harmonics the cut makes.

**Five ways, measured on the host** with the driver's integer arithmetic, against the same sound without a ceiling. Error: what no gain over
40 ms explains. "At the speaker": both through a model of it (high-pass, 615 Hz, Q 2.8). Masters: pop, electronic (45 Hz bass) and rock, 8 dB
into a limiter, 48 kHz; at 44.1 kHz the error at the speaker differs by 1 dB or less. Travel: the membrane's, rms, against today's.

| Way | Error at the speaker, pop / electronic / rock | Error above 4 kHz | Level | Travel | 1 kHz tone at -0.1 dBFS |
| --- | --- | --- | --- | --- | --- |
| a. cut at the ceiling (until now) | -28.7 / -10.6 / -22.3 dB | -27 / -14 / -21 dB | -0.1 to -0.2 dB | 0 | clean |
| b. soft knee from 75 % (#66) | -25.5 / -9.9 / -17.9 dB | -23 / -12 / -16 dB | -0.4 to -0.6 dB | -0.2 to -0.3 dB | 5 % distortion |
| c. soft knee from -1 dB | -27.8 / -10.6 / -20.7 dB | -26 / -13 / -19 dB | -0.2 to -0.3 dB | -0.1 dB | 1.9 % distortion |
| **d. limiter, 2 ms ahead (chosen)** | **-37.2 / -28.4 / -33.5 dB** | **-36 / -30 / -33 dB** | -1.3 to -2.3 dB | -0.9 to -2.2 dB | 0.002 % |
| e. DC blocker at 5 Hz, cut | -40.0 / -18.4 / -25.0 dB | -35 / -21 / -23 dB | 0 to -0.1 dB | **+0.3 to +2.2 dB** | clean |

- A knee bends the overshoot and everything else above it, each time. It is smoother than a corner, but there is more of it.
- A lower corner makes the overshoot smaller (1.0 to 2.5 dB) and not rarer, and sends the speakers more of the bass they cannot play. Nothing
  says why the corner is 38 Hz (0.995 is the usual textbook value), but without the protection of section 12 it is the only thing that holds
  deep bass back, and HyperOS goes the other way: its Dolby tuning has a high-pass on and turns the deep bass down. So it stays. The same
  blocker after the gain changes nothing: both are linear.
- HyperOS also uses limiters (read from its calibration): Dolby's peak limiter and 20-band regulator, one in the device's mixer, and the
  speaker model of SP_RX. With protection running ours comes before SP_RX, which goes on holding its own limits.

**What it does** (`AudioSafety.c`, `limit_block`): the sound waits two blocks of 1 ms. Each block's peak gives the gain it can have; the gain
moves in a straight line to what the next block needs, so it is down before the peak comes and no sample passes the ceiling. It stays for
25 ms (a period at 40 Hz) after the last peak within 0.1 dB and comes back with 64 ms. One gain for all four speakers. Sound below the
ceiling passes bit for bit. The ceiling (-1 dBFS), its clamp and the gain caps did not change.

**What it costs.** Very loud masters are 1.3 to 2.4 dB quieter at full volume, milder ones (3 dB into their limiter) 0.1 to 0.4 dB. 2 ms more
delay, not added to the published latency (an estimate to some milliseconds). 6 to 7 us instead of 4 us per 10 ms period on the build Mac.

**Open: whether the cut is all that #66 heard.** 300 samples in 5 s are few. Of the milder masters here, the rock one loses 100 to 180, and its
cut is already 47 to 51 dB below the sound at the speaker; the limiter measures no better there (-40 to -45 dB). The electronic one loses about
1,800 and is at -25 dB, with the limiter at -38. One volume step below full is only 0.1 dB (88 %: 0.5 dB; 50 %: 9 dB). The amplifier or the
speaker at full level may also be heard, and no measurement of theirs exists. The check below tells them apart.

**Tablet check.** Bass of 50, 150, 250 and 350 Hz, nothing above: what the microphone hears above 1 kHz was made on the way. On the host:

```sh
python3 - bass.wav <<'PY'
import math, struct, sys, wave
w = wave.open(sys.argv[1], 'wb'); w.setparams((2, 2, 48000, 0, 'NONE', ''))
v = [sum(math.sin(2 * math.pi * 50 * k * i / 48000) / k for k in (1, 3, 5, 7)) for i in range(960)]
m = max(map(abs, v)); w.writeframes(b''.join(struct.pack('<hh', *[round(32767 * x / m)] * 2) for x in v) * 500)
PY
```

First `sudo sysctl -w machdep.piano_audio_mic_gain=84` (0 dB, from the next start of the Mic; 0 puts the default back): at the default +40 dB
playback clips the Mic, and that makes harmonics too. Record the raw **Mic** (48 kHz, not the noise-reduced one) while `afplay bass.wav` plays
(10 s) at volume 100 and at 50, on the release before and on this build, tablet and gain the same; a recording that peaks above -3 dBFS does not
count. Read `sysctl machdep.piano_audio_play` before and after. Then
`ffmpeg -ss 3 -t 5 -i rec.wav -af highpass=f=1000,highpass=f=1000,volumedetect -f null -` for each.

- Counters at 100: `ceiling-cut` grows by about 150,000 in 5 s on the release before, by 0 now; `limited-ms` grows now; `peak` at most 29204.
  At 50 both stand still in both builds.
- Microphone: above 1 kHz the cut makes -46 dBFS in the model, the limiter -97. The speaker's own distortion covers part of that: pass is at
  least 10 dB less than the release before at 100 (the 10 dB are a choice, not a measurement). 50 shows what the microphone's own noise
  leaves. If it is not less, the speaker or the amplifier makes the noise, and the ceiling was not it.
- By ear: the song of #66 at 100, no crackle, and no audible pumping of the level.

### 20. A charger does not stop sound that runs (W-667, GitHub #72, 2027-01-03; host-tested, not yet on the tablet)

**The report (v1.3.11).** A charger goes in while music plays. PianoPower raises quiet for 648 ms, the guard falls back to waiting,
the speaker stream is undone and comes back as start 9; the player hangs. Later the sound is distorted, and the protection reads slot 3
at 14.273 ohm, 192.9 % of its Re25. Once `coreaudiod` was killed, the path went down and start 10 was good.

**The change.** W-629 (v1.3.12) took the quiet away for a cable change. A wake and a restart of the charger firmware still stopped a
stream. Nothing in the audio channel needs that: the charger firmware (`msm/adsp/charger_pd`) and the audio firmware (`avs/audio`) are
two domains of the DSP. In Linux only `pmic_glink.c` follows the first, and `apr.c` the second; nothing under `sound/` knows of a charger.
So `adg_observe` no longer goes back to waiting once it has started. Quiet still holds the first start of a boot, and the first start
after the DSP restarted, because a lost session begins with a new guard. PianoSensors is as before.

**What is known of the distorted return.**

- No step was left out. In the host model the start after a quiet stop and the cold start send the same commands with the same parameters,
  and the same amplifier registers in the same order, byte for byte (9731 bytes; only the packet tokens differ).
- The two lines missing from the log do not show a skipped step: `audio-amp-transition` is printed 16 times a boot and the `aud-gain231-v1`
  snapshot 8 times. Start 10, which sounded right, lacks the first one too. `amplifiers on: slots 0xf` is printed only after all four
  amplifiers took their whole start.
- 14.273 ohm was not heat. The DSP works its temperature out from the resistance (1073440 / 4096 = 262 degrees C, copper's coefficient),
  two seconds after the start, and the loudest sample of that whole boot was 153 of 32767.
- f0 and Q of all four slots are the same numbers as on our tablet 1, so they are the model's start values, not measurements.
- Not known: whether the reading was wrong (next to no signal to measure) or a contact was loose, and whether it has to do with what was
  heard. One thing did differ from every other stop: the V/I graph ran on for 0.6 s with the amplifiers off, because no command may go
  out during quiet. That no longer happens.

If a slot reads far from 100 % again, on a stream that no charger stopped, compare it at volume 50 and after a cold start: a reading that
stays is the tablet's own hardware.
