// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// piano-fastrpc-import: what a read-only import of a file and its windows cost on the tablet (fastrpc_import.h; docs/drivers/cdsp.md,
// "Read-only imports"). It maps a file read-only, wires it as the CPU side of an inference program does, imports it once, and then
// maps, registers, unregisters and unmaps windows of it. It prints microseconds for each step. No code of ours runs on the DSP, so it
// does not show that the DSP reads the right bytes.
// Usage: piano-fastrpc-import [--window MIB] [--import MIB] [--rounds N] [--held N] [--no-mlock] [FILE]
//   --window  one window, default 520; --import  how much of the file is imported, default one window. The rounds step through it
//   --held    windows that stay mapped and registered meanwhile, default 0 (an inference program holds 1 or 2)
//   FILE      default: a temporary file of random bytes, gone at the end
// Exit: 0 every call answered 0; 1 one did not (it is named); 2 the driver is absent or has no read-only imports.
#include <AEEStdErr.h>
#include <fastrpc_import.h>
#include <remote.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MIB (1024ull * 1024ull)
#define MAX_HELD 8

static double now(void) {return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000.0;}
static int compare(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}
static void show(const char *name, double *us, unsigned n) {
    double sum = 0;
    for (unsigned i = 0; i < n; ++i) sum += us[i];
    qsort(us, n, sizeof *us, compare);
    printf("%-26s min %9.1f   median %9.1f   mean %9.1f   max %9.1f us   (%u rounds)\n", name, us[0], us[n / 2], sum / n,
           us[n - 1], n);
}
static int fail(const char *what, int rc) {
    fprintf(stderr, "piano-fastrpc-import: %s: %s (%d)\n", what, rc > 0 && rc < ELAST ? strerror(rc) : "error", rc);
    return 1;
}
static int makeFile(uint64_t bytes) {
    char path[] = "/tmp/piano-fastrpc-import.XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0) return -1;
    unlink(path);
    static uint8_t block[1 << 20];
    for (uint64_t done = 0; done < bytes; done += sizeof block) {
        arc4random_buf(block, sizeof block);
        if (write(fd, block, sizeof block) != (ssize_t)sizeof block) {close(fd); return -1;}
    }
    return fd;
}
// Map and register one window. Steps: [0] the window, [1] MEM_MAP.
static int attach(int import, const uint8_t *base, uint64_t offset, uint64_t bytes, int *fd, double us[2]) {
    const double t0 = now();
    int rc = fastrpc_window_map(import, offset, bytes, fd, NULL);
    const double t1 = now();
    if (rc) return fail("fastrpc_window_map", rc);
    rc = fastrpc_mmap(CDSP_DOMAIN_ID, *fd, (void *)(uintptr_t)(base + offset), 0, bytes, FASTRPC_MAP_FD);
    us[0] = t1 - t0;
    us[1] = now() - t1;
    return rc ? fail("fastrpc_mmap (MEM_MAP)", rc) : 0;
}
// [0] MEM_UNMAP, [1] the window.
static int detach(const uint8_t *base, uint64_t offset, uint64_t bytes, int fd, double us[2]) {
    const double t0 = now();
    int rc = fastrpc_munmap(CDSP_DOMAIN_ID, fd, (void *)(uintptr_t)(base + offset), bytes);
    const double t1 = now();
    if (rc) return fail("fastrpc_munmap (MEM_UNMAP)", rc);
    rc = fastrpc_window_unmap(fd);
    us[0] = t1 - t0;
    us[1] = now() - t1;
    return rc ? fail("fastrpc_window_unmap", rc) : 0;
}

