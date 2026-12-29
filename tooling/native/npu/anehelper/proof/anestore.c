// SPDX-License-Identifier: BSD-2-Clause-Patent
// Naming rule (measured on a Mac and on the tablet's own cache, see the driver notes), R = a daemon's cache root:
//   program cache    R/<build>/ModelAssetsCache/<identity>/<H1>/<H2>/{model.hwx, model.src}   H1 = sha256(text of model.src)
//   compiler input   R/tmp/<identity'>/<H1'>/<H2>/net.plist                                    H1' = sha256(network file path)
// where the network file is the model path itself when it ends in ".espresso.net", else "<model path>/model.espresso.net".
#include "anestore.h"

#include <CommonCrypto/CommonDigest.h>
#include <sys/clonefile.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/kauth.h>

#define AS_UID_NOBODY ((uid_t)-2)

// One open with this thread's identity set to an unprivileged user. The per-thread call is marked "discouraged" in
// the SDK; it is the one way to ask the kernel the exact question (path reachable and file readable by anyone)
// without a race between a check and the open, and the identity is restored before anything else runs.
static int open_as_nobody(const char *path)
{
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    if (pthread_setugid_np(AS_UID_NOBODY, (gid_t)-2)) return -1;
    const int fd = open(path, O_RDONLY);
    const int e = errno;
    if (pthread_setugid_np(KAUTH_UID_NONE, KAUTH_GID_NONE)) abort();      // never continue with the wrong identity
#pragma clang diagnostic pop
    errno = e;
    return fd;
}

static int why_fail(char *why, size_t n, const char *fmt, ...)
{
    if (why && n) { va_list ap; va_start(ap, fmt); vsnprintf(why, n, fmt, ap); va_end(ap); }
    return -1;
}

void as_sha256_hex(const char *s, char out[65])
{
    unsigned char d[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(s, (CC_LONG)strlen(s), d);
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) snprintf(out + 2 * i, 3, "%02X", d[i]);
}

static int is_hex64(const char *s)
{
    for (int i = 0; i < 64; i++) if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'A' && s[i] <= 'F'))) return 0;
    return 1;
}

int as_find_cache_id(const unsigned char *b, size_t len, char out[130])
{
    for (size_t i = 0; len >= 129 && i <= len - 129; i++) {
        if (b[i + 64] != '_' || !is_hex64((const char *)b + i) || !is_hex64((const char *)b + i + 65)) continue;
        if (i + 129 < len && ((b[i + 129] >= '0' && b[i + 129] <= '9') || (b[i + 129] >= 'A' && b[i + 129] <= 'F'))) continue;
        memcpy(out, b + i, 129);
        out[129] = 0;
        return 1;
    }
    // A load from the daemon's cache leaves the identifier field empty (tablet, 12-22: five of six ML Program creates);
    // the program file path still ends in <h1>/<h2>/<file>, and those two folder names are the identifier.
    for (size_t i = 0; len >= 130 && i <= len - 130; i++) {
        if (b[i + 64] != '/' || b[i + 129] != '/' || !is_hex64((const char *)b + i) || !is_hex64((const char *)b + i + 65)) continue;
        if (i && b[i - 1] != '/') continue;
        memcpy(out, b + i, 129);
        out[64] = '_'; out[129] = 0;
        return 1;
    }
    return 0;
}

static int find_under(const char *root, const char *h1, const char *h2, const char *leaf, char *out, size_t n);

// The program's folder file (leaf) in any daemon root: R/<build>/ModelAssetsCache/<identity>/<h1>/<h2>/<leaf>.
static int find_cached(const ASConfig *cfg, const char *h1, const char *h2, const char *leaf, char *out, size_t n)
{
    char root[1200];
    for (int i = 0; i < cfg->n_roots && i < kASMaxRoots; i++) {
        DIR *d = opendir(cfg->daemon_root[i]);
        if (!d) continue;
        struct dirent *e;
        int rc = -1;
        while (rc && (e = readdir(d))) {
            if (e->d_name[0] == '.' || !strcmp(e->d_name, "tmp")) continue;
            if (snprintf(root, sizeof root, "%s/%s/ModelAssetsCache", cfg->daemon_root[i], e->d_name) >= (int)sizeof root) continue;
            rc = find_under(root, h1, h2, leaf, out, n);
        }
        closedir(d);
        if (!rc) return 0;
    }
    return -1;
}

