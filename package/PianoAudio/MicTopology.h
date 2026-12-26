/* SPDX-License-Identifier: GPL-2.0-or-later */
/* PianoAudio. The PMNS model describes the VA DMIC0/2 pair (AudioMicNs.h).
 * DEC1 is always DMIC2. Mono delivery is downstream of the DSP. */
#pragma once
#include "AudioVa.h"

static inline int audio_mic_endfire_pair(unsigned width, int route)
{
    return width == 2 && audio_mic_dec0(route) == 0;
}

static inline const char *audio_mic_path_name(int quad, int route)
{
    if (quad) return "tx-dmic0246";
    return audio_mic_endfire_pair(2, route) ? "va-dmic02" : "va-direct";
}

/* The graph can widen to TX quad before a dual HAL connection reconnects.
 * Keep DMIC0 and DMIC2 interleaved. The ring reader zeroes any short tail. */
static inline void audio_mic_narrow(int16_t *dst, unsigned channels, const int16_t *src, unsigned width, unsigned frames)
{
    for (unsigned i = 0; i < frames; ++i)
        for (unsigned ch = 0; ch < channels; ++ch)
            dst[i * channels + ch] = src[i * width + ch];
}
