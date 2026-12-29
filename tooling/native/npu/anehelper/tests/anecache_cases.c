// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host cases for the persistent cache module (anecache.c): atomic store, warm load, corruption and truncation, version
// and key mismatch, the size bound's oldest-use eviction, and stale version folders. Usage: anecache_cases ROOT.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../anecache.h"

static int fails;
#define CHECK(cond, what) do { if (!(cond)) { fprintf(stderr, "FAIL: %s\n", what); fails++; } } while (0)

static void pattern(unsigned char *b, size_t n, unsigned seed)
{
    for (size_t i = 0; i < n; i++) b[i] = (unsigned char)(seed * 31u + i * 7u + (i >> 8));
}
static int count_files(const char *root, char *first, size_t flen)
{
    int n = 0;
    DIR *d = opendir(root);
    if (!d) return 0;
    for (struct dirent *v; (v = readdir(d));) {
        if (v->d_name[0] == '.') continue;
        char vdir[1200];
        struct stat st;
        if (snprintf(vdir, sizeof vdir, "%s/%s", root, v->d_name) >= (int)sizeof vdir || stat(vdir, &st) || !S_ISDIR(st.st_mode)) continue;
        DIR *sub = opendir(vdir);
        if (!sub) continue;
        for (struct dirent *e; (e = readdir(sub));) {
            if (e->d_name[0] == '.') continue;
            if (first && !n) snprintf(first, flen, "%s/%s", vdir, e->d_name);
            n++;
        }
        closedir(sub);
    }
    closedir(d);
    return n;
}

static int count_suffix(const char *root, const char *suffix)
{
    int n = 0;
    char path[1600];
    DIR *d = opendir(root);
    if (!d) return 0;
    for (struct dirent *v; (v = readdir(d));) {
        if (v->d_name[0] == '.') continue;
        if (snprintf(path, sizeof path, "%s/%s", root, v->d_name) >= (int)sizeof path) continue;
        DIR *sub = opendir(path);
        if (!sub) continue;
        for (struct dirent *e; (e = readdir(sub));) {
            const size_t el = strlen(e->d_name), sl = strlen(suffix);
            if (el >= sl && !strcmp(e->d_name + el - sl, suffix)) n++;
        }
        closedir(sub);
    }
    closedir(d);
    return n;
}

static void flip(const char *path, off_t at, int truncate_to)
{
    if (truncate_to >= 0) {
        const int fd = open(path, O_WRONLY);
        if (fd >= 0) { (void)ftruncate(fd, truncate_to); close(fd); }
        return;
    }
    const int fd = open(path, O_RDWR);
    if (fd >= 0) {
        unsigned char c = 0;
        if (pread(fd, &c, 1, at) == 1) { c ^= 0x40; (void)pwrite(fd, &c, 1, at); }
        close(fd);
    }
}

