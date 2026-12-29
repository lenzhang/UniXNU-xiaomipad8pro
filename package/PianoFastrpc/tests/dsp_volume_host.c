/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, Leo Zhang. All rights reserved. */
/* Host tests (ASan+UBSan) for DspVolume.{h,c}: read-only ext4 (inline extent depth 0, external extent tree depth 1,
 * classic direct/single-indirect blocks, unwritten/sparse holes, 64-bit group descriptors, fast & block symlinks,
 * loop/corruption bounds) and uncompressed EROFS (32 B compact & 64 B extended inodes, flat-plain & flat-inline tail
 * packing with xattr padding, directory traversal, symlinks, corruption bounds). */
/* Build: clang -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../PianoPower dsp_volume_host.c ../DspVolume.c ../../PianoPower/FatVolume.c -o /tmp/dsp_volume_host && /tmp/dsp_volume_host */
#include "../DspVolume.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint8_t *data;
    size_t size;
    int fail_reads;
} MemDisk;

static MemDisk disk_make(size_t bytes) {
    MemDisk d;
    d.data = (uint8_t *)calloc(1, bytes);
    assert(d.data != NULL);
    d.size = bytes;
    d.fail_reads = 0;
    return d;
}

static void disk_free(MemDisk *d) {
    free(d->data);
    d->data = NULL;
    d->size = 0;
}

static int disk_read_cb(void *ctx, uint64_t offset, void *to, size_t len) {
    const MemDisk *d = (const MemDisk *)ctx;
    if (d->fail_reads || offset > d->size || len > d->size - offset) return -1;
    memcpy(to, d->data + offset, len);
    return 0;
}

static void put16(MemDisk *d, size_t off, uint16_t v) {
    d->data[off + 0] = (uint8_t)v;
    d->data[off + 1] = (uint8_t)(v >> 8);
}

static void put32(MemDisk *d, size_t off, uint32_t v) {
    d->data[off + 0] = (uint8_t)v;
    d->data[off + 1] = (uint8_t)(v >> 8);
    d->data[off + 2] = (uint8_t)(v >> 16);
    d->data[off + 3] = (uint8_t)(v >> 24);
}

static void put64(MemDisk *d, size_t off, uint64_t v) {
    put32(d, off, (uint32_t)v);
    put32(d, off + 4, (uint32_t)(v >> 32));
}

static void fill_pattern(uint8_t *dst, size_t len, uint8_t seed) {
    for (size_t i = 0; i < len; ++i) dst[i] = (uint8_t)((i * 131u + seed) & 0xffu);
}

static void put_ext4_dirent(uint8_t *block, size_t off, uint32_t ino, uint16_t rec_len, uint8_t ftype, const char *name) {
    const size_t nlen = strlen(name);
    assert(8u + nlen <= rec_len);
    block[off + 0] = (uint8_t)ino;
    block[off + 1] = (uint8_t)(ino >> 8);
    block[off + 2] = (uint8_t)(ino >> 16);
    block[off + 3] = (uint8_t)(ino >> 24);
    block[off + 4] = (uint8_t)rec_len;
    block[off + 5] = (uint8_t)(rec_len >> 8);
    block[off + 6] = (uint8_t)nlen;
    block[off + 7] = ftype;
    memcpy(block + off + 8u, name, nlen);
}

static void put_extent_hdr(MemDisk *d, size_t off, uint16_t entries, uint16_t max_entries, uint16_t depth) {
    put16(d, off + 0, 0xF30Au);
    put16(d, off + 2, entries);
    put16(d, off + 4, max_entries);
    put16(d, off + 6, depth);
}

static void put_extent_leaf(MemDisk *d, size_t off, uint32_t lblk, uint16_t len, uint64_t pblk) {
    put32(d, off + 0, lblk);
    put16(d, off + 4, len);
    put16(d, off + 6, (uint16_t)(pblk >> 32));
    put32(d, off + 8, (uint32_t)pblk);
}

static void put_extent_idx(MemDisk *d, size_t off, uint32_t lblk, uint64_t leaf_blk) {
    put32(d, off + 0, lblk);
    put32(d, off + 4, (uint32_t)leaf_blk);
    put16(d, off + 8, (uint16_t)(leaf_blk >> 32));
}

