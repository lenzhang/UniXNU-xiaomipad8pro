// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "anecache.h"

#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { kACMagic = 0x48434150, kACFormat = 1 };       // "PACH"
enum { kACHeadBytes = 136 };                           // the header below, written field by field in little endian

typedef struct {
    uint32_t magic, format, header_bytes, kind_len;
    char kind[16];
    uint64_t payload_bytes;
    unsigned char version[32], key[32], sha256[32];
} ACHead;
_Static_assert(sizeof(ACHead) == kACHeadBytes, "the cache header is written whole");

static _Atomic unsigned g_serial;

const char *acache_default_version(void) { return PIANO_ANE_BUILD_VERSION; }

void acache_sha256(const void *data, size_t len, unsigned char out[32])
{
    CC_SHA256(data, (CC_LONG)len, out);
}

void acache_sha256_hex(const unsigned char digest[32], char out[65])
{
    for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", digest[i]);
}

static const char *version_of(const ACConfig *cfg) { return cfg && cfg->version && cfg->version[0] ? cfg->version : PIANO_ANE_BUILD_VERSION; }
static uint64_t limit_of(const ACConfig *cfg) { return cfg && cfg->limit ? cfg->limit : (uint64_t)kACacheDefaultLimit; }

static void version_hash(const ACConfig *cfg, unsigned char out[32])
{
    CC_SHA256_CTX c;
    static const char label[] = "piano-ane-cache 1\0";
    CC_SHA256_Init(&c);
    CC_SHA256_Update(&c, label, sizeof label);
    CC_SHA256_Update(&c, version_of(cfg), (CC_LONG)strlen(version_of(cfg)));
    CC_SHA256_Final(out, &c);
}

static int hex_name(const char *s, int n)
{
    if ((int)strlen(s) != n) return 0;
    for (int i = 0; i < n; i++) if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return 0;
    return 1;
}

// <root>/<first 16 bytes of the version hash in hex>
static int version_dir(const ACConfig *cfg, char *out, size_t len)
{
    if (!cfg || !cfg->root || !cfg->root[0]) return -1;
    unsigned char h[32];
    char hex[33];
    version_hash(cfg, h);
    for (int i = 0; i < 16; i++) snprintf(hex + 2 * i, 3, "%02x", h[i]);
    return snprintf(out, len, "%s/%s", cfg->root, hex) >= (int)len ? -1 : 0;
}

static int entry_path(const ACConfig *cfg, const char *kind, const unsigned char key[32], char *out, size_t len)
{
    if (!kind || !kind[0] || strlen(kind) > 15) return -1;
    for (const char *p = kind; *p; p++) if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_')) return -1;
    char dir[1600], khex[65];
    if (version_dir(cfg, dir, sizeof dir)) return -1;
    acache_sha256_hex(key, khex);
    return snprintf(out, len, "%s/%s-%s.bin", dir, kind, khex) >= (int)len ? -1 : 0;
}

static int make_dir(const char *path)
{
    if (!mkdir(path, 0700) || errno == EEXIST) return 0;
    return -1;
}

static void remove_tree(const char *path, int depth)
{
    struct stat st;
    if (depth > 8 || lstat(path, &st)) return;
    if (!S_ISDIR(st.st_mode)) { unlink(path); return; }
    DIR *d = opendir(path);
    if (d) {
        for (struct dirent *e; (e = readdir(d));) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char child[2048];
            if (snprintf(child, sizeof child, "%s/%s", path, e->d_name) < (int)sizeof child) remove_tree(child, depth + 1);
        }
        closedir(d);
    }
    rmdir(path);
}

typedef struct { char name[180]; uint64_t bytes; struct timespec used; } Entry;

static int by_used(const void *a, const void *b)
{
    const struct timespec p = ((const Entry *)a)->used, q = ((const Entry *)b)->used;
    return p.tv_sec != q.tv_sec ? (p.tv_sec > q.tv_sec) - (p.tv_sec < q.tv_sec) : (p.tv_nsec > q.tv_nsec) - (p.tv_nsec < q.tv_nsec);
}

