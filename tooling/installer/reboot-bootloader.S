/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 yzddmr6
 * Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
 * boot/installer/reboot-bootloader.S. */
/* Linux arm64 reboot(RESTART2, "bootloader"); no libc or init-system dependency. */
.global _start
.text
_start:
    movz x0, #0xdead
    movk x0, #0xfee1, lsl #16
    movz x1, #0x1969
    movk x1, #0x2812, lsl #16
    movz x2, #0xc3d4
    movk x2, #0xa1b2, lsl #16
    adr x3, reason
    mov x8, #142
    svc #0
    mov x0, #1
    mov x8, #93
    svc #0
reason:
    .asciz "bootloader"
