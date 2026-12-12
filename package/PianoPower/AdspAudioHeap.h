// SPDX-License-Identifier: BSD-2-Clause-Patent
// Linux sm8750.dtsi adsp fastrpc and qcom_scm_assign_mem. The static audio
// PD owns the heap until platform reset. No HLOS mapping after handoff.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "../include/PianoDspMemory.h"

#define ADSP_AUDIO_ASSIGN_FID 0x42000c16u
#define ADSP_AUDIO_ASSIGN_ARGS 0x1117u  /* 7 args: RO, VAL, RO, VAL, RO, VAL, VAL */

typedef struct {
    uint32_t source;
    uint8_t pad_source[60];
    uint64_t base, bytes;
    uint8_t pad_map[48];
    struct {
        uint32_t vmid, permissions;
        uint64_t context;
        uint32_t context_size, reserved;
    } dest[2];
    uint8_t pad_dest[16];
    uint64_t indirect[7];
} AdspAudioAssignment;

static inline void adsp_audio_assignment(AdspAudioAssignment *a, uint64_t pa, uint64_t regs[4])
{
    enum { Hlos = 3, Lpass = 0x16, AdspHeap = 0x25, ReadWriteExecute = 7 };
    *a = (AdspAudioAssignment){
        .source = Hlos,
        .base = PIANO_AUDIO_PD_HEAP,
        .bytes = PIANO_AUDIO_PD_HEAP_BYTES,
        .dest = {{.vmid = Lpass, .permissions = ReadWriteExecute},
                 {.vmid = AdspHeap, .permissions = ReadWriteExecute}},
        .indirect = {sizeof a->source, pa + offsetof(AdspAudioAssignment, dest), sizeof a->dest, 0},
    };
    regs[0] = pa + offsetof(AdspAudioAssignment, base);
    regs[1] = sizeof a->base + sizeof a->bytes;
    regs[2] = pa + offsetof(AdspAudioAssignment, source);
    regs[3] = pa + offsetof(AdspAudioAssignment, indirect);
}