// Oldest use first out until the version folder holds at most limit bytes; entries that are not <kind>-<64 hex>.bin stay.
static void evict(const char *dir, uint64_t limit)
{
    DIR *d = opendir(dir);
    if (!d) return;
    Entry *all = NULL;
    int n = 0, cap = 0;
    uint64_t sum = 0;
    for (struct dirent *e; (e = readdir(d));) {
        const char *dash = strchr(e->d_name, '-'), *dot = strrchr(e->d_name, '.');
        if (!dash || !dot || strcmp(dot, ".bin") || dot - (dash + 1) != 64 || dash - e->d_name < 1 || dash - e->d_name > 15) continue;
        int hex = 1;
        for (int i = 0; i < 64; i++) hex &= (dash[1 + i] >= '0' && dash[1 + i] <= '9') || (dash[1 + i] >= 'a' && dash[1 + i] <= 'f');
        if (!hex) continue;
        struct stat st;
        char path[2048];
        if (snprintf(path, sizeof path, "%s/%s", dir, e->d_name) >= (int)sizeof path || lstat(path, &st) || !S_ISREG(st.st_mode)) continue;
        if (n == cap) {
            Entry *more = realloc(all, (size_t)(cap ? cap * 2 : 32) * sizeof *more);
            if (!more) break;
            all = more; cap = cap ? cap * 2 : 32;
        }
        Entry *x = &all[n++];
        snprintf(x->name, sizeof x->name, "%s", e->d_name);
        x->bytes = (uint64_t)st.st_size; x->used = st.st_mtimespec;
        sum += x->bytes;
    }
    closedir(d);
    if (sum > limit && n > 1) qsort(all, (size_t)n, sizeof *all, by_used);
    for (int i = 0; sum > limit && i < n; i++) {
        char path[2048];
        if (snprintf(path, sizeof path, "%s/%s", dir, all[i].name) < (int)sizeof path && !unlink(path)) sum -= all[i].bytes <= sum ? all[i].bytes : sum;
    }
    free(all);
}

static void remove_stale_versions(const ACConfig *cfg, const char *keep)
{
    DIR *d = opendir(cfg->root);
    if (!d) return;
    const char *base = strrchr(keep, '/');
    base = base ? base + 1 : keep;
    for (struct dirent *e; (e = readdir(d));) {
        if (!hex_name(e->d_name, 32) || !strcmp(e->d_name, base)) continue;
        char path[2048], child[2048];
        struct stat st;
        if (snprintf(path, sizeof path, "%s/%s", cfg->root, e->d_name) >= (int)sizeof path) continue;
        if (lstat(path, &st) || !S_ISDIR(st.st_mode)) continue;
        DIR *sub = opendir(path);
        if (sub) {
            for (struct dirent *f; (f = readdir(sub));) {
                if (!strcmp(f->d_name, ".") || !strcmp(f->d_name, "..")) continue;
                if (snprintf(child, sizeof child, "%s/%s", path, f->d_name) < (int)sizeof child) remove_tree(child, 1);
            }
            closedir(sub);
        }
        rmdir(path);
    }
    closedir(d);
}

int acache_maint(const ACConfig *cfg)
{
    char dir[1600];
    if (version_dir(cfg, dir, sizeof dir) || make_dir(cfg->root) || make_dir(dir)) return -1;
    remove_stale_versions(cfg, dir);
    // Leftover temporary files of a crashed writer; a writer's process is gone if the pid suffix names no live process.
    DIR *d = opendir(dir);
    if (d) {
        for (struct dirent *e; (e = readdir(d));) {
            const size_t len = strlen(e->d_name);
            if (len < 5 || strcmp(e->d_name + len - 4, ".new")) continue;
            char path[2048];
            struct stat st;
            if (snprintf(path, sizeof path, "%s/%s", dir, e->d_name) >= (int)sizeof path || lstat(path, &st) || !S_ISREG(st.st_mode)) continue;
            if (time(NULL) - st.st_mtimespec.tv_sec > 60) unlink(path);
        }
        closedir(d);
    }
    evict(dir, limit_of(cfg));
    return 0;
}

