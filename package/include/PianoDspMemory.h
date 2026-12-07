/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The bypassed audio DSP stream takes 32-bit physical addresses, with the context bank in bits 32 and up.
 * The buffers use the fixed low DRAM reservation described in docs/drivers/sensors.md section 5.
 *   - cdsp@9d200000, 25 MiB, no-map, in the live DT's reserved-memory (docs/hyp-evidence/memory-map-running-dt.txt);
 *   - its only user is the compute DSP's loader, remoteproc@32300000 (qcom,sm8750-cdsp-pas), which is status = "disabled" on piano:
 *     Ubuntu never started the CDSP and the native drivers use only the slices defined below.
 *   - DarwinBoot excludes the no-map reservation when it adopts low DRAM. The neighbouring cvp@9cb00000 is the native console mailbox.
 * Whether the DSP's accesses through the bypassed stream reach it is shown by the first attach (sensors.md §8, S2).
 * One owner: this header. A driver uses only its own slice and changes the split only here. */
#ifndef PIANO_DSP_MEMORY_H
#define PIANO_DSP_MEMORY_H

#define PIANO_DSP_MEMORY_BASE 0x9d200000ull      /* the CDSP carveout */
#define PIANO_DSP_MEMORY_BYTES 0x1900000ull      /* 25 MiB */

#define PIANO_DSP_MEMORY_SENSORS 0x9d200000ull   /* PianoSensors: the FastRPC arena (SSR_ARENA_BYTES), the piano-sensors-rpc-pa default */
#define PIANO_DSP_MEMORY_SENSORS_BYTES 0x800000ull
#define PIANO_DSP_MEMORY_AUDIO 0x9da00000ull     /* PianoAudio: its DMA buffers (audio.md §10.4): from level 6 the first 128 KiB (AudioSession.h) */
#define PIANO_DSP_MEMORY_AUDIO_BYTES 0x1000000ull
#define PIANO_DSP_MEMORY_SPARE 0x9ea00000ull     /* unassigned */
#define PIANO_DSP_MEMORY_SPARE_BYTES 0x100000ull

#endif