static void test_ext4_volume(void) {
    enum { kBlk = 4096, kTotalBlocks = 64 };
    MemDisk disk = disk_make((size_t)kBlk * kTotalBlocks);

    const size_t sb = 1024;
    put32(&disk, sb + 0x00, 32);
    put32(&disk, sb + 0x04, kTotalBlocks);
    put32(&disk, sb + 0x14, 0);
    put32(&disk, sb + 0x18, 2);
    put32(&disk, sb + 0x20, kTotalBlocks);
    put32(&disk, sb + 0x28, 32);
    put16(&disk, sb + 0x38, 0xEF53u);
    put32(&disk, sb + 0x4C, 1);
    put16(&disk, sb + 0x58, 256);
    put32(&disk, sb + 0x60, 0x0042u | 0x0080u);
    put16(&disk, sb + 0xFE, 64);

    /* Group 0 descriptor at block 1: inode table at block 2 */
    put32(&disk, kBlk + 0x08, 2);

    /* Inode 2: root directory at block 4 */
    {
        const size_t io = 2u * kBlk + (2u - 1u) * 256u;
        put16(&disk, io + 0x00, 0x41EDu);
        put32(&disk, io + 0x04, kBlk);
        put32(&disk, io + 0x20, 0x00080000u);
        put_extent_hdr(&disk, io + 0x28, 1, 4, 0);
        put_extent_leaf(&disk, io + 0x28 + 12, 0, 1, 4);
        uint8_t *b = disk.data + 4 * kBlk;
        put_ext4_dirent(b, 0, 2, 12, 2, ".");
        put_ext4_dirent(b, 12, 2, 12, 2, "..");
        put_ext4_dirent(b, 24, 3, 16, 2, "cdsp");
        put_ext4_dirent(b, 40, 9, kBlk - 40 - 12, 7, "cdsp_alias");
        b[kBlk - 12 + 4] = 12;
        b[kBlk - 12 + 7] = 0xDEu;
    }

    /* Inode 3: /cdsp directory at block 5 */
    {
        const size_t io = 2u * kBlk + (3u - 1u) * 256u;
        put16(&disk, io + 0x00, 0x41EDu);
        put32(&disk, io + 0x04, kBlk);
        put32(&disk, io + 0x20, 0x00080000u);
        put_extent_hdr(&disk, io + 0x28, 1, 4, 0);
        put_extent_leaf(&disk, io + 0x28 + 12, 0, 1, 5);
        uint8_t *b = disk.data + 5 * kBlk;
        put_ext4_dirent(b, 0, 3, 12, 2, ".");
        put_ext4_dirent(b, 12, 2, 12, 2, "..");
        put_ext4_dirent(b, 24, 4, 36, 1, "fastrpc_shell_unsigned_3");
        put_ext4_dirent(b, 60, 5, 24, 7, "libc++.so.1");
        put_ext4_dirent(b, 84, 6, 24, 1, "libc++.so.1.0");
        put_ext4_dirent(b, 108, 7, 24, 1, "libc++abi.so.1");
        put_ext4_dirent(b, 132, 8, kBlk - 132, 7, "loop_a");
    }

    /* Inode 4: depth-1 extent tree with sparse hole (lblk 2) + unwritten extent (lblk 3) */
    const size_t shell_size = 4u * kBlk + 2116u;
    uint8_t *expected_shell = (uint8_t *)calloc(1, shell_size);
    assert(expected_shell != NULL);
    fill_pattern(expected_shell, 2u * kBlk, 0x11u);
    fill_pattern(expected_shell + 4u * kBlk, 2116u, 0x22u);
    memcpy(disk.data + 10 * kBlk, expected_shell, 2u * kBlk);
    memset(disk.data + 12 * kBlk, 0xAA, kBlk);
    memcpy(disk.data + 13 * kBlk, expected_shell + 4u * kBlk, 2116u);
    {
        const size_t io = 2u * kBlk + (4u - 1u) * 256u;
        put16(&disk, io + 0x00, 0x81A4u);
        put32(&disk, io + 0x04, (uint32_t)shell_size);
        put32(&disk, io + 0x20, 0x00080000u);
        put_extent_hdr(&disk, io + 0x28, 1, 4, 1);
        put_extent_idx(&disk, io + 0x28 + 12, 0, 6);

        const size_t eb = 6u * kBlk;
        put_extent_hdr(&disk, eb, 3, 340, 0);
        put_extent_leaf(&disk, eb + 12, 0, 2, 10);
        put_extent_leaf(&disk, eb + 24, 3, (uint16_t)(32768u + 1u), 12);
        put_extent_leaf(&disk, eb + 36, 4, 1, 13);
    }

    /* Inode 5: fast symlink "libc++.so.1" -> "libc++.so.1.0" */
    {
        const char *target = "libc++.so.1.0";
        const size_t io = 2u * kBlk + (5u - 1u) * 256u;
        put16(&disk, io + 0x00, 0xA1FFu);
        put32(&disk, io + 0x04, (uint32_t)strlen(target));
        memcpy(disk.data + io + 0x28, target, strlen(target));
    }

    /* Inode 6: classic 12 direct + 1 single-indirect block file */
    const size_t libcxx_size = 12u * kBlk + 777u;
    uint8_t *libcxx_data = (uint8_t *)malloc(libcxx_size);
    assert(libcxx_data != NULL);
    fill_pattern(libcxx_data, libcxx_size, 0x33u);
    memcpy(disk.data + 20 * kBlk, libcxx_data, 12u * kBlk);
    put32(&disk, 32u * kBlk, 33);
    memcpy(disk.data + 33 * kBlk, libcxx_data + 12u * kBlk, 777u);
    {
        const size_t io = 2u * kBlk + (6u - 1u) * 256u;
        put16(&disk, io + 0x00, 0x81A4u);
        put32(&disk, io + 0x04, (uint32_t)libcxx_size);
        for (uint32_t i = 0; i < 12u; ++i) put32(&disk, io + 0x28 + i * 4u, 20u + i);
        put32(&disk, io + 0x28 + 12u * 4u, 32u);
    }

    /* Inode 7: depth-0 extent file */
    uint8_t abi_data[3000];
    fill_pattern(abi_data, sizeof abi_data, 0x44u);
    memcpy(disk.data + 40 * kBlk, abi_data, sizeof abi_data);
    {
        const size_t io = 2u * kBlk + (7u - 1u) * 256u;
        put16(&disk, io + 0x00, 0x81A4u);
        put32(&disk, io + 0x04, (uint32_t)sizeof abi_data);
        put32(&disk, io + 0x20, 0x00080000u);
        put_extent_hdr(&disk, io + 0x28, 1, 4, 0);
        put_extent_leaf(&disk, io + 0x28 + 12, 0, 1, 40);
    }

    /* Inode 8: extent-backed symlink loop */
    {
        const char *target = "/cdsp/loop_a";
        memcpy(disk.data + 41 * kBlk, target, strlen(target));
        const size_t io = 2u * kBlk + (8u - 1u) * 256u;
        put16(&disk, io + 0x00, 0xA1FFu);
        put32(&disk, io + 0x04, (uint32_t)strlen(target));
        put32(&disk, io + 0x1C, 8);
        put32(&disk, io + 0x20, 0x00080000u);
        put_extent_hdr(&disk, io + 0x28, 1, 4, 0);
        put_extent_leaf(&disk, io + 0x28 + 12, 0, 1, 41);
    }

    /* Inode 9: fast directory symlink "cdsp_alias" -> "cdsp" */
    {
        const char *target = "cdsp";
        const size_t io = 2u * kBlk + (9u - 1u) * 256u;
        put16(&disk, io + 0x00, 0xA1FFu);
        put32(&disk, io + 0x04, (uint32_t)strlen(target));
        memcpy(disk.data + io + 0x28, target, strlen(target));
    }

    DspVolume *vol = (DspVolume *)calloc(1, sizeof *vol);
    assert(vol != NULL);
    assert(dsp_volume_mount(vol, disk.size, disk_read_cb, &disk) == DspVolOk);
    assert(vol->kind == DspFsExt4 && strcmp(dsp_volume_kind_name(vol->kind), "ext4") == 0);

    DspVolumeFile f;
    assert(dsp_volume_open(vol, "cdsp/fastrpc_shell_unsigned_3", &f) == DspVolOk);
    assert(f.size == shell_size);
    uint8_t *got = (uint8_t *)malloc(libcxx_size);
    assert(got != NULL);
    memset(got, 0xEE, shell_size);
    for (size_t pos = 0; pos < shell_size;) {
        const size_t chunk = (shell_size - pos) < 1777u ? (shell_size - pos) : 1777u;
        assert(dsp_volume_read(vol, &f, pos, got + pos, chunk) == DspVolOk);
        pos += chunk;
    }
    assert(memcmp(got, expected_shell, shell_size) == 0);
    assert(dsp_volume_read(vol, &f, f.size, got, 1) == DspVolRange);

    assert(dsp_volume_open(vol, "cdsp/libc++.so.1", &f) == DspVolOk);
    assert(f.size == libcxx_size);
    assert(dsp_volume_read(vol, &f, 0, got, libcxx_size) == DspVolOk);
    assert(memcmp(got, libcxx_data, libcxx_size) == 0);

    assert(dsp_volume_open(vol, "cdsp_alias/libc++abi.so.1", &f) == DspVolOk);
    assert(f.size == sizeof abi_data);
    assert(dsp_volume_read(vol, &f, 0, got, sizeof abi_data) == DspVolOk);
    assert(memcmp(got, abi_data, sizeof abi_data) == 0);

    assert(dsp_volume_open(vol, "cdsp/missing.so", &f) == DspVolNotFound);
    assert(dsp_volume_open(vol, "cdsp", &f) == DspVolIsDirectory);
    assert(dsp_volume_open(vol, "cdsp/libc++abi.so.1/sub", &f) == DspVolNotDirectory);
    assert(dsp_volume_open(vol, "cdsp/loop_a", &f) == DspVolDamaged);

    free(got);
    free(libcxx_data);
    free(expected_shell);
    free(vol);
    disk_free(&disk);
}