static int write_all(int fd, const void *data, size_t len)
{
    const char *p = data;
    while (len) {
        const ssize_t k = write(fd, p, len);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return -1;
        p += k; len -= (size_t)k;
    }
    return 0;
}

static int read_all(int fd, void *data, size_t len, off_t from)
{
    char *p = data;
    while (len) {
        const ssize_t k = pread(fd, p, len, from);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return -1;
        p += k; len -= (size_t)k; from += k;
    }
    return 0;
}

int acache_store(const ACConfig *cfg, const char *kind, const unsigned char key[kACacheKeyBytes], const void *payload, size_t len)
{
    char path[2048], part[2100];
    const uint64_t limit = limit_of(cfg);
    if (!payload || len > (size_t)1 << 31 || len > limit || entry_path(cfg, kind, key, path, sizeof path)) return -1;
    if (acache_maint(cfg)) return -1;
    ACHead h = {0};
    h.magic = kACMagic; h.format = kACFormat; h.header_bytes = kACHeadBytes; h.kind_len = (uint32_t)strlen(kind);
    snprintf(h.kind, sizeof h.kind, "%s", kind);
    h.payload_bytes = len;
    version_hash(cfg, h.version);
    memcpy(h.key, key, 32);
    acache_sha256(payload, len, h.sha256);
    if (snprintf(part, sizeof part, "%s.%d.%u.new", path, (int)getpid(), atomic_fetch_add(&g_serial, 1)) >= (int)sizeof part) return -1;
    const int fd = open(part, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    int rc = write_all(fd, &h, sizeof h) || write_all(fd, payload, len);
    if (!rc && fsync(fd)) rc = -1;
    if (close(fd)) rc = -1;
    if (rc || rename(part, path)) { unlink(part); return -1; }
    char dir[1600];
    if (!version_dir(cfg, dir, sizeof dir)) evict(dir, limit);
    return 0;
}

void *acache_load(const ACConfig *cfg, const char *kind, const unsigned char key[kACacheKeyBytes], size_t *len)
{
    char path[2048];
    if (len) *len = 0;
    if (entry_path(cfg, kind, key, path, sizeof path)) return NULL;
    const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    ACHead h;
    void *payload = NULL;
    int ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size >= (off_t)sizeof h && sizeof h == kACHeadBytes;
    if (ok && read_all(fd, &h, sizeof h, 0)) ok = 0;
    unsigned char vh[32];
    version_hash(cfg, vh);
    if (ok && (h.magic != kACMagic || h.format != kACFormat || h.header_bytes != kACHeadBytes || h.kind_len != strlen(kind) ||
               strncmp(h.kind, kind, sizeof h.kind) || h.payload_bytes != (uint64_t)st.st_size - sizeof h || h.payload_bytes > ((uint64_t)1 << 31) ||
               memcmp(h.version, vh, 32) || memcmp(h.key, key, 32))) ok = 0;
    if (ok && !(payload = malloc((size_t)h.payload_bytes + 1))) { close(fd); return NULL; }
    if (ok && read_all(fd, payload, (size_t)h.payload_bytes, (off_t)sizeof h)) ok = 0;
    unsigned char sum[32];
    if (ok) { acache_sha256(payload, (size_t)h.payload_bytes, sum); ok = !memcmp(sum, h.sha256, 32); }
    close(fd);
    if (!ok) { free(payload); unlink(path); return NULL; }
    utimensat(AT_FDCWD, path, NULL, 0);                       // a hit is a use: old entries leave first
    if (len) *len = (size_t)h.payload_bytes;
    return payload;
}
