/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * piano-esp-fat: Direct sector-aligned raw-FAT32 reader/writer for the hidden
 * Piano ESP slice (/dev/rdiskXs1 or image file). It needs no mounted volume, so it
 * works on a kernel without lifs too, and it orders its writes for a power cut.
 *
 * Every pread/pwrite uses page-aligned buffers (16 KiB) and device-block-aligned
 * (4096-byte-aligned on 4K-sector ESPs and /dev/rdisk* devices) offsets and
 * lengths so IOStorageFamily never faults with an alignment error.
 */
#define _DARWIN_C_SOURCE 1
#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <sys/disk.h>
#include <sys/ioctl.h>
#endif

/* A device has no advisory lock of its own; piano-update.sh runs fsck_msdos under the same file (lockf -k). */
#define DEVICE_LOCK      "/private/var/run/piano-esp-fat.lock"

#define PAGE_ALIGN_BYTES 16384u
#define IO_CHUNK_BYTES   (4u * 1024u * 1024u)
#define MAX_FAT_RAM      (64u * 1024u * 1024u)
#define MAX_DIR_ENTRIES  65536u
#define MAX_TREE_DEPTH   64u
#define LFN_MAX_SLOTS    20u
#define LFN_MAX_CHARS    255u

#define FAT32_MASK       0x0FFFFFFFu
#define FAT32_TOP_MASK   0xF0000000u
#define FAT32_BAD        0x0FFFFFF7u
#define FAT32_EOC_MIN    0x0FFFFFF8u
#define FAT32_EOC        0x0FFFFFFFu

#define ATTR_READ_ONLY   0x01u
#define ATTR_HIDDEN      0x02u
#define ATTR_SYSTEM      0x04u
#define ATTR_VOLUME_ID   0x08u
#define ATTR_DIRECTORY   0x10u
#define ATTR_ARCHIVE     0x20u
#define ATTR_LONG_NAME   0x0Fu
#define ATTR_LONG_MASK   0x3Fu

static const uint8_t kLfnOffsets[13] = {
    1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
};

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)rd16(p) | ((uint32_t)rd16(p + 2) << 16);
}

static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr32(uint8_t *p, uint32_t v) {
    wr16(p, (uint16_t)(v & 0xFFFFu));
    wr16(p + 2, (uint16_t)((v >> 16) & 0xFFFFu));
}

static void *alloc_aligned_zero(size_t size) {
    size_t rounded = (size + PAGE_ALIGN_BYTES - 1u) & ~(size_t)(PAGE_ALIGN_BYTES - 1u);
    if (rounded == 0) {
        rounded = PAGE_ALIGN_BYTES;
    }
    void *ptr = NULL;
    if (posix_memalign(&ptr, PAGE_ALIGN_BYTES, rounded) != 0 || !ptr) {
        return NULL;
    }
    memset(ptr, 0, rounded);
    return ptr;
}

typedef struct {
    int fd;
    int lock_fd;
    bool writable;
    uint64_t dev_bytes;
    uint32_t io_align;

    uint32_t sector_bytes;
    uint32_t spc;
    uint32_t cluster_bytes;
    uint32_t reserved_sectors;
    uint32_t num_fats;
    uint32_t total_sectors;
    uint32_t fat_sectors;
    uint16_t ext_flags;
    uint32_t active_fat;
    uint32_t root_cluster;
    uint16_t fsinfo_sector;
    uint16_t backup_boot_sector;
    uint32_t cluster_count;
    uint64_t data_offset;

    uint8_t *fat_bytes;
    size_t fat_byte_len;
    uint8_t *fat_dirty; /* 1 byte per FAT sector */
    uint32_t alloc_rover;

    uint8_t *bounce;
    uint8_t *io_buf;

    uint64_t aligned_reads;
    uint64_t aligned_writes;
} EspFat;

enum {
    EF_OK = 0,
    EF_ERR_IO = -1,
    EF_ERR_NOT_FAT32 = -2,
    EF_ERR_NOT_FOUND = -3,
    EF_ERR_NOT_DIR = -4,
    EF_ERR_IS_DIR = -5,
    EF_ERR_CORRUPT = -6,
    EF_ERR_NOSPC = -7,
    EF_ERR_INVAL = -8,
    EF_ERR_NOTEMPTY = -9
};

static int pread_exact_aligned(EspFat *v, void *buf, size_t len, uint64_t off) {
    if ((off % v->io_align) != 0 || (len % v->io_align) != 0 ||
        (((uintptr_t)buf) % 4096u) != 0) {
        fprintf(stderr, "piano-esp-fat: internal alignment violation on read (off=%" PRIu64 " len=%zu align=%u)\n",
                off, len, v->io_align);
        return EF_ERR_IO;
    }
    if (off > v->dev_bytes || len > v->dev_bytes - off) {
        return EF_ERR_CORRUPT;
    }
    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        size_t chunk = len - done;
        if (chunk > IO_CHUNK_BYTES) {
            chunk = IO_CHUNK_BYTES;
        }
        ssize_t n = pread(v->fd, dst + done, chunk, (off_t)(off + done));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return EF_ERR_IO;
        }
        if (n == 0) {
            return EF_ERR_IO;
        }
        done += (size_t)n;
    }
    v->aligned_reads++;
    return EF_OK;
}

static int pwrite_exact_aligned(EspFat *v, const void *buf, size_t len, uint64_t off) {
    if (!v->writable) {
        return EF_ERR_IO;
    }
    if ((off % v->io_align) != 0 || (len % v->io_align) != 0 ||
        (((uintptr_t)buf) % 4096u) != 0) {
        fprintf(stderr, "piano-esp-fat: internal alignment violation on write (off=%" PRIu64 " len=%zu align=%u)\n",
                off, len, v->io_align);
        return EF_ERR_IO;
    }
    if (off > v->dev_bytes || len > v->dev_bytes - off) {
        return EF_ERR_CORRUPT;
    }
    const uint8_t *src = (const uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        size_t chunk = len - done;
        if (chunk > IO_CHUNK_BYTES) {
            chunk = IO_CHUNK_BYTES;
        }
        ssize_t n = pwrite(v->fd, src + done, chunk, (off_t)(off + done));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return EF_ERR_IO;
        }
        if (n == 0) {
            return EF_ERR_IO;
        }
        done += (size_t)n;
    }
    v->aligned_writes++;
    return EF_OK;
}

static int raw_read(EspFat *v, uint64_t off, void *dst, size_t len) {
    if (len == 0) {
        return EF_OK;
    }
    if (off > v->dev_bytes || len > v->dev_bytes - off) {
        return EF_ERR_CORRUPT;
    }
    if ((off % v->io_align) == 0 && (len % v->io_align) == 0 &&
        (((uintptr_t)dst) % 4096u) == 0) {
        return pread_exact_aligned(v, dst, len, off);
    }
    uint8_t *out = (uint8_t *)dst;
    while (len > 0) {
        uint64_t aligned_off = (off / v->io_align) * v->io_align;
        size_t head = (size_t)(off - aligned_off);
        size_t max_payload = IO_CHUNK_BYTES - head;
        size_t take = len < max_payload ? len : max_payload;
        size_t aligned_len = ((head + take + v->io_align - 1u) / v->io_align) * v->io_align;
        if (aligned_off + aligned_len > v->dev_bytes) {
            return EF_ERR_CORRUPT;
        }
        int rc = pread_exact_aligned(v, v->io_buf, aligned_len, aligned_off);
        if (rc != EF_OK) {
            return rc;
        }
        memcpy(out, v->io_buf + head, take);
        off += take;
        out += take;
        len -= take;
    }
    return EF_OK;
}

static int raw_write(EspFat *v, uint64_t off, const void *src, size_t len) {
    if (len == 0) {
        return EF_OK;
    }
    if (off > v->dev_bytes || len > v->dev_bytes - off) {
        return EF_ERR_CORRUPT;
    }
    if ((off % v->io_align) == 0 && (len % v->io_align) == 0 &&
        (((uintptr_t)src) % 4096u) == 0) {
        return pwrite_exact_aligned(v, src, len, off);
    }
    const uint8_t *in = (const uint8_t *)src;
    while (len > 0) {
        uint64_t aligned_off = (off / v->io_align) * v->io_align;
        size_t head = (size_t)(off - aligned_off);
        size_t max_payload = IO_CHUNK_BYTES - head;
        size_t take = len < max_payload ? len : max_payload;
        size_t aligned_len = ((head + take + v->io_align - 1u) / v->io_align) * v->io_align;
        if (aligned_off + aligned_len > v->dev_bytes) {
            return EF_ERR_CORRUPT;
        }
        if (head != 0 || (head + take) != aligned_len) {
            int rc = pread_exact_aligned(v, v->io_buf, aligned_len, aligned_off);
            if (rc != EF_OK) {
                return rc;
            }
        }
        memcpy(v->io_buf + head, in, take);
        int rc = pwrite_exact_aligned(v, v->io_buf, aligned_len, aligned_off);
        if (rc != EF_OK) {
            return rc;
        }
        off += take;
        in += take;
        len -= take;
    }
    return EF_OK;
}

static void esp_close(EspFat *v) {
    if (!v) {
        return;
    }
    if (v->fd >= 0) {
        close(v->fd);
        v->fd = -1;
    }
    if (v->lock_fd >= 0) {
        close(v->lock_fd);
    }
    free(v->fat_bytes);
    free(v->fat_dirty);
    free(v->bounce);
    free(v->io_buf);
    memset(v, 0, sizeof(*v));
    v->fd = -1;
    v->lock_fd = -1;
}

static bool is_pow2(uint32_t x) {
    return x != 0 && (x & (x - 1u)) == 0;
}

