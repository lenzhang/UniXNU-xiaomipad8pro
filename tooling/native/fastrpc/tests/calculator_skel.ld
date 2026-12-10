/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The QuRT rtld can require its first segment to be PT_LOAD or PT_NULL at offset zero.
 * Keep headers and executable code in the first load and the dynamic table in a separate RW page. */
PHDRS
{
    text PT_LOAD FILEHDR PHDRS FLAGS(5);
    data PT_LOAD FLAGS(6);
    dynamic PT_DYNAMIC FLAGS(6);
    stack PT_GNU_STACK FLAGS(6);
}

SECTIONS
{
    . = SIZEOF_HEADERS;
    .dynsym : { *(.dynsym) } :text
    .hash : { *(.hash) } :text
    .dynstr : { *(.dynstr) } :text
    .text : { *(.text .text.*) } :text
    .rodata : { *(.rodata .rodata.*) } :text

    . = ALIGN(0x1000);
    .dynamic : { *(.dynamic) } :data :dynamic
}
