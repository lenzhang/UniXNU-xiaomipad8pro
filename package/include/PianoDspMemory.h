/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The bypassed ADSP streams take 32-bit physical addresses, with the context bank in bits 32 and up.
 * Their buffers use the camera@9b300000 and camera-2@9bb00000 reservations, 8 MiB each. Both are
 * no-map inside PIL_Reserved and remain outside XNU's managed memory. PianoCamera allocates its
 * buffers from XNU. See docs/drivers/sensors.md section 5.
 * This leaves cdsp@9d200000 (25 MiB) whole for the CDSP PAS loader at remoteproc@32300000.
 * PIANO_DSP_MEMORY_CDSP_CARVEOUT=1 restores the old split for rollback with the CDSP off.
 * One owner: this header. A driver uses only its own slice and changes the split only here. */
#ifndef PIANO_DSP_MEMORY_H
#define PIANO_DSP_MEMORY_H

#ifndef PIANO_DSP_MEMORY_CDSP_CARVEOUT
#define PIANO_DSP_MEMORY_CDSP_CARVEOUT 0
#endif

#if PIANO_DSP_MEMORY_CDSP_CARVEOUT
#define PIANO_DSP_MEMORY_BASE 0x9d200000ull     /* the CDSP carveout */
#define PIANO_DSP_MEMORY_BYTES 0x1900000ull     /* 25 MiB */

#define PIANO_DSP_MEMORY_SENSORS 0x9d200000ull  /* PianoSensors: the FastRPC arena (SSR_ARENA_BYTES), the piano-sensors-rpc-pa default */
#define PIANO_DSP_MEMORY_SENSORS_BYTES 0x800000ull
#define PIANO_DSP_MEMORY_AUDIO 0x9da00000ull    /* PianoAudio: its DMA buffers (audio.md §10.4): from level 6 the first 128 KiB (AudioSession.h) */
#define PIANO_DSP_MEMORY_AUDIO_BYTES 0x1000000ull
#define PIANO_DSP_MEMORY_SPARE 0x9ea00000ull    /* unassigned */
#define PIANO_DSP_MEMORY_SPARE_BYTES 0x100000ull
#else
#define PIANO_DSP_MEMORY_BASE 0x9b300000ull     /* camera@9b300000 + camera-2@9bb00000, the two camera carveouts */
#define PIANO_DSP_MEMORY_BYTES 0x1000000ull     /* 16 MiB */

#define PIANO_DSP_MEMORY_SENSORS 0x9b300000ull  /* PianoSensors: the FastRPC arena (SSR_ARENA_BYTES), the piano-sensors-rpc-pa default */
#define PIANO_DSP_MEMORY_SENSORS_BYTES 0x800000ull
#define PIANO_DSP_MEMORY_AUDIO 0x9bb00000ull    /* PianoAudio: its DMA buffers (audio.md §10.4): from level 6 the first 128 KiB (AudioSession.h) */
#define PIANO_DSP_MEMORY_AUDIO_BYTES 0x800000ull
#define PIANO_DSP_MEMORY_SPARE 0x0ull           /* no spare: the two carveouts are fully split */
#define PIANO_DSP_MEMORY_SPARE_BYTES 0x0ull
#endif

#endif