static int esp_open(EspFat *v, const char *dev_path, bool writable) {
    memset(v, 0, sizeof(*v));
    v->fd = -1;
    v->lock_fd = -1;
    v->writable = writable;

    int flags = writable ? O_RDWR : O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    v->fd = open(dev_path, flags);
    if (v->fd < 0) {
        return EF_ERR_IO;
    }

    struct stat st;
    if (fstat(v->fd, &st) != 0) {
        esp_close(v);
        return EF_ERR_IO;
    }

    /* One writer at a time, and no reader beside it: each run holds the whole FAT in memory. The startup job, an update and the
     * switches of Piano Monitor may all be at the partition. */
    if (!S_ISREG(st.st_mode)) {
        v->lock_fd = open(DEVICE_LOCK, O_RDONLY | O_CREAT | O_CLOEXEC, 0600);
    }
    int lock_on = S_ISREG(st.st_mode) ? v->fd : v->lock_fd;
    while (lock_on >= 0 && flock(lock_on, writable ? LOCK_EX : LOCK_SH) != 0) {
        if (errno != EINTR) {
            esp_close(v);
            return EF_ERR_IO;
        }
    }

    uint32_t dev_bs = 4096u;
    if (S_ISREG(st.st_mode)) {
        v->dev_bytes = (uint64_t)st.st_size;
        dev_bs = (v->dev_bytes >= 4096u && (v->dev_bytes % 4096u) == 0) ? 4096u : 512u;
    } else if (S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode)) {
#ifdef __APPLE__
        uint32_t bs = 0;
        uint64_t bc = 0;
        if (ioctl(v->fd, DKIOCGETBLOCKSIZE, &bs) == 0 && bs >= 512u && is_pow2(bs) &&
            ioctl(v->fd, DKIOCGETBLOCKCOUNT, &bc) == 0 && bc > 0) {
            dev_bs = bs >= 4096u ? bs : 4096u;
            v->dev_bytes = (uint64_t)bs * bc;
        } else {
            esp_close(v);
            return EF_ERR_IO;
        }
#else
        off_t end = lseek(v->fd, 0, SEEK_END);
        if (end <= 0) {
            esp_close(v);
            return EF_ERR_IO;
        }
        v->dev_bytes = (uint64_t)end;
        dev_bs = 4096u;
#endif
    } else {
        esp_close(v);
        return EF_ERR_IO;
    }

    if (v->dev_bytes < 4096u) {
        esp_close(v);
        return EF_ERR_NOT_FAT32;
    }

    v->io_align = dev_bs;
    v->bounce = (uint8_t *)alloc_aligned_zero(PAGE_ALIGN_BYTES);
    v->io_buf = (uint8_t *)alloc_aligned_zero(IO_CHUNK_BYTES);
    if (!v->bounce || !v->io_buf) {
        esp_close(v);
        return EF_ERR_IO;
    }

    if (pread_exact_aligned(v, v->bounce, 4096u, 0) != EF_OK) {
        esp_close(v);
        return EF_ERR_IO;
    }

    const uint8_t *b = v->bounce;
    if (b[510] != 0x55u || b[511] != 0xAAu) {
        esp_close(v);
        return EF_ERR_NOT_FAT32;
    }

    uint32_t bps = rd16(b + 11);
    uint32_t spc = b[13];
    uint32_t reserved = rd16(b + 14);
    uint32_t fats = b[16];
    uint32_t root_ent = rd16(b + 17);
    uint32_t tot16 = rd16(b + 19);
    uint32_t fat16 = rd16(b + 22);
    uint32_t tot32 = rd32(b + 32);
    uint32_t fat32 = rd32(b + 36);
    uint16_t ext_flags = rd16(b + 40);
    uint16_t fs_ver = rd16(b + 42);
    uint32_t root_clus = rd32(b + 44) & FAT32_MASK;
    uint16_t fsinfo = rd16(b + 48);
    uint16_t bkboot = rd16(b + 50);

    if (!is_pow2(bps) || bps < 512u || bps > 4096u ||
        !is_pow2(spc) || spc > 128u ||
        reserved == 0 || fats == 0 || fats > 4u ||
        root_ent != 0 || tot16 != 0 || fat16 != 0 ||
        tot32 == 0 || fat32 == 0 || fs_ver != 0) {
        esp_close(v);
        return EF_ERR_NOT_FAT32;
    }

    uint64_t data_sec = (uint64_t)reserved + (uint64_t)fats * (uint64_t)fat32;
    if ((uint64_t)tot32 <= data_sec || (uint64_t)tot32 * bps > v->dev_bytes) {
        esp_close(v);
        return EF_ERR_NOT_FAT32;
    }

    uint64_t clusters = ((uint64_t)tot32 - data_sec) / spc;
    if (clusters == 0 || clusters > 0x0FFFFFF0u) {
        esp_close(v);
        return EF_ERR_NOT_FAT32;
    }
    if (((uint64_t)fat32 * bps) / 4u < clusters + 2u) {
        esp_close(v);
        return EF_ERR_NOT_FAT32;
    }

    uint32_t active_fat = 0;
    if (ext_flags & 0x0080u) {
        active_fat = ext_flags & 0x000Fu;
        if (active_fat >= fats) {
            esp_close(v);
            return EF_ERR_NOT_FAT32;
        }
    }
    if (root_clus < 2u || root_clus >= clusters + 2u) {
        esp_close(v);
        return EF_ERR_NOT_FAT32;
    }

    uint64_t fat_bytes64 = (uint64_t)fat32 * bps;
    if (fat_bytes64 > MAX_FAT_RAM) {
        esp_close(v);
        return EF_ERR_NOT_FAT32;
    }

    v->sector_bytes = bps;
    v->spc = spc;
    v->cluster_bytes = bps * spc;
    v->reserved_sectors = reserved;
    v->num_fats = fats;
    v->total_sectors = tot32;
    v->fat_sectors = fat32;
    v->ext_flags = ext_flags;
    v->active_fat = active_fat;
    v->root_cluster = root_clus;
    v->fsinfo_sector = fsinfo;
    v->backup_boot_sector = bkboot;
    v->cluster_count = (uint32_t)clusters;
    v->data_offset = data_sec * bps;
    v->alloc_rover = 2u;

    if (S_ISREG(st.st_mode) && (v->dev_bytes % 4096u) != 0) {
        v->io_align = bps;
    } else {
        v->io_align = bps >= dev_bs ? bps : dev_bs;
    }

    v->fat_byte_len = (size_t)fat_bytes64;
    v->fat_bytes = (uint8_t *)alloc_aligned_zero(v->fat_byte_len);
    v->fat_dirty = (uint8_t *)calloc(v->fat_sectors, 1u);
    if (!v->fat_bytes || !v->fat_dirty) {
        esp_close(v);
        return EF_ERR_IO;
    }

    uint64_t active_fat_off = ((uint64_t)reserved + (uint64_t)active_fat * fat32) * bps;
    int rc = raw_read(v, active_fat_off, v->fat_bytes, v->fat_byte_len);
    if (rc != EF_OK) {
        esp_close(v);
        return rc;
    }

    return EF_OK;
}

static bool valid_cluster(const EspFat *v, uint32_t c) {
    return c >= 2u && (c - 2u) < v->cluster_count;
}

static uint64_t cluster_byte_offset(const EspFat *v, uint32_t c) {
    return v->data_offset + (uint64_t)(c - 2u) * v->cluster_bytes;
}

static uint32_t fat_get(const EspFat *v, uint32_t c) {
    return rd32(v->fat_bytes + (size_t)c * 4u) & FAT32_MASK;
}

static void fat_set(EspFat *v, uint32_t c, uint32_t val) {
    size_t byte_off = (size_t)c * 4u;
    uint32_t prev = rd32(v->fat_bytes + byte_off);
    uint32_t merged = (prev & FAT32_TOP_MASK) | (val & FAT32_MASK);
    if (prev != merged) {
        wr32(v->fat_bytes + byte_off, merged);
        v->fat_dirty[byte_off / v->sector_bytes] = 1u;
    }
}

static void count_free_clusters(const EspFat *v, uint32_t *out_free, uint32_t *out_next) {
    uint32_t free_cnt = 0;
    uint32_t first_free = 0xFFFFFFFFu;
    uint32_t limit = v->cluster_count + 2u;
    for (uint32_t c = 2u; c < limit; ++c) {
        if (fat_get(v, c) == 0u) {
            free_cnt++;
            if (first_free == 0xFFFFFFFFu) {
                first_free = c;
            }
        }
    }
    if (out_free) {
        *out_free = free_cnt;
    }
    if (out_next) {
        *out_next = first_free;
    }
}

static int update_one_fsinfo(EspFat *v, uint32_t sector_idx, uint32_t free_cnt, uint32_t next_free, bool require_sig) {
    if (sector_idx == 0 || sector_idx == 0xFFFFu || sector_idx >= v->reserved_sectors) {
        return EF_OK;
    }
    uint64_t off = (uint64_t)sector_idx * v->sector_bytes;
    int rc = raw_read(v, off, v->bounce, v->sector_bytes);
    if (rc != EF_OK) {
        return rc;
    }
    if (rd32(v->bounce + 0) != 0x41615252u ||
        rd32(v->bounce + 484) != 0x61417272u ||
        rd32(v->bounce + 508) != 0xAA550000u) {
        return require_sig ? EF_OK : EF_OK;
    }
    wr32(v->bounce + 488, free_cnt);
    wr32(v->bounce + 492, next_free);
    return raw_write(v, off, v->bounce, v->sector_bytes);
}

static int esp_flush(EspFat *v) {
    if (!v->writable) {
        return EF_OK;
    }
    uint32_t s = 0;
    while (s < v->fat_sectors) {
        if (!v->fat_dirty[s]) {
            s++;
            continue;
        }
        uint32_t run_start = s;
        while (s < v->fat_sectors && v->fat_dirty[s]) {
            v->fat_dirty[s] = 0;
            s++;
        }
        uint32_t run_secs = s - run_start;
        size_t run_bytes = (size_t)run_secs * v->sector_bytes;
        const uint8_t *src = v->fat_bytes + (size_t)run_start * v->sector_bytes;

        if (v->ext_flags & 0x0080u) {
            uint64_t off = ((uint64_t)v->reserved_sectors +
                            (uint64_t)v->active_fat * v->fat_sectors + run_start) * v->sector_bytes;
            int rc = raw_write(v, off, src, run_bytes);
            if (rc != EF_OK) {
                return rc;
            }
        } else {
            for (uint32_t f = 0; f < v->num_fats; ++f) {
                uint64_t off = ((uint64_t)v->reserved_sectors +
                                (uint64_t)f * v->fat_sectors + run_start) * v->sector_bytes;
                int rc = raw_write(v, off, src, run_bytes);
                if (rc != EF_OK) {
                    return rc;
                }
            }
        }
    }

    uint32_t free_cnt = 0;
    uint32_t next_free = 0xFFFFFFFFu;
    count_free_clusters(v, &free_cnt, &next_free);

    if (v->fsinfo_sector != 0 && v->fsinfo_sector != 0xFFFFu && v->fsinfo_sector < v->reserved_sectors) {
        int rc = update_one_fsinfo(v, v->fsinfo_sector, free_cnt, next_free, true);
        if (rc != EF_OK) {
            return rc;
        }
        if (v->backup_boot_sector != 0 && v->backup_boot_sector != 0xFFFFu) {
            uint32_t bk_fsi = (uint32_t)v->backup_boot_sector + (uint32_t)v->fsinfo_sector;
            if (bk_fsi < v->reserved_sectors) {
                rc = update_one_fsinfo(v, bk_fsi, free_cnt, next_free, false);
                if (rc != EF_OK) {
                    return rc;
                }
            }
        }
    }

    if (fsync(v->fd) != 0) {
        return EF_ERR_IO;
    }
    return EF_OK;
}

