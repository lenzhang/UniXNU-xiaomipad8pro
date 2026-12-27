// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PIANO_BOARD_MEMORY_H
#define PIANO_BOARD_MEMORY_H
#include "PianoMemoryFdt.h"

// Half-open ranges. docs/hyp-evidence/memory-map-running-dt.txt (low no-map rows,
// including disabled mpss), docs/extra-ram.md and the FD descriptor edges in
// DarwinBoot 0006. Never infer a high grant or a high hole from a capacity.
static const struct em_range piano_reserved[] = {
    {0x80000000, 0x81960000}, // Gunyah, CPUCP, firmware
    {0x81a00000, 0x81a40000}, // XBL DT log
    {0x81c00000, 0x81cf4800}, // AOP, command DB, UEFI, display dump
    {0x81d00000, 0x82460000}, // SMEM, CPUCP scandump, ADSP MHI, PMIC dump
    {0x824a0000, 0x84800000}, // PVM, global sync, TZ, QDSS
    {0x84a00000, 0x89d80000}, // DSM
    {0x8ba00000, 0x9b000000}, // MPSS
    {0x9b000000, 0x9b300000}, // modem DTB, IPA, lost registers, SPSS, SPU
    {0x9b300000, 0x9c300000}, // PianoDspMemory.h sensor and audio slices
    {0x9c300000, 0x9d200000}, // video, CVP / console
    {0x9d200000, 0x9ee00000}, // CDSP, DTBs, lost registers, SoCCP, ADSP DTB
    {0xa3400000, 0xa7000000}, // PIL end, ramoops and Display_Demura
    {0xa7600000, 0xa7602000}, // CPU_Vectors and Info_Blk
    {0xa7605000, 0xa760d000}, // Log_Buffer
    {0xb8000000, 0xb8200000}, // XBL ramdump
    {0xb8200000, 0xbd980000}, // PianoAdsp.cpp kAdspBase + kAdspSize, even with a short live reg
    {0xd4e23000, 0xd5100000}, // hwfence-shbuf
    {0xd7f00000, 0xe3720000}, // Piano_Log, TZ, firmware
    {0xf3800000, 0x100000000ULL}, // trust UI, OEM VM, CDSP EVA, scanout, LLCC
};

#define PIANO_RAMOOPS_BASE 0xa3500000ULL
#define PIANO_RAMOOPS_END  0xa3900000ULL

#endif
