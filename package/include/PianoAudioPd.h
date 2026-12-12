/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PianoAudio owns the pinned audio file pack for the boot. PianoSensors owns the
 * ADSP FastRPC channel. Neither kext waits for the other's start method. */
#pragma once
#include <stdint.h>

#define PIANO_FLUENCE_SO "fluence_ef_module_fvxiii.so.1"
#define PIANO_FLUENCE_PATH "/vendor/dsp/adsp/" PIANO_FLUENCE_SO

enum { PIANO_AUDIO_RPC_LINE = 368 };
typedef void (*PianoAudioRpcReport)(const char *line, int failed);

typedef struct {
    const uint8_t *data;
    uint32_t bytes;
    int32_t stage, error;  /* FastRPC stage and failure code, atomic */
    uint32_t opens, reads;
    uint64_t served;       /* bytes supplied to the DSP loader */
    int listening;  /* atomic, 1 once the audio PD listener is running */
    PianoAudioRpcReport report;  /* synchronous, on the audio listener thread */
} PianoAudioPd;

typedef void (*PianoAudioPdStart)(PianoAudioPd *);

#ifdef __cplusplus
extern "C" {
#endif
void piano_audio_pd_register(PianoAudioPdStart start);
#ifdef __cplusplus
}
#endif