static int collect_chain(const EspFat *v, uint32_t first_cluster, uint32_t **out_list, uint32_t *out_len) {
    *out_list = NULL;
    *out_len = 0;
    if (first_cluster == 0) {
        return EF_OK;
    }
    if (!valid_cluster(v, first_cluster)) {
        return EF_ERR_CORRUPT;
    }
    uint32_t cap = 64u;
    uint32_t *list = (uint32_t *)malloc((size_t)cap * sizeof(uint32_t));
    if (!list) {
        return EF_ERR_IO;
    }
    uint32_t len = 0;
    uint32_t cur = first_cluster;
    uint32_t checkpoint = cur;
    uint32_t span = 1u;
    uint32_t dist = 0u;

    while (true) {
        if (!valid_cluster(v, cur) || len >= v->cluster_count) {
            free(list);
            return EF_ERR_CORRUPT;
        }
        if (len == cap) {
            if (cap > v->cluster_count / 2u) {
                cap = v->cluster_count;
            } else {
                cap *= 2u;
            }
            uint32_t *grown = (uint32_t *)realloc(list, (size_t)cap * sizeof(uint32_t));
            if (!grown) {
                free(list);
                return EF_ERR_IO;
            }
            list = grown;
        }
        list[len++] = cur;
        uint32_t next = fat_get(v, cur);
        if (next >= FAT32_EOC_MIN) {
            break;
        }
        if (next == 0 || next == 1u || next == FAT32_BAD || !valid_cluster(v, next)) {
            free(list);
            return EF_ERR_CORRUPT;
        }
        if (next == checkpoint) {
            free(list);
            return EF_ERR_CORRUPT;
        }
        if (++dist == span) {
            checkpoint = next;
            span *= 2u;
            dist = 0u;
        }
        cur = next;
    }
    *out_list = list;
    *out_len = len;
    return EF_OK;
}

static int free_chain(EspFat *v, uint32_t first_cluster) {
    if (first_cluster == 0) {
        return EF_OK;
    }
    uint32_t *list = NULL;
    uint32_t len = 0;
    int rc = collect_chain(v, first_cluster, &list, &len);
    if (rc != EF_OK) {
        return rc;
    }
    for (uint32_t i = 0; i < len; ++i) {
        fat_set(v, list[i], 0u);
        if (list[i] < v->alloc_rover) {
            v->alloc_rover = list[i];
        }
    }
    free(list);
    return EF_OK;
}

static int alloc_clusters(EspFat *v, uint32_t count, uint32_t **out_list) {
    *out_list = NULL;
    if (count == 0) {
        return EF_OK;
    }
    if (count > v->cluster_count) {
        return EF_ERR_NOSPC;
    }
    uint32_t *list = (uint32_t *)malloc((size_t)count * sizeof(uint32_t));
    if (!list) {
        return EF_ERR_IO;
    }
    uint32_t limit = v->cluster_count + 2u;
    uint32_t start = v->alloc_rover;
    if (start < 2u || start >= limit) {
        start = 2u;
    }
    uint32_t found = 0;
    for (uint32_t pass = 0; pass < 2u && found < count; ++pass) {
        uint32_t lo = (pass == 0) ? start : 2u;
        uint32_t hi = (pass == 0) ? limit : start;
        for (uint32_t c = lo; c < hi && found < count; ++c) {
            if (fat_get(v, c) == 0u) {
                list[found++] = c;
            }
        }
    }
    if (found < count) {
        free(list);
        return EF_ERR_NOSPC;
    }
    for (uint32_t i = 0; i + 1u < count; ++i) {
        fat_set(v, list[i], list[i + 1u]);
    }
    fat_set(v, list[count - 1u], FAT32_EOC);
    v->alloc_rover = (list[count - 1u] + 1u < limit) ? (list[count - 1u] + 1u) : 2u;
    *out_list = list;
    return EF_OK;
}

static uint8_t sfn_checksum(const uint8_t sfn[11]) {
    uint8_t sum = 0;
    for (unsigned i = 0; i < 11u; ++i) {
        sum = (uint8_t)(((sum & 1u) << 7u) + (sum >> 1u) + sfn[i]);
    }
    return sum;
}

static char ascii_up(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static int strcasecmp_ascii(const char *a, const char *b) {
    while (*a && *b) {
        char ca = ascii_up(*a);
        char cb = ascii_up(*b);
        if (ca != cb) {
            return (unsigned char)ca - (unsigned char)cb;
        }
        a++;
        b++;
    }
    return (unsigned char)ascii_up(*a) - (unsigned char)ascii_up(*b);
}

static void format_sfn_string(const uint8_t raw[11], uint8_t nt_res, char out[16]) {
    bool lower_base = (nt_res & 0x08u) != 0;
    bool lower_ext = (nt_res & 0x10u) != 0;
    size_t pos = 0;
    unsigned base_end = 8u;
    while (base_end > 0 && raw[base_end - 1u] == ' ') {
        base_end--;
    }
    for (unsigned i = 0; i < base_end; ++i) {
        uint8_t ch = (i == 0 && raw[0] == 0x05u) ? 0xE5u : raw[i];
        if (lower_base && ch >= 'A' && ch <= 'Z') {
            ch = (uint8_t)(ch + 32u);
        }
        out[pos++] = (char)ch;
    }
    unsigned ext_end = 11u;
    while (ext_end > 8u && raw[ext_end - 1u] == ' ') {
        ext_end--;
    }
    if (ext_end > 8u) {
        out[pos++] = '.';
        for (unsigned i = 8u; i < ext_end; ++i) {
            uint8_t ch = raw[i];
            if (lower_ext && ch >= 'A' && ch <= 'Z') {
                ch = (uint8_t)(ch + 32u);
            }
            out[pos++] = (char)ch;
        }
    }
    out[pos] = '\0';
}

typedef struct {
    char name[LFN_MAX_CHARS + 1u];
    uint8_t sfn[11];
    uint8_t attr;
    uint32_t first_cluster;
    uint32_t size;
    uint32_t first_slot; /* first LFN slot (or sfn_slot if no LFN) */
    uint32_t sfn_slot;
} DirItem;

typedef struct {
    uint32_t dir_cluster;
    bool is_root;
    uint32_t *clusters;
    uint32_t num_clusters;
    uint8_t *buf;
    uint32_t total_slots;
} DirBuffer;

static void dirbuf_free(DirBuffer *db) {
    if (!db) {
        return;
    }
    free(db->clusters);
    free(db->buf);
    memset(db, 0, sizeof(*db));
}

static int dirbuf_load(EspFat *v, uint32_t dir_cluster, bool is_root, DirBuffer *db) {
    memset(db, 0, sizeof(*db));
    db->dir_cluster = dir_cluster;
    db->is_root = is_root;

    int rc = collect_chain(v, dir_cluster, &db->clusters, &db->num_clusters);
    if (rc != EF_OK) {
        return rc;
    }
    if (db->num_clusters == 0 || (uint64_t)db->num_clusters * (v->cluster_bytes / 32u) > MAX_DIR_ENTRIES) {
        dirbuf_free(db);
        return EF_ERR_CORRUPT;
    }
    size_t total_bytes = (size_t)db->num_clusters * v->cluster_bytes;
    db->buf = (uint8_t *)alloc_aligned_zero(total_bytes);
    if (!db->buf) {
        dirbuf_free(db);
        return EF_ERR_IO;
    }
    for (uint32_t i = 0; i < db->num_clusters; ++i) {
        rc = raw_read(v, cluster_byte_offset(v, db->clusters[i]),
                      db->buf + (size_t)i * v->cluster_bytes, v->cluster_bytes);
        if (rc != EF_OK) {
            dirbuf_free(db);
            return rc;
        }
    }
    db->total_slots = (uint32_t)(total_bytes / 32u);
    return EF_OK;
}

static int dirbuf_write_slot_range(EspFat *v, const DirBuffer *db, uint32_t first_slot, uint32_t last_slot) {
    uint32_t spc_slots = v->cluster_bytes / 32u;
    uint32_t first_idx = first_slot / spc_slots;
    uint32_t last_idx = last_slot / spc_slots;
    if (last_idx >= db->num_clusters) {
        return EF_ERR_CORRUPT;
    }
    for (uint32_t i = first_idx; i <= last_idx; ++i) {
        int rc = raw_write(v, cluster_byte_offset(v, db->clusters[i]),
                           db->buf + (size_t)i * v->cluster_bytes, v->cluster_bytes);
        if (rc != EF_OK) {
            return rc;
        }
    }
    return EF_OK;
}

static int dirbuf_extend_one_cluster(EspFat *v, DirBuffer *db) {
    uint32_t spc_slots = v->cluster_bytes / 32u;
    if ((uint64_t)(db->num_clusters + 1u) * spc_slots > MAX_DIR_ENTRIES) {
        return EF_ERR_NOSPC;
    }
    uint32_t *new_clus_arr = NULL;
    int rc = alloc_clusters(v, 1u, &new_clus_arr);
    if (rc != EF_OK) {
        return rc;
    }
    uint32_t new_clus = new_clus_arr[0];
    free(new_clus_arr);

    size_t old_bytes = (size_t)db->num_clusters * v->cluster_bytes;
    size_t new_bytes = old_bytes + v->cluster_bytes;
    uint8_t *new_buf = (uint8_t *)alloc_aligned_zero(new_bytes);
    if (!new_buf) {
        fat_set(v, new_clus, 0u);
        return EF_ERR_IO;
    }
    uint32_t *grown_list = (uint32_t *)realloc(db->clusters, (size_t)(db->num_clusters + 1u) * sizeof(uint32_t));
    if (!grown_list) {
        free(new_buf);
        fat_set(v, new_clus, 0u);
        return EF_ERR_IO;
    }
    db->clusters = grown_list;
    memcpy(new_buf, db->buf, old_bytes);
    free(db->buf);
    db->buf = new_buf;

    /* Zero out the newly allocated directory cluster on disk before linking it. */
    rc = raw_write(v, cluster_byte_offset(v, new_clus), db->buf + old_bytes, v->cluster_bytes);
    if (rc != EF_OK) {
        fat_set(v, new_clus, 0u);
        return rc;
    }
    fat_set(v, db->clusters[db->num_clusters - 1u], new_clus);
    db->clusters[db->num_clusters] = new_clus;
    db->num_clusters += 1u;
    db->total_slots += spc_slots;
    return EF_OK;
}

typedef struct {
    uint16_t u16[LFN_MAX_SLOTS * 13u];
    bool valid;
    uint8_t next_seq;
    uint8_t sum;
    uint8_t total_seq;
    uint32_t first_slot;
} LfnState;

static void lfn_reset(LfnState *st) {
    st->valid = false;
    st->next_seq = 0;
    st->sum = 0;
    st->total_seq = 0;
    st->first_slot = 0;
}

static void lfn_feed(LfnState *st, const uint8_t *d, uint32_t slot) {
    uint8_t seq = d[0] & 0x1Fu;
    if ((d[0] & 0xA0u) != 0 || d[12] != 0 || rd16(d + 26) != 0) {
        lfn_reset(st);
        return;
    }
    if (d[0] & 0x40u) {
        if (seq < 1u || seq > LFN_MAX_SLOTS) {
            lfn_reset(st);
            return;
        }
        st->valid = true;
        st->total_seq = seq;
        st->next_seq = seq;
        st->sum = d[13];
        st->first_slot = slot;
    } else {
        if (!st->valid || seq == 0 || seq + 1u != st->next_seq || d[13] != st->sum) {
            lfn_reset(st);
            return;
        }
        st->next_seq = seq;
    }
    for (unsigned k = 0; k < 13u; ++k) {
        st->u16[(seq - 1u) * 13u + k] = rd16(d + kLfnOffsets[k]);
    }
}

static bool lfn_extract_ascii(const LfnState *st, const uint8_t sfn[11], char out[LFN_MAX_CHARS + 1u]) {
    if (!st->valid || st->next_seq != 1u || sfn_checksum(sfn) != st->sum) {
        return false;
    }
    size_t max_chars = (size_t)st->total_seq * 13u;
    size_t len = 0;
    while (len < max_chars && st->u16[len] != 0x0000u) {
        if (st->u16[len] == 0xFFFFu || st->u16[len] > 0x007Fu) {
            return false;
        }
        len++;
    }
    if (len == 0 || len > LFN_MAX_CHARS) {
        return false;
    }
    /* Verify remaining slots in the last LFN entry are properly padded with 0xFFFF after NUL. */
    if (len < max_chars) {
        for (size_t k = len + 1u; k < max_chars; ++k) {
            if (st->u16[k] != 0xFFFFu) {
                return false;
            }
        }
    }
    for (size_t i = 0; i < len; ++i) {
        out[i] = (char)st->u16[i];
    }
    out[len] = '\0';
    return true;
}

static int dirbuf_list(const DirBuffer *db, DirItem **out_items, size_t *out_count) {
    *out_items = NULL;
    *out_count = 0;
    size_t cap = 32u;
    DirItem *items = (DirItem *)malloc(cap * sizeof(DirItem));
    if (!items) {
        return EF_ERR_IO;
    }
    size_t count = 0;
    LfnState lfn;
    lfn_reset(&lfn);

    for (uint32_t slot = 0; slot < db->total_slots; ++slot) {
        const uint8_t *d = db->buf + (size_t)slot * 32u;
        if (d[0] == 0x00u) {
            break;
        }
        if (d[0] == 0xE5u) {
            lfn_reset(&lfn);
            continue;
        }
        if ((d[11] & ATTR_LONG_MASK) == ATTR_LONG_NAME) {
            lfn_feed(&lfn, d, slot);
            continue;
        }
        if (d[11] & ATTR_VOLUME_ID) {
            lfn_reset(&lfn);
            continue;
        }

        DirItem item;
        memset(&item, 0, sizeof(item));
        memcpy(item.sfn, d, 11u);
        item.attr = d[11];
        item.first_cluster = ((uint32_t)(rd16(d + 20) & 0x0FFFu) << 16u) | (uint32_t)rd16(d + 26);
        item.size = rd32(d + 28);
        item.sfn_slot = slot;

        if (lfn_extract_ascii(&lfn, item.sfn, item.name)) {
            item.first_slot = lfn.first_slot;
        } else {
            char sfn_str[16];
            format_sfn_string(item.sfn, d[12], sfn_str);
            snprintf(item.name, sizeof(item.name), "%s", sfn_str);
            item.first_slot = slot;
        }
        lfn_reset(&lfn);

        if (count == cap) {
            cap *= 2u;
            DirItem *grown = (DirItem *)realloc(items, cap * sizeof(DirItem));
            if (!grown) {
                free(items);
                return EF_ERR_IO;
            }
            items = grown;
        }
        items[count++] = item;
    }

    *out_items = items;
    *out_count = count;
    return EF_OK;
}

static bool valid_component_name(const char *name, size_t len) {
    if (len == 0 || len > LFN_MAX_CHARS) {
        return false;
    }
    if ((len == 1u && name[0] == '.') || (len == 2u && name[0] == '.' && name[1] == '.')) {
        return false;
    }
    if (name[len - 1u] == ' ' || name[len - 1u] == '.') {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20u || c > 0x7Eu) {
            return false;
        }
        switch (c) {
            case '"':
            case '*':
            case '/':
            case ':':
            case '<':
            case '>':
            case '?':
            case '\\':
            case '|':
                return false;
            default:
                break;
        }
    }
    return true;
}

