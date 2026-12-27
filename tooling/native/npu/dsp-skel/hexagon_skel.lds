/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Copyright (c) 2026 mccding and the Snapdragon8Elite-Hackintosh contributors
 * Taken from Snapdragon8Elite-Hackintosh 7e83fa09, tooling/cdsp-npu/hexagon_skel.lds; what differs is in UPSTREAM.
 *
 * One read-execute, one read-write and the dynamic segment: what the DSP's loader takes. */
PHDRS {
  text PT_LOAD FILEHDR PHDRS FLAGS(5);
  data PT_LOAD FLAGS(6);
  dynamic PT_DYNAMIC FLAGS(6);
}
SECTIONS {
  . = SIZEOF_HEADERS;
  .dynsym : { *(.dynsym) } :text
  .dynstr : { *(.dynstr) } :text
  .hash : { *(.hash) } :text
  .rela.dyn : { *(.rela.dyn) } :text
  .rela.plt : { *(.rela.plt) } :text
  .plt : { *(.plt) } :text
  .text : { *(.text .text.*) } :text
  .rodata : { *(.rodata .rodata.*) } :text

  . = ALIGN(0x1000);
  .dynamic : { *(.dynamic) } :data :dynamic
  .data : { *(.data .data.*) } :data
  .got : { *(.got) } :data
  .got.plt : { *(.got.plt) } :data
  .bss : { *(.bss .bss.* COMMON) } :data

  /DISCARD/ : { *(.note.gnu.build-id) *(.eh_frame*) *(.gnu.hash) }
}