// The compiler's input file (leaf) in any daemon root: R/tmp/<identity>/<h1>/<h2>/<leaf>.
static int find_input(const ASConfig *cfg, const char *h1, const char *h2, const char *leaf, char *out, size_t n)
{
    char root[1200];
    for (int i = 0; i < cfg->n_roots && i < kASMaxRoots; i++) {
        if (snprintf(root, sizeof root, "%s/tmp", cfg->daemon_root[i]) >= (int)sizeof root) continue;
        if (!find_under(root, h1, h2, leaf, out, n)) return 0;
    }
    return -1;
}

// First <root>/<identity>/<h1>/<h2>/<leaf> that is a regular file; identity folders are tried in directory order.
static int find_under(const char *root, const char *h1, const char *h2, const char *leaf, char *out, size_t n)
{
    DIR *d = opendir(root);
    if (!d) return -1;
    struct dirent *e;
    int rc = -1;
    while (rc && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        struct stat st;
        if (snprintf(out, n, "%s/%s/%s/%s/%s", root, e->d_name, h1, h2, leaf) >= (int)n) continue;
        if (!lstat(out, &st) && S_ISREG(st.st_mode)) rc = 0;
    }
    closedir(d);
    return rc;
}

static int copy_fd(int in, const char *to);

static int copy_file(const char *from, const char *to)
{
    // A copy-on-write clone: no second copy of the bytes, and unlike a hard link it does not change or shrink when
    // the original is rewritten.
    if (!clonefile(from, to, CLONE_NOFOLLOW)) return 0;
    const int in = open(from, O_RDONLY | O_NOFOLLOW);
    const int rc = in < 0 ? -1 : copy_fd(in, to);
    if (in >= 0) close(in);
    return rc;
}

static int copy_fd(int in, const char *to)
{
    int out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    int rc = out < 0 ? -1 : 0;
    char *buf = malloc(1 << 16);
    if (!buf) rc = -1;
    off_t at = 0;
    for (ssize_t k; !rc && (k = pread(in, buf, 1 << 16, at)) != 0; at += k) if (k < 0 || write(out, buf, (size_t)k) != k) rc = -1;
    free(buf);
    if (out >= 0 && close(out)) rc = -1;
    if (rc) unlink(to);
    return rc;
}

// Remove a store entry: its files (flat, no folders inside) and the folder.
static void remove_entry(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    char p[1800];
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (snprintf(p, sizeof p, "%s/%s", dir, e->d_name) < (int)sizeof p) unlink(p);
    }
    closedir(d);
    rmdir(dir);
}