static bool is_valid_sfn_char(unsigned char c) {
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
        return true;
    }
    switch (c) {
        case '$': case '%': case '\'': case '-': case '_': case '@':
        case '~': case '`': case '!': case '(': case ')': case '{':
        case '}': case '^': case '#': case '&':
            return true;
        default:
            return false;
    }
}

static bool try_exact_uppercase_sfn(const char *name, uint8_t sfn_out[11]) {
    size_t len = strlen(name);
    if (len == 0 || len > 12u) {
        return false;
    }
    const char *dot = strchr(name, '.');
    size_t base_len = dot ? (size_t)(dot - name) : len;
    size_t ext_len = 0;
    if (dot) {
        if (strchr(dot + 1, '.') != NULL) {
            return false;
        }
        ext_len = len - base_len - 1u;
        if (ext_len == 0 || ext_len > 3u) {
            return false;
        }
    }
    if (base_len == 0 || base_len > 8u) {
        return false;
    }
    memset(sfn_out, ' ', 11u);
    for (size_t i = 0; i < base_len; ++i) {
        unsigned char c = (unsigned char)name[i];
        if (!is_valid_sfn_char(c)) {
            return false;
        }
        sfn_out[i] = c;
    }
    for (size_t i = 0; i < ext_len; ++i) {
        unsigned char c = (unsigned char)dot[1u + i];
        if (!is_valid_sfn_char(c)) {
            return false;
        }
        sfn_out[8u + i] = c;
    }
    return true;
}

static bool sfn_exists_in_dir(const DirBuffer *db, const uint8_t sfn[11]) {
    for (uint32_t slot = 0; slot < db->total_slots; ++slot) {
        const uint8_t *d = db->buf + (size_t)slot * 32u;
        if (d[0] == 0x00u) {
            break;
        }
        if (d[0] == 0xE5u || (d[11] & ATTR_LONG_MASK) == ATTR_LONG_NAME || (d[11] & ATTR_VOLUME_ID)) {
            continue;
        }
        if (memcmp(d, sfn, 11u) == 0) {
            return true;
        }
    }
    return false;
}

static int build_sfn_and_lfn(const DirBuffer *db, const char *name, uint8_t sfn_out[11], bool *out_needs_lfn) {
    if (try_exact_uppercase_sfn(name, sfn_out) && !sfn_exists_in_dir(db, sfn_out)) {
        *out_needs_lfn = false;
        return EF_OK;
    }
    *out_needs_lfn = true;

    /* Determine extension after last dot (ignoring leading dots). */
    const char * p = name;
    while (*p == '.') {
        p++;
    }
    const char *last_dot = strrchr(p, '.');
    size_t base_limit = last_dot ? (size_t)(last_dot - p) : strlen(p);

    char clean_base[16];
    size_t cb_len = 0;
    for (size_t i = 0; i < base_limit && cb_len < 8u; ++i) {
        unsigned char c = (unsigned char)ascii_up(p[i]);
        if (c == ' ' || c == '.') {
            continue;
        }
        clean_base[cb_len++] = is_valid_sfn_char(c) ? (char)c : '_';
    }
    if (cb_len == 0) {
        clean_base[cb_len++] = '_';
    }

    char clean_ext[4];
    size_t ce_len = 0;
    if (last_dot) {
        for (const char *e = last_dot + 1; *e && ce_len < 3u; ++e) {
            unsigned char c = (unsigned char)ascii_up(*e);
            if (c == ' ' || c == '.') {
                continue;
            }
            clean_ext[ce_len++] = is_valid_sfn_char(c) ? (char)c : '_';
        }
    }

    /* Fast path ~1..~9 with up to 6 base chars. */
    for (unsigned n = 1u; n <= 9u; ++n) {
        memset(sfn_out, ' ', 11u);
        size_t prefix = cb_len < 6u ? cb_len : 6u;
        memcpy(sfn_out, clean_base, prefix);
        sfn_out[prefix] = '~';
        sfn_out[prefix + 1u] = (uint8_t)('0' + n);
        memcpy(sfn_out + 8u, clean_ext, ce_len);
        if (!sfn_exists_in_dir(db, sfn_out)) {
            return EF_OK;
        }
    }

    /* Hash-assisted numeric tail for dense prefix collisions (e.g. 64-hex SHA256 names). */
    uint32_t h = 2166136261u;
    for (const char *s = name; *s; ++s) {
        h ^= (uint8_t)ascii_up(*s);
        h *= 16777619u;
    }
    for (unsigned attempt = 0; attempt < 65536u; ++attempt) {
        uint16_t tag = (uint16_t)((h + attempt) & 0xFFFFu);
        char hex4[5];
        snprintf(hex4, sizeof(hex4), "%04X", (unsigned)tag);
        for (unsigned n = 1u; n <= 9u; ++n) {
            memset(sfn_out, ' ', 11u);
            size_t prefix = cb_len < 2u ? cb_len : 2u;
            memcpy(sfn_out, clean_base, prefix);
            memcpy(sfn_out + prefix, hex4, 4u);
            sfn_out[prefix + 4u] = '~';
            sfn_out[prefix + 5u] = (uint8_t)('0' + n);
            memcpy(sfn_out + 8u, clean_ext, ce_len);
            if (!sfn_exists_in_dir(db, sfn_out)) {
                return EF_OK;
            }
        }
    }
    return EF_ERR_NOSPC;
}

static void fat_dos_now(uint16_t *out_date, uint16_t *out_time) {
    time_t now = time(NULL);
    struct tm tmv;
    if (!localtime_r(&now, &tmv) || tmv.tm_year + 1900 < 1980) {
        *out_date = (uint16_t)(((2026u - 1980u) << 9u) | (1u << 5u) | 1u);
        *out_time = 0u;
        return;
    }
    unsigned year = (unsigned)(tmv.tm_year + 1900);
    if (year > 2107u) {
        year = 2107u;
    }
    unsigned mon = (unsigned)(tmv.tm_mon + 1);
    unsigned day = (unsigned)tmv.tm_mday;
    unsigned hour = (unsigned)tmv.tm_hour;
    unsigned min = (unsigned)tmv.tm_min;
    unsigned sec2 = (unsigned)(tmv.tm_sec / 2);
    *out_date = (uint16_t)(((year - 1980u) << 9u) | (mon << 5u) | day);
    *out_time = (uint16_t)((hour << 11u) | (min << 5u) | sec2);
}

