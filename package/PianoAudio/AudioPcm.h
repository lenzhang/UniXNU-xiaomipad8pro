/* SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent */
/* IOAudio2 at 48 kHz. Built-in playback is pulled on the DSP owner.
 * Capture, diagnostic silence and the separate DP transport use the device
 * thread. The output epoch identifies which StartIO owns a callback. */
#ifndef PIANO_AUDIO_PCM_H
#define PIANO_AUDIO_PCM_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct PianoOutputSink {
    void *context;
    void (*ready)(void *context, uint32_t epoch, uint64_t anchor_host_time);
    void (*stopped)(void *context, uint32_t epoch);
    uint32_t (*pull)(void *context, uint32_t epoch, int16_t *stereo, uint32_t frames, uint64_t host_time);
} PianoOutputSink;

typedef struct PianoPcmTransport {
    const char *name;
    void *context;
    uint32_t output_latency;     /* frames past the transport (the DSP's queue, the TDM), added to the published output latency */
    uint32_t input_latency;
    void (*running)(void *context, int output, int input);
    /* Takes up to frames stereo frames; returns how many it took. */
    uint32_t (*play)(void *context, const int16_t *stereo, uint32_t frames);
    /* Gives up to frames frames of `channels` interleaved S16 — the published input stream's channel count (1 the mono mix,
     * 2 the DEC0/DEC1 pair, mic-dual1) — returns how many frames it gave (the engine fills the rest with silence). */
    uint32_t (*capture)(void *context, int16_t *out, uint32_t frames, uint32_t channels);
    /* The kernel's master volume (0..100 percent, -1: unchanged) and mute (0, 1; -1: unchanged); may be null (no such control). */
    void (*control)(void *context, int volume_percent, int mute);
    /* Independent digital input level/mute, applied after FIFO read and before
     * delivery to the mapped HAL ring. Does not change VA gain or clocks. */
    void (*input_control)(void *context, int level_percent, int mute);
    /* Null detaches and drains the last callback. Returns the request epoch. */
    const uint32_t *(*bind_output)(void *context, const PianoOutputSink *sink);
} PianoPcmTransport;

/* PianoAudioDevice.cpp, built-in playback since boot (machdep.piano_audio_play). The HAL wrote after its frames were due; the DSP's
 * clock lost more than 2 ms within a wrap; whole periods passed over after a long stall. */
typedef struct {
    uint32_t hal_late_periods, hal_late_frames, clock_gaps, catch_ups, passed_frames;
    int64_t lag_max_ticks;
} PianoOutputCounts;
extern PianoOutputCounts piano_audio_dev_output;

typedef struct {
    uint64_t played, captured;
    uint32_t output_starts, input_starts;
    int output, input;
} PianoPcmNullStats;
const PianoPcmTransport *piano_pcm_null(void);
void piano_pcm_null_stats(PianoPcmNullStats *out);
/* AudioDsp.cpp: the DSP transport (levels 8-10); null until piano_audio_live_prepare() made its shared state. */
const PianoPcmTransport *piano_pcm_dsp(void);
/* AudioDsp.cpp: the Mic device's published input channel count for the mode now set (1 mono, 2 mic-dual1, 4 mic-quad1; 1
 * before the live worker exists). PianoAudioDevice.cpp latches it into the device at each HAL (re)connect. */
int piano_audio_input_channels(void);

/* PianoAudioDevice.cpp: links its classes under IOAudio2Family's (IOAudio2Device, IOAudio2DeviceUserClient) and publishes the
 * "Speaker" and "Mic" devices on the transport. The devices published (bit 0 Speaker, bit 1 Mic), or -1 (the family's classes not
 * found, or neither device published). Once. */
int piano_audio_devices_attach(const PianoPcmTransport *transport, uint32_t initial_volume);
/* How far it got: 0 not tried, 1 transport set, 2 family loaded, 3 classes linked, 4 published; negative: failed there. */
int piano_audio_devices_stage(void);
/* PianoAudioDevice.cpp, vol-floor1: re-issues the Speaker device's current {volume, mute} on the transport's control (the live
 * floor's sysctl calls it after the curve rebuilt). No device or no control: a no-op. */
void piano_audio_device_reapply_volume(void);

#ifdef __cplusplus
}
#endif
#endif