static void put_erofs_dirent(uint8_t *buf, size_t idx, uint64_t nid, uint16_t nameoff, uint8_t ftype) {
    const size_t o = idx * 12u;
    for (unsigned b = 0; b < 8u; ++b) buf[o + b] = (uint8_t)(nid >> (b * 8u));
    buf[o + 8] = (uint8_t)nameoff;
    buf[o + 9] = (uint8_t)(nameoff >> 8);
    buf[o + 10] = ftype;
    buf[o + 11] = 0;
}

static void test_erofs_volume(void) {
    enum { kBlk = 4096, kTotalBlocks = 16 };
    MemDisk disk = disk_make((size_t)kBlk * kTotalBlocks);

    const size_t sb = 1024;
    put32(&disk, sb + 0x00, 0xE0F5E1E2u);
    disk.data[sb + 0x0C] = 12;
    put16(&disk, sb + 0x0E, 0);
    put32(&disk, sb + 0x24, kTotalBlocks);
    put32(&disk, sb + 0x28, 1);

    /* nid 0: compact FLAT_INLINE root directory */
    {
        const size_t io = kBlk + 0u * 32u;
        uint8_t dir_bytes[48];
        memset(dir_bytes, 0, sizeof dir_bytes);
        put_erofs_dirent(dir_bytes, 0, 0, 36, 2);
        put_erofs_dirent(dir_bytes, 1, 0, 37, 2);
        put_erofs_dirent(dir_bytes, 2, 4, 39, 2);
        dir_bytes[36] = '.';
        dir_bytes[37] = '.';
        dir_bytes[38] = '.';
        memcpy(dir_bytes + 39, "cdsp", 4);

        put16(&disk, io + 0x00, (uint16_t)(2u << 1));
        put16(&disk, io + 0x04, 0x41EDu);
        put32(&disk, io + 0x08, 43);
        memcpy(disk.data + io + 32, dir_bytes, 43);
    }

    /* nid 4: extended FLAT_PLAIN /cdsp directory at block 3 */
    {
        const size_t io = kBlk + 4u * 32u;
        put16(&disk, io + 0x00, 1u);
        put16(&disk, io + 0x04, 0x41EDu);
        put64(&disk, io + 0x08, 96);
        put32(&disk, io + 0x10, 3);

        uint8_t *b = disk.data + 3 * kBlk;
        put_erofs_dirent(b, 0, 4, 48, 2);
        put_erofs_dirent(b, 1, 0, 49, 2);
        put_erofs_dirent(b, 2, 8, 51, 1);
        put_erofs_dirent(b, 3, 20, 75, 7);
        b[48] = '.';
        b[49] = '.';
        b[50] = '.';
        memcpy(b + 51, "fastrpc_shell_unsigned_3", 24);
        memcpy(b + 75, "libc++.so.1", 11);
    }

    /* nid 8: extended FLAT_INLINE file with xattr_icount=1 (12 B xattr) + 1 full block (4) + 137 B inline tail */
    uint8_t expected[kBlk + 137];
    fill_pattern(expected, kBlk, 0x55u);
    fill_pattern(expected + kBlk, 137u, 0x66u);
    memcpy(disk.data + 4 * kBlk, expected, kBlk);
    {
        const size_t io = kBlk + 8u * 32u;
        put16(&disk, io + 0x00, (uint16_t)(1u | (2u << 1)));
        put16(&disk, io + 0x02, 1);
        put16(&disk, io + 0x04, 0x81A4u);
        put64(&disk, io + 0x08, sizeof expected);
        put32(&disk, io + 0x10, 4);
        memcpy(disk.data + io + 64 + 12, expected + kBlk, 137u);
    }

    /* nid 20: compact FLAT_INLINE absolute symlink */
    {
        const char *target = "/cdsp/fastrpc_shell_unsigned_3";
        const size_t io = kBlk + 20u * 32u;
        put16(&disk, io + 0x00, (uint16_t)(2u << 1));
        put16(&disk, io + 0x04, 0xA1FFu);
        put32(&disk, io + 0x08, (uint32_t)strlen(target));
        memcpy(disk.data + io + 32, target, strlen(target));
    }

    DspVolume *vol = (DspVolume *)calloc(1, sizeof *vol);
    assert(vol != NULL);
    assert(dsp_volume_mount(vol, disk.size, disk_read_cb, &disk) == DspVolOk);
    assert(vol->kind == DspFsErofs && strcmp(dsp_volume_kind_name(vol->kind), "erofs") == 0);

    DspVolumeFile f;
    assert(dsp_volume_open(vol, "cdsp/fastrpc_shell_unsigned_3", &f) == DspVolOk);
    assert(f.size == sizeof expected);

    uint8_t got[sizeof expected];
    memset(got, 0, sizeof got);
    for (size_t pos = 0; pos < sizeof expected;) {
        const size_t chunk = (sizeof expected - pos) < 333u ? (sizeof expected - pos) : 333u;
        assert(dsp_volume_read(vol, &f, pos, got + pos, chunk) == DspVolOk);
        pos += chunk;
    }
    assert(memcmp(got, expected, sizeof expected) == 0);

    DspVolumeFile f2;
    assert(dsp_volume_open(vol, "cdsp/libc++.so.1", &f2) == DspVolOk);
    assert(f2.size == sizeof expected);
    assert(dsp_volume_read(vol, &f2, 4000, got, 200) == DspVolOk);
    assert(memcmp(got, expected + 4000, 200) == 0);

    /* Reject compressed EROFS layout cleanly */
    put16(&disk, kBlk + 8u * 32u, (uint16_t)(1u | (1u << 1)));
    assert(dsp_volume_open(vol, "cdsp/fastrpc_shell_unsigned_3", &f) == DspVolNotSupported);

    free(vol);
    disk_free(&disk);
}

static void test_corrupt_and_fallback_rejection(void) {
    MemDisk empty = disk_make(8192);
    DspVolume *vol = (DspVolume *)calloc(1, sizeof *vol);
    assert(vol != NULL);
    assert(dsp_volume_mount(vol, empty.size, disk_read_cb, &empty) == DspVolNotSupported);

    put16(&empty, 1024 + 0x38, 0xEF53u);
    put32(&empty, 1024 + 0x00, 16);
    put32(&empty, 1024 + 0x04, 16);
    put32(&empty, 1024 + 0x18, 2);
    put32(&empty, 1024 + 0x20, 0);
    assert(dsp_volume_mount(vol, empty.size, disk_read_cb, &empty) == DspVolDamaged);

    empty.fail_reads = 1;
    assert(dsp_volume_mount(vol, empty.size, disk_read_cb, &empty) == DspVolReadError);

    free(vol);
    disk_free(&empty);
}

int main(void) {
    test_ext4_volume();
    test_erofs_volume();
    test_corrupt_and_fallback_rejection();
    puts("dsp_volume_host: ext4, EROFS, symlinks, sparse/unwritten extents, inline tails, and corruption bounds PASS");
    return 0;
}