static void write_sfn_slot(uint8_t *slot_ptr, const uint8_t sfn[11], uint8_t attr,
                           uint32_t first_cluster, uint32_t size, uint16_t ddate, uint16_t dtime) {
    memset(slot_ptr, 0, 32u);
    memcpy(slot_ptr, sfn, 11u);
    slot_ptr[11] = attr;
    slot_ptr[12] = 0;
    slot_ptr[13] = 0;
    wr16(slot_ptr + 14, dtime);
    wr16(slot_ptr + 16, ddate);
    wr16(slot_ptr + 18, ddate);
    wr16(slot_ptr + 20, (uint16_t)((first_cluster >> 16u) & 0x0FFFu));
    wr16(slot_ptr + 22, dtime);
    wr16(slot_ptr + 24, ddate);
    wr16(slot_ptr + 26, (uint16_t)(first_cluster & 0xFFFFu));
    wr32(slot_ptr + 28, (attr & ATTR_DIRECTORY) ? 0u : size);
}

static int dirbuf_alloc_slots(EspFat *v, DirBuffer *db, uint32_t needed_slots, uint32_t *out_start_slot) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        uint32_t run_start = 0;
        uint32_t run_len = 0;
        bool hit_end = false;
        uint32_t end_slot = db->total_slots;

        for (uint32_t s = 0; s < db->total_slots; ++s) {
            uint8_t b0 = db->buf[(size_t)s * 32u];
            if (b0 == 0x00u) {
                if (run_len == 0) {
                    run_start = s;
                }
                hit_end = true;
                end_slot = s;
                break;
            }
            if (b0 == 0xE5u) {
                if (run_len == 0) {
                    run_start = s;
                }
                run_len++;
                if (run_len >= needed_slots) {
                    *out_start_slot = run_start;
                    return EF_OK;
                }
            } else {
                run_len = 0;
            }
        }
        if (hit_end) {
            uint32_t avail_to_end = run_len + (db->total_slots - end_slot);
            if (avail_to_end >= needed_slots) {
                /* Ensure slots past our newly allocated range up to end of cluster stay 0x00. */
                *out_start_slot = (run_len > 0) ? run_start : end_slot;
                return EF_OK;
            }
        }
        int rc = dirbuf_extend_one_cluster(v, db);
        if (rc != EF_OK) {
            return rc;
        }
    }
    return EF_ERR_NOSPC;
}

static int dirbuf_insert_entry(EspFat *v, DirBuffer *db, const char *name, uint8_t attr,
                               uint32_t first_cluster, uint32_t size) {
    uint8_t sfn[11];
    bool needs_lfn = false;
    int rc = build_sfn_and_lfn(db, name, sfn, &needs_lfn);
    if (rc != EF_OK) {
        return rc;
    }

    size_t name_len = strlen(name);
    uint32_t lfn_slots = needs_lfn ? (uint32_t)((name_len + 12u) / 13u) : 0u;
    uint32_t total_needed = lfn_slots + 1u;

    uint32_t start_slot = 0;
    rc = dirbuf_alloc_slots(v, db, total_needed, &start_slot);
    if (rc != EF_OK) {
        return rc;
    }

    uint8_t sum = sfn_checksum(sfn);
    for (uint32_t i = 0; i < lfn_slots; ++i) {
        uint32_t seq = lfn_slots - i;
        uint8_t *e = db->buf + (size_t)(start_slot + i) * 32u;
        memset(e, 0, 32u);
        e[0] = (uint8_t)(seq | (i == 0 ? 0x40u : 0x00u));
        e[11] = ATTR_LONG_NAME;
        e[12] = 0x00u;
        e[13] = sum;
        wr16(e + 26, 0u);
        for (unsigned k = 0; k < 13u; ++k) {
            size_t char_idx = (size_t)(seq - 1u) * 13u + k;
            uint16_t code;
            if (char_idx < name_len) {
                code = (uint8_t)name[char_idx];
            } else if (char_idx == name_len) {
                code = 0x0000u;
            } else {
                code = 0xFFFFu;
            }
            wr16(e + kLfnOffsets[k], code);
        }
    }

    uint16_t ddate = 0, dtime = 0;
    fat_dos_now(&ddate, &dtime);
    write_sfn_slot(db->buf + (size_t)(start_slot + lfn_slots) * 32u,
                   sfn, attr, first_cluster, size, ddate, dtime);

    return dirbuf_write_slot_range(v, db, start_slot, start_slot + lfn_slots);
}

static int dirbuf_find_item(const DirBuffer *db, const char *comp, size_t comp_len, DirItem *out_item) {
    DirItem *items = NULL;
    size_t count = 0;
    int rc = dirbuf_list(db, &items, &count);
    if (rc != EF_OK) {
        return rc;
    }
    char target[LFN_MAX_CHARS + 1u];
    if (comp_len > LFN_MAX_CHARS) {
        free(items);
        return EF_ERR_INVAL;
    }
    memcpy(target, comp, comp_len);
    target[comp_len] = '\0';

    int found = 0;
    for (size_t i = 0; i < count; ++i) {
        char sfn_str[16];
        format_sfn_string(items[i].sfn, 0u, sfn_str);
        if (strcasecmp_ascii(items[i].name, target) == 0 ||
            strcasecmp_ascii(sfn_str, target) == 0) {
            if (out_item) {
                *out_item = items[i];
            }
            found = 1;
            break;
        }
    }
    free(items);
    return found ? EF_OK : EF_ERR_NOT_FOUND;
}

typedef struct {
    bool is_root;
    uint8_t attr;
    uint32_t first_cluster;
    uint32_t size;
    uint32_t parent_cluster;
    bool parent_is_root;
    uint32_t first_slot;
    uint32_t sfn_slot;
    char name[LFN_MAX_CHARS + 1u];
} ResolvedNode;

static int resolve_path(EspFat *v, const char *rel_path, ResolvedNode *out_node) {
    if (!rel_path) {
        return EF_ERR_INVAL;
    }
    const char *p = rel_path;
    while (*p == '/') {
        p++;
    }
    if (*p == '\0' || strcmp(p, ".") == 0) {
        memset(out_node, 0, sizeof(*out_node));
        out_node->is_root = true;
        out_node->attr = ATTR_DIRECTORY;
        out_node->first_cluster = v->root_cluster;
        return EF_OK;
    }

    uint32_t cur_dir_clus = v->root_cluster;
    bool cur_is_root = true;
    unsigned depth = 0;

    while (*p) {
        while (*p == '/') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        if (++depth > MAX_TREE_DEPTH) {
            return EF_ERR_INVAL;
        }
        size_t n = 0;
        while (p[n] && p[n] != '/') {
            n++;
        }
        if (!valid_component_name(p, n)) {
            return EF_ERR_INVAL;
        }
        const char *rest = p + n;
        while (*rest == '/') {
            rest++;
        }
        bool is_last = (*rest == '\0');

        DirBuffer db;
        int rc = dirbuf_load(v, cur_dir_clus, cur_is_root, &db);
        if (rc != EF_OK) {
            return rc;
        }
        DirItem item;
        rc = dirbuf_find_item(&db, p, n, &item);
        dirbuf_free(&db);
        if (rc != EF_OK) {
            return rc;
        }

        if (is_last) {
            memset(out_node, 0, sizeof(*out_node));
            out_node->is_root = false;
            out_node->attr = item.attr;
            out_node->first_cluster = item.first_cluster;
            out_node->size = item.size;
            out_node->parent_cluster = cur_dir_clus;
            out_node->parent_is_root = cur_is_root;
            out_node->first_slot = item.first_slot;
            out_node->sfn_slot = item.sfn_slot;
            snprintf(out_node->name, sizeof(out_node->name), "%s", item.name);
            return EF_OK;
        }

        if (!(item.attr & ATTR_DIRECTORY)) {
            return EF_ERR_NOT_DIR;
        }
        if (!valid_cluster(v, item.first_cluster)) {
            return EF_ERR_CORRUPT;
        }
        cur_dir_clus = item.first_cluster;
        cur_is_root = false;
        p = rest;
    }
    return EF_ERR_INVAL;
}

