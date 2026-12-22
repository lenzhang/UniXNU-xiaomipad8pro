# PianoMicNS

**Mic (noise reduced)** is a mono, 48 kHz Core Audio input. It shares capture with PianoAudio’s default **Mic** device. Both receive the same ADSP processing when Fluence is active. Only the virtual device runs CPU noise suppression.

## Live comparison

**The default is the VA pair with Endfire requested.** If quad was explicitly enabled, return to two channels first. With all mic clients stopped, run `sudo sysctl -w machdep.piano_audio_mic_quad=0` and allow the previous graph to close (500 ms capture idle window). Leave the mic route at 0 and dual at 1 for DMIC0/DMIC2. Channel count changes apply at the next capture start and the plain Mic publishes its new width on HAL reconnect.

Select **Mic (noise reduced)** and keep recording. Write one mode at a time, then check the applied state after capture settles. Substitute `0` or `2` for `1` to compare CPU or raw in the same recording.

```sh
sudo sysctl -w machdep.piano_audio_mic_ns=1
sysctl machdep.piano_audio_mic_ns_active machdep.piano_audio_mic_ns_state
```

| Requested mode | Mic | Mic (noise reduced) | Active |
| --- | --- | --- | --- |
| `1` (default), Endfire running | ADSP Fluence | `adsp-fluence` | 1 |
| `1`, unavailable or refused | Direct | `cpu-rnnoise` | 0 |
| `0` | Direct | `cpu-rnnoise` | 0 |
| `2`, raw comparison | Direct | `raw` | 0 |

Use `piano-audio-mic-ns=0` at boot or write 0 at runtime for direct Mic and CPU fallback on the virtual input.
The runtime control accepts 1 even with missing or invalid calibration. Quad stays direct. Writing 1 again retries
a refused graph with the same boot files. The [driver diagnostics](../../docs/drivers/audio.md#17-mic-ns1-hardware-fluence-endfire)
distinguish a pending loader, an unavailable executable and a DSP refusal.

The read-only active bit tracks the running graph. It clears on teardown, fault and sleep. A graph change drains outstanding reads, closes the old graph and opens the new one without closing the HAL client. Allow for startup silence during the driver’s 100 ms settling interval and FIFO priming (50 ms plus the read). CPU and raw modes share a direct graph and only re-prime the virtual input.

## Processing and telemetry

The level 10 `piano-mic-tap` is enabled by default. The driver host maps it read-only at first StartIO and releases it at last StopIO. Recording apps use the HAL and its microphone grant. The v3 tap publishes processing flags and the capture generation in one atomic `run` word. The plug-in follows this word without polling sysctls. Legacy unflagged runs use RNNoise.

- Fluence and raw runs copy channel zero of the tap to the FIFO. Both skip RNNoise and the spatial stage. Sample delivery, drift correction, gain and mute still use CPU.
- CPU runs process 480-frame blocks with RNNoise (`third_party/rnnoise`, BSD-3-Clause). For the DMIC0/DMIC2 pair, the first two quad channels or a stereo tap, a correlation search over ±32 frames estimates alignment. A spatial Wiener gain attenuates diffuse noise by up to 12 dB beyond RNNoise. A dead channel falls back to the live mic. The mono mix uses RNNoise alone.
- StartIO prepares fallback state. A change of run discards queued samples and invalidates cached HAL reads. Returning to CPU resets RNNoise without allocating in the read callback. Allocation failure leaves the input usable in passthrough.
- The `com.unixnu.piano.micns` log reports the backend on switches, at the first periodic report, about every 30 seconds and at stop. Expect `backend=adsp-fluence` with `rnnoise-calls=0` on hardware. Calls and RNNoise CPU time reset on backend changes. `passed` and `switches` accumulate across the session. The CPU percentage covers RNNoise only.

## Build and installation

Run `bash package/PianoMicNS/tests/run-micns-host.sh` for the ASan and UBSan core, stress, HAL I/O and signed loader tests. Run `bash tooling/k27/build-piano-micns.sh` for the signed thin arm64e bundle at `out/piano-micns/PianoMicNS.driver`. The loader test checks arm64e and rejects an arm64 control.

Ship the bundle at `/Library/Audio/Plug-Ins/HAL/PianoMicNS.driver` with its CDHash from `out/piano-micns/build.json` in the trust cache. Pair it with the matching PianoAudio, PianoPower and PianoSensors kexts and [private Endfire files](../../tooling/audio/README.md#private-endfire-calibration). An older plug-in would still run CPU suppression on Fluence audio.

Earlier offline RNNoise results on a tablet recording (`micns_host --wav`) showed pink noise 31.6 dB lower and speech −1.1 dB with envelope correlation 0.86. Fluence requires separate acoustic verification. See `UPSTREAM` and `NOTICE` for provenance.