int as_resolve(const ASConfig *cfg, const char *cache_id, char *graph_dir, size_t graph_len, char *source, size_t source_len,
               char *why, size_t why_len)
{
    char h1[65], h2[65], path[1700], src[1100], want[65], net[1200], found[1600];
    if (!cache_id || strlen(cache_id) != 129 || cache_id[64] != '_' || !is_hex64(cache_id) || !is_hex64(cache_id + 65))
        return why_fail(why, why_len, "no cache identifier");
    memcpy(h1, cache_id, 64); h1[64] = 0;
    memcpy(h2, cache_id + 65, 64); h2[64] = 0;
    if (snprintf(graph_dir, graph_len, "%s/%s", cfg->store_root, cache_id) >= (int)graph_len || strlen(graph_dir) > 1500)
        return why_fail(why, why_len, "store path too long");
    struct stat st, have;
    snprintf(path, sizeof path, "%s/net.plist", graph_dir);
    const int stored = !lstat(path, &have) && S_ISREG(have.st_mode);

    // The model path, from the daemon's record next to the program; then the compiler's input folder for it.
    src[0] = 0;
    if (!find_cached(cfg, h1, h2, "model.src", path, sizeof path)) {
        int fd = open(path, O_RDONLY | O_NOFOLLOW);
        ssize_t k = fd < 0 ? -1 : read(fd, src, sizeof src - 1);
        if (fd >= 0) close(fd);
        if (k < 0 || k == (ssize_t)sizeof src - 1) k = 0;
        src[k] = 0;
        while (k > 0 && (src[k - 1] == '\n' || src[k - 1] == 0)) src[--k] = 0;
    }
    if (source && source_len) snprintf(source, source_len, "%s", src);
    int have_input = 0;
    if (src[0]) {
        as_sha256_hex(src, want);
        if (strcmp(want, h1)) { if (stored) return 0; return why_fail(why, why_len, "source record does not hash to the program folder"); }
        const size_t sl = strlen(src);
        if (sl > 13 && !strcmp(src + sl - 13, ".espresso.net")) snprintf(net, sizeof net, "%s", src);
        else snprintf(net, sizeof net, "%s/model.espresso.net", src);
        as_sha256_hex(net, want);
        have_input = !find_input(cfg, want, h2, "net.plist", found, sizeof found) && !lstat(found, &st);
    }
    // The store entry stands unless the compiler has written a different input since (the model was compiled again).
    if (stored && (!have_input || (st.st_size == have.st_size && st.st_mtimespec.tv_sec == have.st_mtimespec.tv_sec &&
                                   st.st_mtimespec.tv_nsec == have.st_mtimespec.tv_nsec)))
        return 0;
    if (!src[0]) return why_fail(why, why_len, "no source record for the program");
    if (!have_input) return why_fail(why, why_len, "no compiler input graph on disk (not a network-file model, or the input was removed)");

    // Import the graph and the weight file the compiler wrote into <store>/<cache_id>/, replacing an older entry.
    if (mkdir(cfg->store_root, 0700) && errno != EEXIST) return why_fail(why, why_len, "store folder: %s", strerror(errno));
    char tmpdir[1700], olddir[1700];
    snprintf(tmpdir, sizeof tmpdir, "%s.new.%d", graph_dir, (int)getpid());
    snprintf(olddir, sizeof olddir, "%s.old.%d", graph_dir, (int)getpid());
    remove_entry(tmpdir);
    if (mkdir(tmpdir, 0700)) return why_fail(why, why_len, "store entry: %s", strerror(errno));
    int rc = 0;
    static const char *const files[] = {"net.plist", "net.additional.weights"};
    for (int i = 0; i < 2 && !rc; i++) {
        char from[1700], to[1800];
        struct stat fst;
        snprintf(from, sizeof from, "%.*s/%s", (int)(strlen(found) - strlen("/net.plist")), found, files[i]);
        snprintf(to, sizeof to, "%s/%s", tmpdir, files[i]);
        if (lstat(from, &fst) || !S_ISREG(fst.st_mode)) { if (i == 0) rc = -1; continue; }   // the weight file is optional
        if (copy_file(from, to)) rc = -1;
        const struct timespec times[2] = {fst.st_atimespec, fst.st_mtimespec};              // the staleness test above
        if (!rc && i == 0 && utimensat(AT_FDCWD, to, times, AT_SYMLINK_NOFOLLOW)) rc = -1;
    }
    if (!rc && stored && rename(graph_dir, olddir)) rc = -1;
    if (!rc && rename(tmpdir, graph_dir)) rc = -1;
    const int e = errno;
    remove_entry(olddir);
    if (rc) {
        remove_entry(tmpdir);
        snprintf(path, sizeof path, "%s/net.plist", graph_dir);        // another helper instance may have won the race
        if (!lstat(path, &st) && S_ISREG(st.st_mode)) return 0;
        return why_fail(why, why_len, "cannot import the input graph: %s", strerror(e));
    }
    return 0;
}

int as_open_weights(void *ctx, const char *graph_dir, const char *named)
{
    (void)ctx;
    char local[1700], part[1760];
    struct stat st;
    struct statfs fs;
    const char *base = strrchr(named, '/') ? strrchr(named, '/') + 1 : named;
    if (!*base || snprintf(local, sizeof local, "%s/%s", graph_dir, base) >= (int)sizeof local) return -1;
    int fd = open(local, O_RDONLY | O_NOFOLLOW);
    if (fd >= 0 || named[0] != '/') return fd;

    // As an unprivileged user: the whole path has to be reachable and the file readable by anyone.
    fd = geteuid() == 0 ? open_as_nobody(named) : open(named, O_RDONLY);
    if (fd < 0) return -1;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || !(st.st_mode & S_IROTH) || fstatfs(fd, &fs)) { close(fd); return -1; }
    if (fs.f_flags & MNT_RDONLY) return fd;                                    // cannot change under the mapping

    snprintf(part, sizeof part, "%s.new.%d", local, (int)getpid());
    unlink(part);
    int rc = fclonefileat(fd, AT_FDCWD, part, 0);
    if (rc) rc = copy_fd(fd, part);
    close(fd);
    if (rc || rename(part, local)) { unlink(part); return -1; }
    return open(local, O_RDONLY | O_NOFOLLOW);
}