static int create_fat_subdir(EspFat *v, uint32_t parent_clus, bool parent_is_root,
                             const char *dir_name, uint32_t *out_new_clus) {
    uint32_t *clus_arr = NULL;
    int rc = alloc_clusters(v, 1u, &clus_arr);
    if (rc != EF_OK) {
        return rc;
    }
    uint32_t new_clus = clus_arr[0];
    free(clus_arr);

    uint8_t *dir_cluster_buf = (uint8_t *)alloc_aligned_zero(v->cluster_bytes);
    if (!dir_cluster_buf) {
        fat_set(v, new_clus, 0u);
        return EF_ERR_IO;
    }

    uint16_t ddate = 0, dtime = 0;
    fat_dos_now(&ddate, &dtime);
    uint8_t dot_sfn[11] = {'.', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '};
    uint8_t dotdot_sfn[11] = {'.', '.', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '};
    /* Per FAT32 spec, ".." in a child of the root directory MUST store cluster 0. */
    uint32_t dotdot_clus = parent_is_root ? 0u : parent_clus;

    write_sfn_slot(dir_cluster_buf + 0u, dot_sfn, ATTR_DIRECTORY, new_clus, 0u, ddate, dtime);
    write_sfn_slot(dir_cluster_buf + 32u, dotdot_sfn, ATTR_DIRECTORY, dotdot_clus, 0u, ddate, dtime);

    rc = raw_write(v, cluster_byte_offset(v, new_clus), dir_cluster_buf, v->cluster_bytes);
    free(dir_cluster_buf);
    if (rc != EF_OK) {
        fat_set(v, new_clus, 0u);
        return rc;
    }

    DirBuffer pdb;
    rc = dirbuf_load(v, parent_clus, parent_is_root, &pdb);
    if (rc != EF_OK) {
        fat_set(v, new_clus, 0u);
        return rc;
    }
    rc = dirbuf_insert_entry(v, &pdb, dir_name, ATTR_DIRECTORY, new_clus, 0u);
    dirbuf_free(&pdb);
    if (rc != EF_OK) {
        fat_set(v, new_clus, 0u);
        return rc;
    }

    *out_new_clus = new_clus;
    return EF_OK;
}

static int ensure_parent_dirs(EspFat *v, const char *rel_path,
                              uint32_t *out_parent_clus, bool *out_parent_is_root,
                              char leaf_name[LFN_MAX_CHARS + 1u]) {
    const char *p = rel_path;
    while (*p == '/') {
        p++;
    }
    if (*p == '\0') {
        return EF_ERR_INVAL;
    }

    uint32_t cur_clus = v->root_cluster;
    bool cur_is_root = true;
    unsigned depth = 0;

    while (*p) {
        while (*p == '/') {
            p++;
        }
        if (*p == '\0') {
            return EF_ERR_INVAL;
        }
        if (++depth > MAX_TREE_DEPTH) {
            return EF_ERR_INVAL;
        }
        size_t n = 0;
        while (p[n] && p[n] != '/') {
            n++;
        }
        if (!valid_component_name(p, n)) {
            return EF_ERR_INVAL;
        }
        const char *rest = p + n;
        while (*rest == '/') {
            rest++;
        }
        char comp[LFN_MAX_CHARS + 1u];
        memcpy(comp, p, n);
        comp[n] = '\0';

        if (*rest == '\0') {
            *out_parent_clus = cur_clus;
            *out_parent_is_root = cur_is_root;
            snprintf(leaf_name, LFN_MAX_CHARS + 1u, "%s", comp);
            return EF_OK;
        }

        DirBuffer db;
        int rc = dirbuf_load(v, cur_clus, cur_is_root, &db);
        if (rc != EF_OK) {
            return rc;
        }
        DirItem item;
        rc = dirbuf_find_item(&db, comp, n, &item);
        dirbuf_free(&db);

        if (rc == EF_OK) {
            if (!(item.attr & ATTR_DIRECTORY)) {
                return EF_ERR_NOT_DIR;
            }
            if (!valid_cluster(v, item.first_cluster)) {
                return EF_ERR_CORRUPT;
            }
            cur_clus = item.first_cluster;
            cur_is_root = false;
        } else if (rc == EF_ERR_NOT_FOUND) {
            uint32_t next_clus = 0;
            rc = create_fat_subdir(v, cur_clus, cur_is_root, comp, &next_clus);
            if (rc != EF_OK) {
                return rc;
            }
            cur_clus = next_clus;
            cur_is_root = false;
        } else {
            return rc;
        }
        p = rest;
    }
    return EF_ERR_INVAL;
}

static int host_mkdir_p(const char *dir_path) {
    char tmp[PATH_MAX];
    size_t len = strlen(dir_path);
    if (len == 0 || len >= sizeof(tmp)) {
        return -1;
    }
    memcpy(tmp, dir_path, len + 1u);
    for (size_t i = 1u; i < len; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                return -1;
            }
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

static int extract_file_to_host(EspFat *v, uint32_t first_cluster, uint32_t file_size, const char *host_dest) {
    char parent[PATH_MAX];
    const char *slash = strrchr(host_dest, '/');
    if (slash && slash != host_dest) {
        size_t plen = (size_t)(slash - host_dest);
        if (plen >= sizeof(parent)) {
            return EF_ERR_INVAL;
        }
        memcpy(parent, host_dest, plen);
        parent[plen] = '\0';
        if (host_mkdir_p(parent) != 0) {
            return EF_ERR_IO;
        }
    }

    uint32_t *clusters = NULL;
    uint32_t num_clusters = 0;
    if (file_size == 0) {
        if (first_cluster != 0) {
            return EF_ERR_CORRUPT;
        }
    } else {
        int rc = collect_chain(v, first_cluster, &clusters, &num_clusters);
        if (rc != EF_OK) {
            return rc;
        }
        uint32_t expected = (uint32_t)(((uint64_t)file_size + v->cluster_bytes - 1u) / v->cluster_bytes);
        if (num_clusters < expected) {
            free(clusters);
            return EF_ERR_CORRUPT;
        }
    }

    char tmp_path[PATH_MAX];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", host_dest, (int)getpid());
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
        free(clusters);
        return EF_ERR_INVAL;
    }

    int out_fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0) {
        free(clusters);
        return EF_ERR_IO;
    }

    uint32_t remaining = file_size;
    uint32_t idx = 0;
    uint8_t *read_buf = (uint8_t *)alloc_aligned_zero(IO_CHUNK_BYTES);
    if (!read_buf) {
        close(out_fd);
        unlink(tmp_path);
        free(clusters);
        return EF_ERR_IO;
    }

    uint32_t max_run_clusters = IO_CHUNK_BYTES / v->cluster_bytes;
    if (max_run_clusters == 0) {
        max_run_clusters = 1u;
    }

    while (remaining > 0 && idx < num_clusters) {
        uint32_t run = 1u;
        while (idx + run < num_clusters &&
               run < max_run_clusters &&
               clusters[idx + run] == clusters[idx] + run &&
               (uint64_t)run * v->cluster_bytes < remaining) {
            run++;
        }
        size_t disk_bytes = (size_t)run * v->cluster_bytes;
        int rc = raw_read(v, cluster_byte_offset(v, clusters[idx]), read_buf, disk_bytes);
        if (rc != EF_OK) {
            free(read_buf);
            close(out_fd);
            unlink(tmp_path);
            free(clusters);
            return rc;
        }
        size_t to_write = disk_bytes < remaining ? disk_bytes : (size_t)remaining;
        size_t written = 0;
        while (written < to_write) {
            ssize_t w = write(out_fd, read_buf + written, to_write - written);
            if (w < 0) {
                if (errno == EINTR) {
                    continue;
                }
                free(read_buf);
                close(out_fd);
                unlink(tmp_path);
                free(clusters);
                return EF_ERR_IO;
            }
            written += (size_t)w;
        }
        remaining -= (uint32_t)to_write;
        idx += run;
    }

    free(read_buf);
    free(clusters);

    if (remaining != 0 || fsync(out_fd) != 0 || close(out_fd) != 0) {
        unlink(tmp_path);
        return EF_ERR_IO;
    }
    if (rename(tmp_path, host_dest) != 0) {
        unlink(tmp_path);
        return EF_ERR_IO;
    }
    return EF_OK;
}

typedef struct {
    const char **patterns;
    int num_patterns;
    uint32_t visited[MAX_TREE_DEPTH + 1u];
} WalkCtx;

static bool matches_excludes(const WalkCtx *ctx, const char *name, const char *rel_subpath) {
    for (int i = 0; i < ctx->num_patterns; ++i) {
        const char *pat = ctx->patterns[i];
        if (fnmatch(pat, name, 0) == 0 || (rel_subpath[0] && fnmatch(pat, rel_subpath, 0) == 0)) {
            return true;
        }
    }
    return false;
}

static int extract_dir_recursive(EspFat *v, uint32_t dir_clus, bool is_root,
                                 const char *host_dir, const char *rel_prefix,
                                 unsigned depth, WalkCtx *ctx) {
    if (depth > MAX_TREE_DEPTH) {
        return EF_ERR_CORRUPT;
    }
    for (unsigned i = 0; i < depth; ++i) {
        if (ctx->visited[i] == dir_clus) {
            return EF_ERR_CORRUPT;
        }
    }
    ctx->visited[depth] = dir_clus;

    if (host_mkdir_p(host_dir) != 0) {
        return EF_ERR_IO;
    }

    DirBuffer db;
    int rc = dirbuf_load(v, dir_clus, is_root, &db);
    if (rc != EF_OK) {
        return rc;
    }
    DirItem *items = NULL;
    size_t count = 0;
    rc = dirbuf_list(&db, &items, &count);
    dirbuf_free(&db);
    if (rc != EF_OK) {
        return rc;
    }

    for (size_t i = 0; i < count; ++i) {
        const char *nm = items[i].name;
        if (strcmp(nm, ".") == 0 || strcmp(nm, "..") == 0) {
            continue;
        }
        if (!valid_component_name(nm, strlen(nm))) {
            free(items);
            return EF_ERR_CORRUPT;
        }
        char sub_rel[PATH_MAX];
        if (rel_prefix[0]) {
            snprintf(sub_rel, sizeof(sub_rel), "%s/%s", rel_prefix, nm);
        } else {
            snprintf(sub_rel, sizeof(sub_rel), "%s", nm);
        }
        if (matches_excludes(ctx, nm, sub_rel)) {
            continue;
        }
        char host_child[PATH_MAX];
        int n = snprintf(host_child, sizeof(host_child), "%s/%s", host_dir, nm);
        if (n <= 0 || (size_t)n >= sizeof(host_child)) {
            free(items);
            return EF_ERR_INVAL;
        }
        if (items[i].attr & ATTR_DIRECTORY) {
            if (!valid_cluster(v, items[i].first_cluster)) {
                free(items);
                return EF_ERR_CORRUPT;
            }
            rc = extract_dir_recursive(v, items[i].first_cluster, false,
                                       host_child, sub_rel, depth + 1u, ctx);
        } else {
            rc = extract_file_to_host(v, items[i].first_cluster, items[i].size, host_child);
        }
        if (rc != EF_OK) {
            free(items);
            return rc;
        }
    }
    free(items);
    return EF_OK;
}

static int write_host_file_clusters(EspFat *v, int src_fd, uint32_t file_size, uint32_t *out_first_cluster) {
    *out_first_cluster = 0u;
    if (file_size == 0) {
        return EF_OK;
    }

    uint32_t needed = (uint32_t)(((uint64_t)file_size + v->cluster_bytes - 1u) / v->cluster_bytes);
    uint32_t *clusters = NULL;
    int rc = alloc_clusters(v, needed, &clusters);
    if (rc != EF_OK) {
        return rc;
    }

    uint8_t *write_buf = (uint8_t *)alloc_aligned_zero(IO_CHUNK_BYTES);
    if (!write_buf) {
        free_chain(v, clusters[0]);
        free(clusters);
        return EF_ERR_IO;
    }

    uint32_t max_run_clusters = IO_CHUNK_BYTES / v->cluster_bytes;
    if (max_run_clusters == 0) {
        max_run_clusters = 1u;
    }

    uint32_t remaining = file_size;
    uint32_t idx = 0;
    off_t src_off = 0;

    while (idx < needed) {
        uint32_t run = 1u;
        while (idx + run < needed &&
               run < max_run_clusters &&
               clusters[idx + run] == clusters[idx] + run) {
            run++;
        }
        size_t disk_bytes = (size_t)run * v->cluster_bytes;
        size_t to_read = disk_bytes < remaining ? disk_bytes : (size_t)remaining;
        if (to_read < disk_bytes) {
            memset(write_buf + to_read, 0, disk_bytes - to_read);
        }

        size_t got = 0;
        while (got < to_read) {
            ssize_t r = pread(src_fd, write_buf + got, to_read - got, src_off + (off_t)got);
            if (r < 0) {
                if (errno == EINTR) {
                    continue;
                }
                free(write_buf);
                free_chain(v, clusters[0]);
                free(clusters);
                return EF_ERR_IO;
            }
            if (r == 0) {
                free(write_buf);
                free_chain(v, clusters[0]);
                free(clusters);
                return EF_ERR_IO;
            }
            got += (size_t)r;
        }

        rc = raw_write(v, cluster_byte_offset(v, clusters[idx]), write_buf, disk_bytes);
        if (rc != EF_OK) {
            free(write_buf);
            free_chain(v, clusters[0]);
            free(clusters);
            return rc;
        }

        src_off += (off_t)to_read;
        remaining -= (uint32_t)to_read;
        idx += run;
    }

    free(write_buf);
    *out_first_cluster = clusters[0];
    free(clusters);
    return EF_OK;
}

static int free_dir_contents_recursive(EspFat *v, uint32_t dir_clus, bool recursive,
                                       unsigned depth, uint32_t visited[MAX_TREE_DEPTH + 1u]) {
    if (depth > MAX_TREE_DEPTH || !valid_cluster(v, dir_clus)) {
        return EF_ERR_CORRUPT;
    }
    for (unsigned i = 0; i < depth; ++i) {
        if (visited[i] == dir_clus) {
            return EF_ERR_CORRUPT;
        }
    }
    visited[depth] = dir_clus;

    DirBuffer db;
    int rc = dirbuf_load(v, dir_clus, false, &db);
    if (rc != EF_OK) {
        return rc;
    }
    DirItem *items = NULL;
    size_t count = 0;
    rc = dirbuf_list(&db, &items, &count);
    dirbuf_free(&db);
    if (rc != EF_OK) {
        return rc;
    }

    for (size_t i = 0; i < count; ++i) {
        if (strcmp(items[i].name, ".") == 0 || strcmp(items[i].name, "..") == 0) {
            continue;
        }
        if (!recursive) {
            free(items);
            return EF_ERR_NOTEMPTY;
        }
        if (items[i].attr & ATTR_DIRECTORY) {
            rc = free_dir_contents_recursive(v, items[i].first_cluster, true, depth + 1u, visited);
            if (rc != EF_OK) {
                free(items);
                return rc;
            }
            rc = free_chain(v, items[i].first_cluster);
        } else if (items[i].first_cluster != 0) {
            rc = free_chain(v, items[i].first_cluster);
        }
        if (rc != EF_OK) {
            free(items);
            return rc;
        }
    }
    free(items);
    return EF_OK;
}

/* ---- CLI commands -------------------------------------------------------------------------------------------- */

static int cmd_info(int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "usage: piano-esp-fat info <dev>\n");
        return 2;
    }
    EspFat v;
    int rc = esp_open(&v, argv[0], false);
    if (rc != EF_OK) {
        fprintf(stderr, "piano-esp-fat: %s is not a valid FAT32 volume (%d)\n", argv[0], rc);
        return 1;
    }
    uint32_t free_clus = 0;
    count_free_clusters(&v, &free_clus, NULL);
    ResolvedNode node;
    bool has_unixnu = (resolve_path(&v, "EFI/UniXNU", &node) == EF_OK && (node.attr & ATTR_DIRECTORY) != 0);
    uint64_t free_bytes = (uint64_t)free_clus * v.cluster_bytes;
    uint64_t total_bytes = (uint64_t)v.cluster_count * v.cluster_bytes;
    printf("{\"sector_bytes\": %u, \"cluster_bytes\": %u, \"free_bytes\": %" PRIu64
           ", \"total_bytes\": %" PRIu64 ", \"has_unixnu\": %s}\n",
           v.sector_bytes, v.cluster_bytes, free_bytes, total_bytes, has_unixnu ? "true" : "false");
    esp_close(&v);
    return 0;
}