int main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "usage: anecache_cases ROOT\n"); return 2; }
    char root[1100], path[1600];
    snprintf(root, sizeof root, "%s/cache", argv[1]);
    unsigned char key[32], key2[32], payload[4096], got[4096];
    pattern((unsigned char *)key, 32, 1);
    acache_sha256("second key", 10, key2);
    pattern(payload, sizeof payload, 9);

    ACConfig a = {.root = root, .version = "version-one", .limit = 1 << 20};
    CHECK(acache_maint(&a) == 0, "maintenance makes the root and version folders");
    size_t len = 12345;
    CHECK(acache_load(&a, "graph", key, &len) == NULL && len == 0, "a cold miss is NULL");
    CHECK(acache_store(&a, "graph", key, payload, sizeof payload) == 0, "cold store");
    CHECK(count_files(root, path, sizeof path) == 1, "one entry after the cold store");
    CHECK(strstr(path, "/graph-") != NULL && strstr(path, ".bin") != NULL, "entry is <kind>-<digest>.bin");
    CHECK(count_suffix(root, ".new") == 0, "no temporary file is left after the rename");
    char *hit = acache_load(&a, "graph", key, &len);
    CHECK(hit && len == sizeof payload && !memcmp(hit, payload, sizeof payload), "warm load returns the payload");
    free(hit);
    hit = acache_load(&a, "graph", key, &len);
    CHECK(hit && len == sizeof payload && !memcmp(hit, payload, sizeof payload), "a second warm load too");
    free(hit);

    // corrupt payload: checksum mismatch -> miss, entry removed, store replaces it
    flip(path, 160, -1);
    hit = acache_load(&a, "graph", key, &len);
    CHECK(hit == NULL, "a flipped payload byte is a miss");
    CHECK(count_files(root, NULL, 0) == 0, "a corrupt entry is removed");
    CHECK(acache_store(&a, "graph", key, payload, sizeof payload) == 0, "store after corruption");
    hit = acache_load(&a, "graph", key, &len);
    CHECK(hit && !memcmp(hit, payload, sizeof payload), "the rebuilt entry is valid");
    free(hit);
    // truncated entry
    CHECK(count_files(root, path, sizeof path) == 1, "entry path for truncation");
    flip(path, 0, 50);
    hit = acache_load(&a, "graph", key, &len);
    CHECK(hit == NULL, "a truncated entry is a miss");
    CHECK(acache_store(&a, "graph", key, payload, sizeof payload) == 0, "store after truncation");
    hit = acache_load(&a, "graph", key, &len);
    CHECK(hit && len == sizeof payload && !memcmp(hit, payload, sizeof payload), "the entry after truncation is rebuilt");
    free(hit);

    // another key: mismatch; both keys can coexist when the bound allows
    CHECK(acache_load(&a, "graph", key2, &len) == NULL, "another digest is a miss");
    pattern(got, sizeof got, 4);
    CHECK(acache_store(&a, "graph", key2, got, sizeof got) == 0, "store the second digest");
    hit = acache_load(&a, "graph", key, &len);
    CHECK(hit && !memcmp(hit, payload, sizeof payload), "the first digest still loads");
    free(hit);
    hit = acache_load(&a, "graph", key2, &len);
    CHECK(hit && !memcmp(hit, got, sizeof got), "the second digest loads");
    free(hit);

    // version mismatch: another version does not read the old entries, and maintenance drops the old version folder
    ACConfig b = {.root = root, .version = "version-two", .limit = 1 << 20};
    CHECK(acache_load(&b, "graph", key, &len) == NULL, "another version is a miss");
    CHECK(acache_store(&b, "graph", key, payload, sizeof payload) == 0, "store in the new version");
    CHECK(count_files(root, NULL, 0) == 1, "the old version's entries are gone");
    hit = acache_load(&b, "graph", key, &len);
    CHECK(hit && !memcmp(hit, payload, sizeof payload), "the new version loads its own entry");
    free(hit);
    CHECK(acache_load(&a, "graph", key, &len) == NULL, "the old version no longer reads a cache");
    // an unknown old version folder is removed too
    char old[1400];
    snprintf(old, sizeof old, "%s/%s", root, "0123456789abcdef0123456789abcdef");
    mkdir(old, 0700);
    snprintf(path, sizeof path, "%s/leftover", old);
    FILE *f = fopen(path, "w");
    if (f) fclose(f);
    CHECK(acache_maint(&b) == 0, "maintenance with a stale version folder");
    CHECK(access(old, F_OK) && access(path, F_OK), "the stale version folder and its files are gone");
    CHECK(count_files(root, NULL, 0) == 1, "the current version's entry stays");

    // the size bound: oldest use first out; a hit counts as use
    ACConfig c = {.root = root, .version = "version-three", .limit = 1 << 20};
    unsigned char p3[1024], k3[32], k4[32], k5[32];
    pattern(p3, sizeof p3, 7);
    acache_sha256("k3", 2, k3); acache_sha256("k4", 2, k4); acache_sha256("k5", 2, k5);
    CHECK(acache_store(&c, "dsp", k3, p3, sizeof p3) == 0, "store the first bounded entry");
    CHECK(count_files(root, path, sizeof path) == 1, "bounded entry path");
    struct stat st;
    CHECK(stat(path, &st) == 0, "stat the entry");
    usleep(25000);
    CHECK(acache_store(&c, "dsp", k4, p3, sizeof p3) == 0, "store the second bounded entry");
    c.limit = (uint64_t)st.st_size * 2;                     // room for two entries, not three
    usleep(25000);
    hit = acache_load(&c, "dsp", k3, &len);             // use k3 after k4 was written
    CHECK(hit && !memcmp(hit, p3, sizeof p3), "load k3 to make it the recent one");
    free(hit);
    usleep(25000);
    CHECK(acache_store(&c, "dsp", k5, p3, sizeof p3) == 0, "store a third bounded entry");
    CHECK(count_files(root, NULL, 0) == 2, "the bound leaves two entries");
    CHECK(acache_load(&c, "dsp", k3, &len) != NULL, "the recently used first entry stays");
    CHECK(acache_load(&c, "dsp", k4, &len) == NULL, "the oldest entry is evicted");
    CHECK(acache_load(&c, "dsp", k5, &len) != NULL, "the newest entry stays");

    // a payload over the bound is not stored
    ACConfig d = {.root = root, .version = "version-four", .limit = 768};
    CHECK(acache_store(&d, "dsp", k3, p3, sizeof p3) == -1, "a payload larger than the bound is refused");
    CHECK(acache_store(&d, "dsp", k3, p3, 512) == 0, "a payload within the small bound");
    CHECK(count_files(root, NULL, 0) == 1, "the small bound keeps the one entry");
    if (!fails) printf("anecache_cases: ok\n");
    return fails ? 1 : 0;
}