int main(int argc, char **argv) {
    uint64_t window = 520 * MIB, total = 0;
    unsigned rounds = 100, held = 0;
    int lock = 1;
    const char *path = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--no-mlock")) lock = 0;
        else if (!strcmp(argv[i], "--window") && i + 1 < argc) window = strtoull(argv[++i], NULL, 0) * MIB;
        else if (!strcmp(argv[i], "--import") && i + 1 < argc) total = strtoull(argv[++i], NULL, 0) * MIB;
        else if (!strcmp(argv[i], "--rounds") && i + 1 < argc) rounds = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--held") && i + 1 < argc) held = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (argv[i][0] != '-' && !path) path = argv[i];
        else {
            fprintf(stderr, "usage: piano-fastrpc-import [--window MIB] [--import MIB] [--rounds N] [--held N] [--no-mlock] [FILE]\n");
            return 1;
        }
    }
    if (!total) total = window;
    if (!window || total < window || !rounds || held > MAX_HELD) return fail("arguments", EINVAL);

    const int file = path ? open(path, O_RDONLY) : makeFile(total);
    struct stat st;
    if (file < 0 || fstat(file, &st)) return fail(path ? path : "the temporary file", errno);
    if ((uint64_t)st.st_size < total) return fail("the file is smaller than the import", EFBIG);
    const uint8_t *const base = mmap(NULL, total, PROT_READ, MAP_SHARED, file, 0);
    if (base == MAP_FAILED) return fail("mmap", errno);
    printf("%llu MiB of %s, read-only; windows of %llu MiB, %u held\n", (unsigned long long)(total / MIB),
           path ? path : "a temporary file", (unsigned long long)(window / MIB), held);
    double t = now();
    if (lock && mlock(base, total)) return fail("mlock", errno);
    if (lock) printf("%-26s %.0f us\n", "mlock (the CPU side)", now() - t);

    int import = 0;
    fastrpc_import_info info;
    t = now();
    int rc = fastrpc_import_readonly(base, total, &import, &info);
    if (rc == ENXIO || rc == ENOTTY) {
        fprintf(stderr, "piano-fastrpc-import: %s\n", rc == ENXIO ? "the PianoFastrpc driver is absent"
                                                                 : "this driver has no read-only imports");
        return 2;
    }
    if (rc) return fail("fastrpc_import_readonly", rc);
    printf("%-26s %.0f us   (%u blocks of 2 MiB in one piece, %u tables: %u KiB)\n", "wire + tables + clean", now() - t,
           info.large_blocks, info.tables, info.tables * 4);

    // The first MEM_MAP of a connection also starts its DSP process.
    int fd = 0, kept[MAX_HELD];
    double in[2], out[2];
    if (attach(import, base, 0, window, &fd, in) || detach(base, 0, window, fd, out)) return 1;
    printf("%-26s map %.1f us, MEM_MAP with the start of the DSP process %.0f us, MEM_UNMAP %.1f us, unmap %.1f us\n", "first round",
           in[0], in[1], out[0], out[1]);
    for (unsigned i = 0; i < held; ++i) if (attach(import, base, 0, window, &kept[i], in)) return 1;

    double *const us = calloc(rounds, 4 * sizeof *us);
    if (!us) return fail("calloc", ENOMEM);
    const uint64_t places = (total - window) / window + 1;
    for (unsigned r = 0; r < rounds; ++r) {
        const uint64_t offset = r % places * window;
        if (attach(import, base, offset, window, &fd, in) || detach(base, offset, window, fd, out)) return 1;
        us[r] = in[0];
        us[rounds + r] = in[1];
        us[2 * rounds + r] = out[0];
        us[3 * rounds + r] = out[1];
    }
    show("map", us, rounds);
    show("MEM_MAP", us + rounds, rounds);
    show("MEM_UNMAP", us + 2 * rounds, rounds);
    show("unmap", us + 3 * rounds, rounds);
    for (unsigned i = 0; i < held; ++i) if (detach(base, 0, window, kept[i], out)) return 1;
    t = now();
    if ((rc = fastrpc_import_release(import))) return fail("fastrpc_import_release", rc);
    printf("%-26s %.0f us\n", "unwire", now() - t);
    return 0;
}