static int cmd_exists(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: piano-esp-fat exists <dev> <rel_path>\n");
        return 2;
    }
    EspFat v;
    int rc = esp_open(&v, argv[0], false);
    if (rc != EF_OK) {
        return 2;
    }
    ResolvedNode node;
    rc = resolve_path(&v, argv[1], &node);
    esp_close(&v);
    return (rc == EF_OK) ? 0 : 1;
}

static int cmd_get(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: piano-esp-fat get <dev> <rel_path> <host_dest>\n");
        return 2;
    }
    EspFat v;
    int rc = esp_open(&v, argv[0], false);
    if (rc != EF_OK) {
        fprintf(stderr, "piano-esp-fat: open %s failed (%d)\n", argv[0], rc);
        return 1;
    }
    ResolvedNode node;
    rc = resolve_path(&v, argv[1], &node);
    if (rc != EF_OK) {
        esp_close(&v);
        fprintf(stderr, "piano-esp-fat: %s not found (%d)\n", argv[1], rc);
        return 1;
    }
    if (node.attr & ATTR_DIRECTORY) {
        esp_close(&v);
        fprintf(stderr, "piano-esp-fat: %s is a directory\n", argv[1]);
        return 1;
    }
    rc = extract_file_to_host(&v, node.first_cluster, node.size, argv[2]);
    esp_close(&v);
    if (rc != EF_OK) {
        fprintf(stderr, "piano-esp-fat: get %s -> %s failed (%d)\n", argv[1], argv[2], rc);
        return 1;
    }
    return 0;
}

static int cmd_extract(int argc, char **argv) {
    bool if_exists = false;
    const char *excludes[32];
    int num_excludes = 0;
    const char *pos[3];
    int num_pos = 0;

    for (int i = 0; i < argc; ++i) {
        if (strcmp(argv[i], "--if-exists") == 0) {
            if_exists = true;
        } else if (strcmp(argv[i], "--exclude") == 0 && i + 1 < argc) {
            if (num_excludes >= 32) {
                fprintf(stderr, "piano-esp-fat: too many --exclude arguments\n");
                return 2;
            }
            excludes[num_excludes++] = argv[++i];
        } else if (strncmp(argv[i], "--exclude=", 10) == 0) {
            if (num_excludes >= 32) {
                fprintf(stderr, "piano-esp-fat: too many --exclude arguments\n");
                return 2;
            }
            excludes[num_excludes++] = argv[i] + 10;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "piano-esp-fat: unknown option %s\n", argv[i]);
            return 2;
        } else {
            if (num_pos >= 3) {
                fprintf(stderr, "usage: piano-esp-fat extract [--if-exists] [--exclude PAT]... <dev> <rel_dir> <host_dest_dir>\n");
                return 2;
            }
            pos[num_pos++] = argv[i];
        }
    }
    if (num_pos != 3) {
        fprintf(stderr, "usage: piano-esp-fat extract [--if-exists] [--exclude PAT]... <dev> <rel_dir> <host_dest_dir>\n");
        return 2;
    }

    EspFat v;
    int rc = esp_open(&v, pos[0], false);
    if (rc != EF_OK) {
        fprintf(stderr, "piano-esp-fat: open %s failed (%d)\n", pos[0], rc);
        return 1;
    }
    ResolvedNode node;
    rc = resolve_path(&v, pos[1], &node);
    if (rc == EF_ERR_NOT_FOUND && if_exists) {
        esp_close(&v);
        return 0;
    }
    if (rc != EF_OK) {
        esp_close(&v);
        fprintf(stderr, "piano-esp-fat: %s not found (%d)\n", pos[1], rc);
        return 1;
    }
    if (!(node.attr & ATTR_DIRECTORY)) {
        esp_close(&v);
        fprintf(stderr, "piano-esp-fat: %s is not a directory\n", pos[1]);
        return 1;
    }

    WalkCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.patterns = excludes;
    ctx.num_patterns = num_excludes;

    rc = extract_dir_recursive(&v, node.first_cluster, node.is_root, pos[2], "", 0u, &ctx);
    esp_close(&v);
    if (rc != EF_OK) {
        fprintf(stderr, "piano-esp-fat: extract %s -> %s failed (%d)\n", pos[1], pos[2], rc);
        return 1;
    }
    return 0;
}

/* The entry ITEM gets other contents: the boot menu is replaced this way from the running macOS, and the tablet must start whenever the
 * power goes. First the new chain is in the FAT, then one write of the entry's directory cluster leads to it, and only then the old
 * chain is free (the caller flushes that). At no point is the name gone or leads to clusters the FAT calls free. */
static int repoint_entry(EspFat *v, DirBuffer *db, const DirItem *item, uint32_t first_cluster, uint32_t size) {
    int rc = esp_flush(v);
    if (rc != EF_OK) {
        return rc;
    }
    uint8_t *slot = db->buf + (size_t)item->sfn_slot * 32u;
    uint16_t ddate = 0, dtime = 0;
    fat_dos_now(&ddate, &dtime);
    slot[11] = ATTR_ARCHIVE;
    wr16(slot + 18, ddate);
    wr16(slot + 20, (uint16_t)((first_cluster >> 16u) & 0x0FFFu));
    wr16(slot + 22, dtime);
    wr16(slot + 24, ddate);
    wr16(slot + 26, (uint16_t)(first_cluster & 0xFFFFu));
    wr32(slot + 28, size);
    rc = dirbuf_write_slot_range(v, db, item->sfn_slot, item->sfn_slot);
    if (rc != EF_OK) {
        return rc;
    }
    if (fsync(v->fd) != 0) {
        return EF_ERR_IO;
    }
    return free_chain(v, item->first_cluster);
}

static int cmd_put(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: piano-esp-fat put <dev> <host_src> <rel_path>\n");
        return 2;
    }
    int src_fd = open(argv[1], O_RDONLY);
    if (src_fd < 0) {
        fprintf(stderr, "piano-esp-fat: cannot open %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    struct stat st;
    if (fstat(src_fd, &st) != 0 || !S_ISREG(st.st_mode) || (uint64_t)st.st_size > 0xFFFFFFFFULL) {
        close(src_fd);
        fprintf(stderr, "piano-esp-fat: %s must be a regular file < 4 GiB\n", argv[1]);
        return 1;
    }
    uint32_t file_size = (uint32_t)st.st_size;

    EspFat v;
    int rc = esp_open(&v, argv[0], true);
    if (rc != EF_OK) {
        close(src_fd);
        fprintf(stderr, "piano-esp-fat: open %s rw failed (%d)\n", argv[0], rc);
        return 1;
    }

    uint32_t parent_clus = 0;
    bool parent_is_root = false;
    char leaf_name[LFN_MAX_CHARS + 1u];
    rc = ensure_parent_dirs(&v, argv[2], &parent_clus, &parent_is_root, leaf_name);
    if (rc != EF_OK) {
        close(src_fd);
        esp_close(&v);
        fprintf(stderr, "piano-esp-fat: invalid destination path %s (%d)\n", argv[2], rc);
        return 1;
    }

    DirBuffer pdb;
    rc = dirbuf_load(&v, parent_clus, parent_is_root, &pdb);
    if (rc != EF_OK) {
        close(src_fd);
        esp_close(&v);
        return 1;
    }

    DirItem existing;
    bool had_existing = (dirbuf_find_item(&pdb, leaf_name, strlen(leaf_name), &existing) == EF_OK);
    if (had_existing && (existing.attr & ATTR_DIRECTORY)) {
        dirbuf_free(&pdb);
        close(src_fd);
        esp_close(&v);
        fprintf(stderr, "piano-esp-fat: %s already exists as a directory\n", argv[2]);
        return 1;
    }

    uint32_t free_clus = 0;
    count_free_clusters(&v, &free_clus, NULL);
    uint32_t needed_clus = file_size ? (uint32_t)(((uint64_t)file_size + v.cluster_bytes - 1u) / v.cluster_bytes) : 0u;
    bool pre_freed_old = false;

    /* Prefer copy-on-write; only pre-free old clusters if volume lacks room for two copies simultaneously. */
    if (needed_clus > free_clus && had_existing && existing.first_cluster != 0) {
        for (uint32_t s = existing.first_slot; s <= existing.sfn_slot; ++s) {
            pdb.buf[(size_t)s * 32u] = 0xE5u;
        }
        rc = dirbuf_write_slot_range(&v, &pdb, existing.first_slot, existing.sfn_slot);
        if (rc == EF_OK) {
            rc = free_chain(&v, existing.first_cluster);
        }
        if (rc != EF_OK) {
            dirbuf_free(&pdb);
            close(src_fd);
            esp_close(&v);
            return 1;
        }
        pre_freed_old = true;
    }

    uint32_t new_first_cluster = 0;
    rc = write_host_file_clusters(&v, src_fd, file_size, &new_first_cluster);
    close(src_fd);
    if (rc != EF_OK) {
        dirbuf_free(&pdb);
        esp_close(&v);
        fprintf(stderr, "piano-esp-fat: write %s failed (%d)\n", argv[2], rc);
        return 1;
    }

    if (had_existing && !pre_freed_old && strcmp(existing.name, leaf_name) == 0) {
        rc = repoint_entry(&v, &pdb, &existing, new_first_cluster, file_size);
        dirbuf_free(&pdb);
        if (rc == EF_OK) {
            rc = esp_flush(&v);
        }
        esp_close(&v);
        if (rc != EF_OK) {
            fprintf(stderr, "piano-esp-fat: replacing %s failed (%d)\n", argv[2], rc);
            return 1;
        }
        return 0;
    }

    if (had_existing && !pre_freed_old) {
        for (uint32_t s = existing.first_slot; s <= existing.sfn_slot; ++s) {
            pdb.buf[(size_t)s * 32u] = 0xE5u;
        }
        rc = dirbuf_write_slot_range(&v, &pdb, existing.first_slot, existing.sfn_slot);
        if (rc != EF_OK) {
            free_chain(&v, new_first_cluster);
            dirbuf_free(&pdb);
            esp_close(&v);
            return 1;
        }
        if (existing.first_cluster != 0) {
            rc = free_chain(&v, existing.first_cluster);
            if (rc != EF_OK) {
                dirbuf_free(&pdb);
                esp_close(&v);
                return 1;
            }
        }
    }

    rc = dirbuf_insert_entry(&v, &pdb, leaf_name, ATTR_ARCHIVE, new_first_cluster, file_size);
    dirbuf_free(&pdb);
    if (rc != EF_OK) {
        esp_close(&v);
        fprintf(stderr, "piano-esp-fat: directory update for %s failed (%d)\n", argv[2], rc);
        return 1;
    }

    rc = esp_flush(&v);
    esp_close(&v);
    if (rc != EF_OK) {
        fprintf(stderr, "piano-esp-fat: flush %s failed (%d)\n", argv[0], rc);
        return 1;
    }
    return 0;
}

/* rm --recursive --keep NAME: everything in NODE but its entry NAME. *OUT_KEPT is false, and nothing is changed, when there is no
 * such entry: the whole directory is the caller's to remove. The entries go in one write, before the FAT, as in cmd_rm. */
static int empty_dir_except(EspFat *v, const ResolvedNode *node, const char *keep, bool *out_kept) {
    *out_kept = false;
    DirBuffer db;
    int rc = dirbuf_load(v, node->first_cluster, false, &db);
    if (rc != EF_OK) {
        return rc;
    }
    DirItem *items = NULL;
    size_t count = 0;
    rc = dirbuf_list(&db, &items, &count);
    if (rc != EF_OK) {
        dirbuf_free(&db);
        return rc;
    }
    for (size_t i = 0; i < count; ++i) {
        if (strcasecmp_ascii(items[i].name, keep) == 0) {
            *out_kept = true;
        }
    }
    uint32_t first = UINT32_MAX;
    uint32_t last = 0;
    for (size_t i = 0; *out_kept && rc == EF_OK && i < count; ++i) {
        const DirItem *it = &items[i];
        if (strcmp(it->name, ".") == 0 || strcmp(it->name, "..") == 0 || strcasecmp_ascii(it->name, keep) == 0) {
            continue;
        }
        if (it->attr & ATTR_DIRECTORY) {
            uint32_t visited[MAX_TREE_DEPTH + 1u];
            memset(visited, 0, sizeof(visited));
            rc = free_dir_contents_recursive(v, it->first_cluster, true, 0u, visited);
        }
        if (rc == EF_OK && it->first_cluster != 0) {
            rc = free_chain(v, it->first_cluster);
        }
        for (uint32_t s = it->first_slot; s <= it->sfn_slot; ++s) {
            db.buf[(size_t)s * 32u] = 0xE5u;
        }
        first = it->first_slot < first ? it->first_slot : first;
        last = it->sfn_slot > last ? it->sfn_slot : last;
    }
    if (rc == EF_OK && first != UINT32_MAX) {
        rc = dirbuf_write_slot_range(v, &db, first, last);
    }
    free(items);
    dirbuf_free(&db);
    return rc;
}

static int cmd_rm(int argc, char **argv) {
    bool recursive = false;
    const char *keep = NULL;
    const char *pos[2];
    int num_pos = 0;

    for (int i = 0; i < argc; ++i) {
        if (strcmp(argv[i], "--recursive") == 0 || strcmp(argv[i], "-r") == 0) {
            recursive = true;
        } else if (strcmp(argv[i], "--keep") == 0 && i + 1 < argc) {
            keep = argv[++i];
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "piano-esp-fat: unknown option %s\n", argv[i]);
            return 2;
        } else {
            if (num_pos >= 2) {
                fprintf(stderr, "usage: piano-esp-fat rm [--recursive] <dev> <rel_path>\n");
                return 2;
            }
            pos[num_pos++] = argv[i];
        }
    }
    if (num_pos != 2 || (keep && !recursive)) {
        fprintf(stderr, "usage: piano-esp-fat rm [--recursive [--keep NAME]] <dev> <rel_path>\n");
        return 2;
    }

    EspFat v;
    int rc = esp_open(&v, pos[0], true);
    if (rc != EF_OK) {
        fprintf(stderr, "piano-esp-fat: open %s rw failed (%d)\n", pos[0], rc);
        return 1;
    }

    ResolvedNode node;
    rc = resolve_path(&v, pos[1], &node);
    if (rc == EF_ERR_NOT_FOUND) {
        esp_close(&v);
        return 0;
    }
    if (rc != EF_OK || node.is_root) {
        esp_close(&v);
        fprintf(stderr, "piano-esp-fat: cannot remove %s (%d)\n", pos[1], rc);
        return 1;
    }

    if (keep && (node.attr & ATTR_DIRECTORY)) {
        bool kept = false;
        rc = empty_dir_except(&v, &node, keep, &kept);
        if (rc == EF_OK && kept) {
            rc = esp_flush(&v);
        }
        if (rc != EF_OK || kept) {
            esp_close(&v);
            if (rc != EF_OK) {
                fprintf(stderr, "piano-esp-fat: emptying %s but for %s failed (%d)\n", pos[1], keep, rc);
            }
            return rc == EF_OK ? 0 : 1;
        }
    }

    if (node.attr & ATTR_DIRECTORY) {
        uint32_t visited[MAX_TREE_DEPTH + 1u];
        memset(visited, 0, sizeof(visited));
        rc = free_dir_contents_recursive(&v, node.first_cluster, recursive, 0u, visited);
        if (rc != EF_OK) {
            esp_close(&v);
            fprintf(stderr, "piano-esp-fat: remove directory %s failed (%d)\n", pos[1], rc);
            return 1;
        }
        rc = free_chain(&v, node.first_cluster);
        if (rc != EF_OK) {
            esp_close(&v);
            return 1;
        }
    } else if (node.first_cluster != 0) {
        rc = free_chain(&v, node.first_cluster);
        if (rc != EF_OK) {
            esp_close(&v);
            return 1;
        }
    }

    DirBuffer pdb;
    rc = dirbuf_load(&v, node.parent_cluster, node.parent_is_root, &pdb);
    if (rc != EF_OK) {
        esp_close(&v);
        return 1;
    }
    for (uint32_t s = node.first_slot; s <= node.sfn_slot; ++s) {
        pdb.buf[(size_t)s * 32u] = 0xE5u;
    }
    rc = dirbuf_write_slot_range(&v, &pdb, node.first_slot, node.sfn_slot);
    dirbuf_free(&pdb);
    if (rc != EF_OK) {
        esp_close(&v);
        return 1;
    }

    rc = esp_flush(&v);
    esp_close(&v);
    if (rc != EF_OK) {
        fprintf(stderr, "piano-esp-fat: flush %s failed (%d)\n", pos[0], rc);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr,
                "usage: piano-esp-fat <info|exists|get|extract|put|rm> <dev> ...\n");
        return 2;
    }
    const char *sub = argv[1];
    if (strcmp(sub, "info") == 0) {
        return cmd_info(argc - 2, argv + 2);
    }
    if (strcmp(sub, "exists") == 0) {
        return cmd_exists(argc - 2, argv + 2);
    }
    if (strcmp(sub, "get") == 0) {
        return cmd_get(argc - 2, argv + 2);
    }
    if (strcmp(sub, "extract") == 0) {
        return cmd_extract(argc - 2, argv + 2);
    }
    if (strcmp(sub, "put") == 0) {
        return cmd_put(argc - 2, argv + 2);
    }
    if (strcmp(sub, "rm") == 0) {
        return cmd_rm(argc - 2, argv + 2);
    }
    fprintf(stderr, "piano-esp-fat: unknown command '%s'\n", sub);
    return 2;
}
