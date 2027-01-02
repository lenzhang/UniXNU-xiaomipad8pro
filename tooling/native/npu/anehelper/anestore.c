// SPDX-License-Identifier: BSD-2-Clause-Patent
// Naming rule (measured on a Mac and on the tablet's own cache, see the driver notes), R = a daemon's cache root:
//   program cache    R/<build>/ModelAssetsCache/<identity>/<H1>/<H2>/{model.hwx, model.src}   H1 = sha256(text of model.src)
//   compiler input   R/tmp/<identity'>/<H1'>/<H2>/net.plist                                    H1' = sha256(network file path)
// where the network file is the model path itself when it names a file (".espresso.net", ".mil"), else
// "<model path>/model.espresso.net". An ML Program loaded through Core ML's current engine has no compiler input, and its
// model.src names the client's cache folder .../com.apple.e5rt.e5bundlecache/<build>/<hash>: the hash cannot be turned
// back into a path, but the client holds <model>.mlmodelc/coremldata.bin open for as long as the load lasts. A client that
// gives a model to the runtime itself (Vision, text recognition) holds nothing open, but there model.src names the model's
// own folder, with one .mil file in it (measured on a Mac, 12-23). A program compiled ahead of time (a framework's
// X.H16.espresso.hwx, loaded in place) has neither: H1 = sha256(path of the .hwx), and the create arguments name that path
// (measured on the tablet, 12-23).
#include "anestore.h"

#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <libproc.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/clonefile.h>
#include <sys/kauth.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "anehwx.h"
#include "anemil.h"

#define AS_UID_NOBODY ((uid_t)-2)
#define kOwnWeights "net.additional.weights"            // the weight file the compiler writes beside its input graph

// One open with this thread's identity set to an unprivileged user (rel is relative to at). The per-thread call is marked "discouraged" in
// the SDK; it is the one way to ask the kernel the exact question (path reachable and file readable by anyone)
// without a race between a check and the open, and the identity is restored before anything else runs.
// The file is opened only when the thread's identity, as the kernel reports it after the switch (geteuid and getegid answer
// from the thread's credential), is the one asked for; seen (may be NULL) gets what was reported.
static int open_as(uid_t uid, gid_t gid, int at, const char *path, int flags, ASOpened *seen)
{
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    if (pthread_setugid_np(uid, gid)) return -1;
    const uid_t ku = geteuid();
    const gid_t kg = getegid();
    const int right = ku == uid && kg == gid;
    const int fd = right ? openat(at, path, flags) : -1;
    const int e = right ? errno : EPERM;
    if (pthread_setugid_np(KAUTH_UID_NONE, KAUTH_GID_NONE)) abort();      // never continue with the wrong identity
#pragma clang diagnostic pop
    if (seen) { seen->switched++; seen->uid = (unsigned)ku; seen->gid = (unsigned)kg; seen->wrong |= !right; }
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

static int ends(const char *s, const char *tail) { const size_t n = strlen(s), t = strlen(tail); return n > t && !strcmp(s + n - t, tail); }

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

// A file that somebody else can put something in the place of: opened without waiting (a pipe would never end), and only
// a regular one.
static int open_regular(int fd)
{
    struct stat st;
    if (fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode)) return fd;
    if (fd >= 0) { close(fd); errno = EFTYPE; }
    return -1;
}
static int open_file(const char *path) { return open_regular(open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)); }

// ---- what the store holds

static pthread_mutex_t g_held_lock = PTHREAD_MUTEX_INITIALIZER, g_clean_lock = PTHREAD_MUTEX_INITIALIZER;
static struct Held { struct Held *next; int count; char name[]; } *g_held;
static _Atomic int g_grown = 1;                          // an earlier helper's store has not been looked at
static _Atomic unsigned g_serial;

static struct Held **held(const char *name)
{
    struct Held **at = &g_held;
    while (*at && strcmp((*at)->name, name)) at = &(*at)->next;
    return at;
}
void as_hold(const char *name)
{
    pthread_mutex_lock(&g_held_lock);
    struct Held **at = held(name), *h = *at;
    if (!h) {
        const size_t n = strlen(name) + 1;
        if (!(h = *at = calloc(1, sizeof *h + n))) abort();             // nothing could be told from anything that goes on without it
        memcpy(h->name, name, n);
    }
    h->count++;
    pthread_mutex_unlock(&g_held_lock);
}
void as_release(const char *name)
{
    pthread_mutex_lock(&g_held_lock);
    struct Held **at = held(name), *h = *at;
    if (h && !--h->count) { *at = h->next; free(h); }
    pthread_mutex_unlock(&g_held_lock);
}
void as_used(const char *path) { utimes(path, NULL); }
void as_wrote(void) { g_grown = 1; }
int as_grown(void) { return g_grown; }

int as_beside(const char *path, const char *what, char *out, size_t len)
{
    return snprintf(out, len, "%s.%s.%d.%u", path, what, (int)getpid(), g_serial++) >= (int)len ? -1 : 0;
}

enum { kMaxDepth = 32, kMaxFolders = 4096, kKeepDays = 30 };

// Every file of a folder, no link followed (a child can write in there): their size, or their end.
static uint64_t each_file(int at, const char *name, int depth, int end)
{
    struct stat st;
    uint64_t sum = 0;
    const int fd = depth < kMaxDepth ? openat(at, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
    DIR *d = fd < 0 ? NULL : fdopendir(fd);
    if (d) {
        for (struct dirent *e; (e = readdir(d));) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            if (end ? unlinkat(fd, e->d_name, 0) != 0 : e->d_type == DT_DIR) sum += each_file(fd, e->d_name, depth + 1, end);
            else if (!end && !fstatat(fd, e->d_name, &st, AT_SYMLINK_NOFOLLOW)) sum += (uint64_t)st.st_blocks * 512;
        }
        closedir(d);
    } else if (fd >= 0) close(fd);
    if (end) unlinkat(at, name, AT_REMOVEDIR);
    return sum;
}
void as_remove(const char *path) { each_file(AT_FDCWD, path, 0, 1); }

typedef struct { char name[180]; struct timespec used; uint64_t bytes; } Folder;
typedef struct { Folder *f; int n, cap; } Folders;

static int by_use(const void *a, const void *b)
{
    const struct timespec p = ((const Folder *)a)->used, q = ((const Folder *)b)->used;
    return p.tv_sec != q.tv_sec ? (p.tv_sec > q.tv_sec) - (p.tv_sec < q.tv_sec) : (p.tv_nsec > q.tv_nsec) - (p.tv_nsec < q.tv_nsec);
}

static int is_hash(const char *s) { return strlen(s) == 40 && strspn(s, "0123456789abcdef") == 40; }
static int is_id(const char *s) { return strlen(s) == 129 && s[64] == '_' && is_hex64(s) && is_hex64(s + 65); }

// The folders in <store>/<sub> that this file and anecpu.c make there; anything else is not ours to remove.
static void list(const char *root, const char *sub, Folders *all)
{
    char path[1200];
    const time_t now = time(NULL);
    snprintf(path, sizeof path, "%s/%s", root, sub);
    DIR *d = opendir(path);
    for (struct dirent *e; d && (e = readdir(d));) {
        struct stat st;
        if (e->d_type != DT_DIR || fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW)) continue;
        if (strstr(e->d_name, ".new.") || strstr(e->d_name, ".old.")) {                                              // a helper ended over it
            if (st.st_mtimespec.tv_sec < now - 3600) each_file(dirfd(d), e->d_name, 0, 1);
            continue;
        }
        if (!(*sub ? is_hash(e->d_name) : is_id(e->d_name))) continue;
        if (all->n == all->cap) {
            Folder *more = realloc(all->f, (size_t)(all->cap ? all->cap * 2 : 256) * sizeof *more);
            if (!more) break;
            all->f = more; all->cap = all->cap ? all->cap * 2 : 256;
        }
        Folder *f = &all->f[all->n++];
        snprintf(f->name, sizeof f->name, "%s%s", sub, e->d_name);
        f->used = st.st_mtimespec; f->bytes = each_file(dirfd(d), e->d_name, 0, 0);
    }
    if (d) closedir(d);
}

// Out of the way in one step, unless somebody holds it; then its files.
static int take_out(const char *root, const char *name)
{
    char path[1400], out[1500];
    if (snprintf(path, sizeof path, "%s/%s", root, name) >= (int)sizeof path || as_beside(path, "old", out, sizeof out)) return -1;
    pthread_mutex_lock(&g_held_lock);
    const int rc = *held(name) ? -1 : rename(path, out);
    pthread_mutex_unlock(&g_held_lock);
    if (!rc) as_remove(out);
    return rc;
}

void as_clean(const ASConfig *cfg)
{
    Folders all = {0};
    struct statfs fs;
    uint64_t sum = 0, limit = cfg->limit;
    pthread_mutex_lock(&g_clean_lock);
    g_grown = 0;
    list(cfg->store_root, "", &all);
    list(cfg->store_root, "run/", &all);
    for (int i = 0; i < all.n; i++) sum += all.f[i].bytes;
    if (!limit && !statfs(cfg->store_root, &fs)) {
        const uint64_t size = fs.f_blocks / 64 * fs.f_bsize, room = (fs.f_bavail * fs.f_bsize + sum) / 8;
        limit = size < room ? size : room;
    }
    if (all.n) qsort(all.f, (size_t)all.n, sizeof *all.f, by_use);
    const time_t oldest = time(NULL) - kKeepDays * 86400;
    for (int i = 0, left = all.n; i < all.n; i++) {
        const Folder *f = &all.f[i];
        // A network's folder can be made again; a program's entry may be all that is left of the compiler's input: only for its room.
        const int over = sum > limit || left > kMaxFolders, old = f->used.tv_sec < oldest && !strncmp(f->name, "run/", 4);
        if ((over || old) && !take_out(cfg->store_root, f->name)) { sum -= f->bytes; left--; }
    }
    pthread_mutex_unlock(&g_clean_lock);
    free(all.f);
}

int as_sealed(int fd)
{
    struct stat st;
    struct statfs fs;
    return !fstat(fd, &st) && (st.st_mode & S_IROTH) && !fstatfs(fd, &fs) && (fs.f_flags & MNT_ROOTFS) && (fs.f_flags & MNT_RDONLY);
}

static int copy_bytes(int in, const char *to)
{
    enum { kPiece = 1 << 20 };
    struct stat st;
    struct statfs fs;
    const int out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    char *buf = out < 0 ? NULL : malloc(kPiece);
    int rc = !buf || fstat(in, &st) || fstatfs(out, &fs) ? -1 : 0;
    // (A file of holes can claim any size. What is larger than this could not stay in the store: as_clean.)
    if (!rc && (uint64_t)st.st_size > fs.f_bavail / 8 * fs.f_bsize) { errno = EFBIG; rc = -1; }
    off_t at = 0;
    for (ssize_t k; !rc && at < st.st_size && (k = pread(in, buf, kPiece, at)) != 0; at += k) if (k < 0 || write(out, buf, (size_t)k) != k) rc = -1;
    const int e = errno;
    free(buf);
    if (out >= 0 && close(out)) rc = -1;
    if (rc) { if (out >= 0) unlink(to); errno = e; }
    return rc;
}

// A copy-on-write clone where the volume can: no second copy of the bytes, and unlike a hard link it does not change or
// shrink when the original is rewritten.
int as_copy(int from, const char *to)
{
    if (fclonefileat(from, AT_FDCWD, to, CLONE_NOOWNERCOPY)) return copy_bytes(from, to);
    if (!lchflags(to, 0) && !chmod(to, 0600)) return 0;       // the original's: they could even keep us from removing it
    const int e = errno;
    unlink(to);
    errno = e;
    return -1;
}

ASRights as_rights_of(int pid)
{
    struct proc_bsdinfo info;
    if (pid > 0 && proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof info) == (int)sizeof info) return (ASRights){info.pbi_uid, info.pbi_gid, NULL};
    return (ASRights){(unsigned)AS_UID_NOBODY, (unsigned)-2, NULL};
}

int as_open_model(void *ctx, const char *bundle, const char *rel)
{
    const ASRights *r = ctx;
    const int root = geteuid() == 0, dir = O_RDONLY | O_DIRECTORY | O_CLOEXEC, file = O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW_ANY;
    const int as_client = root && r->uid != 0;      // a root client needs no switch: root may read everything
    if (r->opened) r->opened->opens++;
    const int at = as_client ? open_as(r->uid, r->gid, AT_FDCWD, bundle, dir, r->opened) : open(bundle, dir);
    if (at < 0) return -1;
    const int fd = as_client ? open_as(r->uid, r->gid, at, rel, file, r->opened) : openat(at, rel, file), e = errno;
    close(at);
    errno = e;                                                            // ENOENT: not there (a caller says so)
    return fd;
}

// The function an identity "<model>_<function>__Op<N>_..." names, when it starts with this model's name; else NULL. A
// character that is neither letter nor digit may have been replaced by '_' on the way.
static const char *names_model(const char *identity, const char *name, size_t len, size_t *function_len)
{
    for (size_t i = 0; i < len; i++) {
        const char a = identity[i], c = name[i];
        const int plain = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!a || (a != c && (plain || a != '_'))) return NULL;
    }
    const char *function = identity + len + 1, *end = identity[len] == '_' ? strstr(function, "__Op") : NULL;
    if (!end || end == function) return NULL;
    *function_len = (size_t)(end - function);
    return function;
}

// The one .mil file of the folder the source record names, read with the client's rights. 1: found, 0: none, -1: refused.
static int folder_model(const ASClient *client, const char *folder, char *model, size_t len, char *why, size_t why_len)
{
    enum { kMaxEntries = 4096 };
    ASRights rights = client ? client->rights : as_rights_of(0);
    const int fd = folder[0] == '/' ? as_open_model(&rights, folder, ".") : -1;
    DIR *d = fd < 0 ? NULL : fdopendir(fd);
    int found = 0, seen = 0;
    if (!d) { if (fd >= 0) close(fd); return 0; }
    for (const struct dirent *e; found < 2 && seen < kMaxEntries && (e = readdir(d)); seen++) {
        if (e->d_name[0] == '.' || !ends(e->d_name, ".mil")) continue;
        if (snprintf(model, len, "%s/%s", folder, e->d_name) >= (int)len) { closedir(d); return why_fail(why, why_len, "model path too long"); }
        found++;
    }
    closedir(d);
    return found == 1 ? 1 : !found ? 0 : why_fail(why, why_len, "more than one model in %.150s", folder);
}

// The model.mil next to the coremldata.bin the client has open, for the model the identity names. 0 when exactly one.
static int client_model(const ASClient *client, char *model, size_t len, char *why, size_t why_len)
{
    enum { kMaxFiles = 1 << 16 };
    static const char leaf[] = "/coremldata.bin", folder[] = ".mlmodelc";
    int found = 0;
    model[0] = 0;
    if (!client || client->pid <= 0 || !client->identity || !client->identity[0]) return why_fail(why, why_len, "no compiler input graph on disk, and the request names no client");
    const int bytes = proc_pidinfo(client->pid, PROC_PIDLISTFDS, 0, NULL, 0);
    const int room = bytes > 0 && bytes < (int)(kMaxFiles * sizeof(struct proc_fdinfo)) ? bytes + 64 * (int)sizeof(struct proc_fdinfo) : 0;
    struct proc_fdinfo *fds = room ? malloc((size_t)room) : NULL;
    const int got = fds ? proc_pidinfo(client->pid, PROC_PIDLISTFDS, 0, fds, room) : 0;
    ASRights rights = client->rights;
    for (int i = 0; i < got / (int)sizeof *fds; i++) {
        struct vnode_fdinfowithpath v;
        char path[MAXPATHLEN + 1];
        if (fds[i].proc_fdtype != PROX_FDTYPE_VNODE || proc_pidfdinfo(client->pid, fds[i].proc_fd, PROC_PIDFDVNODEPATHINFO, &v, sizeof v) != (int)sizeof v) continue;
        memcpy(path, v.pvip.vip_path, MAXPATHLEN);
        path[MAXPATHLEN] = 0;
        size_t n = strlen(path);
        if (n <= sizeof leaf - 1 || strcmp(path + n - (sizeof leaf - 1), leaf)) continue;
        n -= sizeof leaf - 1;
        path[n] = 0;                                            // the model folder now
        const char *name = strrchr(path, '/');
        if (!name || n + sizeof "/model.mil" > len) continue;
        name++;
        size_t nl = strlen(name);
        if (nl > sizeof folder - 1 && !strcmp(name + nl - (sizeof folder - 1), folder)) nl -= sizeof folder - 1;
        size_t function_len = 0;
        const char *function = names_model(client->identity, name, nl, &function_len);
        if (!function) continue;
        const int fd = as_open_model(&rights, path, "model.mil");
        if (fd < 0) continue;
        // Another open model's name can be the start of this one's: only the right one has the function.
        const int has = ag_mil_has_function(fd, function, function_len);
        close(fd);
        if (!has) continue;
        strlcat(path, "/model.mil", sizeof path);
        if (found && !strcmp(model, path)) continue;            // the same model open twice
        snprintf(model, len, "%s", path);
        found++;
    }
    free(fds);
    if (found == 1) return 0;
    return why_fail(why, why_len, "no compiler input graph on disk, and process %d holds %s model for %.60s", client->pid, found ? "more than one" : "no open", client->identity);
}

// A store entry is made in a folder of its own and put in place in one step, replacing an older one.
static int begin_entry(const ASConfig *cfg, const char *graph_dir, char *tmpdir, size_t len, char *why, size_t why_len)
{
    if (mkdir(cfg->store_root, 0700) && errno != EEXIST) return why_fail(why, why_len, "store folder: error %d", errno);
    if (as_beside(graph_dir, "new", tmpdir, len)) return why_fail(why, why_len, "store path too long");
    if (mkdir(tmpdir, 0700)) return why_fail(why, why_len, "store entry: error %d", errno);
    as_wrote();
    return 0;
}

static int commit_entry(const char *graph_dir, const char *tmpdir, int rc, char *why, size_t why_len)
{
    char olddir[1700], path[1800];
    struct stat st;
    if (as_beside(graph_dir, "old", olddir, sizeof olddir)) rc = -1;
    if (!rc && !lstat(graph_dir, &st) && rename(graph_dir, olddir)) rc = -1;
    if (!rc && rename(tmpdir, graph_dir)) rc = -1;
    const int e = errno;
    as_remove(olddir);
    if (!rc) return 0;
    as_remove(tmpdir);
    snprintf(path, sizeof path, "%s/net.plist", graph_dir);        // another helper instance may have won the race
    if (!lstat(path, &st) && S_ISREG(st.st_mode)) return 0;
    return why_fail(why, why_len, "cannot write the store entry: error %d", e);
}

// The table for an ML Program: where its model.mil is and which tensors the compiled program binds.
static int import_mil(const ASConfig *cfg, const char *h1, const char *h2, const char *src, const ASClient *client, const char *graph_dir, int stored,
                      char *source, size_t source_len, char *why, size_t why_len)
{
    char table[1700], model[1100] = "", known[1100] = "", path[1700], tmpdir[1700], err[120] = "";
    AHWProgram program;
    snprintf(table, sizeof table, "%s/%s", graph_dir, kAGTableName);
    if (stored && !ag_read_table(table, known, sizeof known, &program, err, sizeof err)) ahw_free(&program);
    const int in_folder = ends(src, "/model.mil") ? 0 : folder_model(client, src, model, sizeof model, why, why_len);
    if (in_folder < 0) return -1;
    if (ends(src, "/model.mil")) snprintf(model, sizeof model, "%s", src);
    // The client's cache folder is named after the model's path and content: what an earlier load found still holds.
    else if (!in_folder && client_model(client, model, sizeof model, why, why_len)) {
        if (!known[0]) return -1;
        snprintf(model, sizeof model, "%s", known);
        if (why && why_len) why[0] = 0;
    }
    if (source && source_len) snprintf(source, source_len, "%s", model);
    const int fd = find_cached(cfg, h1, h2, "model.hwx", path, sizeof path) ? -1 : open_file(path);
    if (fd < 0) return known[0] && !strcmp(known, model) ? 0 : why_fail(why, why_len, "no compiled program on disk to read the tensors from");
    int bad = ahw_read(fd, &program, err, sizeof err);
    close(fd);
    if (!bad && ahw_check_procedures(&program, err, sizeof err)) { ahw_free(&program); bad = 1; }
    if (bad) return why_fail(why, why_len, "%s", err);
    int rc = begin_entry(cfg, graph_dir, tmpdir, sizeof tmpdir, why, why_len);
    if (!rc) {
        snprintf(path, sizeof path, "%s/%s", tmpdir, kAGTableName);
        rc = commit_entry(graph_dir, tmpdir, ag_write_table(path, model, &program), why, why_len);
    }
    ahw_free(&program);
    return rc;
}

int as_net_path(const char *source, char *out, size_t len)
{
    return ends(source, ".mil") || snprintf(out, len, ends(source, ".espresso.net") ? "%s" : "%s/model.espresso.net", source) >= (int)len ? -1 : 0;
}

// The daemon's record next to a program: the model's path. "" when there is none.
static void read_source(const char *record, char *src, size_t len)
{
    const int fd = open_file(record);
    ssize_t k = fd < 0 ? -1 : read(fd, src, len - 1);
    if (fd >= 0) close(fd);
    if (k < 0 || k == (ssize_t)len - 1) k = 0;
    src[k] = 0;
    while (k > 0 && (src[k - 1] == '\n' || src[k - 1] == 0)) src[--k] = 0;
}

// Is the program with this record one that nobody can read any more, and one the daemon can compile again?
static int is_stale(const ASConfig *cfg, const char *record, const char *h1, const char *h2)
{
    char src[1100], net[1200], want[65], path[1700];
    struct stat st;
    read_source(record, src, sizeof src);
    if (src[0] != '/' || as_net_path(src, net, sizeof net) || stat(net, &st) || !S_ISREG(st.st_mode)) return 0;   // an ML Program, or its model is gone
    as_sha256_hex(src, want);
    if (strcmp(want, h1)) return 0;
    if (snprintf(path, sizeof path, "%s/%s_%s/net.plist", cfg->store_root, h1, h2) >= (int)sizeof path || !lstat(path, &st)) return 0;
    as_sha256_hex(net, want);
    return find_input(cfg, want, h2, "net.plist", path, sizeof path) != 0;
}

int as_drop_stale(const ASConfig *cfg, const char *cache_id)
{
    int dropped = 0;
    for (int i = 0; i < cfg->n_roots && i < kASMaxRoots; i++) {
        const char *root = cfg->daemon_root[i];
        char pattern[1500], h1[65] = "*", h2[65] = "*", out[128];
        if (cache_id) { memcpy(h1, cache_id, 64); h1[64] = 0; memcpy(h2, cache_id + 65, 64); h2[64] = 0; }
        glob_t g = {0};
        const int at = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (at < 0) continue;
        if (snprintf(pattern, sizeof pattern, "%s/*/ModelAssetsCache/*/%s/%s/model.src", root, h1, h2) < (int)sizeof pattern && !glob(pattern, GLOB_NOSORT, NULL, &g))
            for (size_t k = 0; k < g.gl_pathc; k++) {
                // <root>/<build>/ModelAssetsCache/<identity>/<h1>/<h2>/model.src, from the end.
                char *record = g.gl_pathv[k];
                const size_t whole = strlen(record), tail = 64 + 1 + 64 + strlen("/model.src");
                if (whole < strlen(root) + 2 + tail) continue;
                char *a = record + whole - tail, *b = a + 65;
                if (a[-1] != '/' || a[64] != '/' || b[64] != '/' || !is_hex64(a) || !is_hex64(b)) continue;
                memcpy(h1, a, 64); h1[64] = 0; memcpy(h2, b, 64); h2[64] = 0;
                if (!is_stale(cfg, record, h1, h2) || as_beside(h2, "old", out, sizeof out)) continue;
                b[-1] = 0;
                // Out of the daemon's sight in one step, then its files; never through a link below the root.
                const int folder = openat(at, record + strlen(root) + 1, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW_ANY);
                if (folder >= 0 && !renameat(folder, h2, folder, out)) { each_file(folder, out, 0, 1); dropped++; }
                if (folder >= 0) close(folder);
            }
        globfree(&g);
        close(at);
    }
    return dropped;
}

// Once for each program in a helper's life: a compiler that leaves no input graph must not be run at every load.
static int first_drop(const char *cache_id)
{
    static struct Dropped { struct Dropped *next; char id[130]; } *all;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    struct Dropped *d = all;
    while (d && strcmp(d->id, cache_id)) d = d->next;
    struct Dropped *made = d ? NULL : calloc(1, sizeof *made);
    if (made) { snprintf(made->id, sizeof made->id, "%s", cache_id); made->next = all; all = made; }
    pthread_mutex_unlock(&lock);
    return made != NULL;
}

int as_resolve(const ASConfig *cfg, const char *cache_id, const ASClient *client, char *graph_dir, size_t graph_len, char *source, size_t source_len,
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
    snprintf(path, sizeof path, "%s/%s", graph_dir, kAGTableName);
    const int stored_table = !stored && !lstat(path, &st) && S_ISREG(st.st_mode);

    // The model path, from the daemon's record next to the program; then the compiler's input folder for it.
    src[0] = 0;
    if (!find_cached(cfg, h1, h2, "model.src", path, sizeof path)) read_source(path, src, sizeof src);
    if (source && source_len) snprintf(source, source_len, "%s", src);
    int have_input = 0;
    if (src[0]) {
        as_sha256_hex(src, want);
        // The network is read from there, so it has to be this program's. (An ML Program's entry names its model itself.)
        if (strcmp(want, h1)) return stored_table ? 0 : why_fail(why, why_len, "source record does not hash to the program folder");
        if (as_net_path(src, net, sizeof net)) snprintf(net, sizeof net, "%s", src);
        as_sha256_hex(net, want);
        have_input = !find_input(cfg, want, h2, "net.plist", found, sizeof found) && !lstat(found, &st);
    }
    if (!src[0] && stored_table) return 0;
    if (!src[0] && client && client->program_file && client->program_file[0] == '/') {
        as_sha256_hex(client->program_file, want);
        if (!strcmp(want, h1)) {
            if (source && source_len) snprintf(source, source_len, "%s", client->program_file);
            return 1;
        }
    }
    if (!src[0]) return why_fail(why, why_len, "no source record for the program");
    // The store entry stands unless the compiler has written a different input since (the model was compiled again).
    if (stored && (!have_input || (st.st_size == have.st_size && st.st_mtimespec.tv_sec == have.st_mtimespec.tv_sec &&
                                   st.st_mtimespec.tv_nsec == have.st_mtimespec.tv_nsec)))
        return 0;
    if (!have_input) {
        const int rc = import_mil(cfg, h1, h2, src, client, graph_dir, stored_table, source, source_len, why, why_len);
        if (rc && first_drop(cache_id) && as_drop_stale(cfg, cache_id))
            why_fail(why, why_len, "no compiler input graph on disk: its old compiled program is removed, the next load compiles it again");
        return rc;
    }

    // Import the graph and the weight file the compiler wrote into <store>/<cache_id>/, replacing an older entry.
    char tmpdir[1700];
    int rc = 0;
    if (begin_entry(cfg, graph_dir, tmpdir, sizeof tmpdir, why, why_len)) return -1;
    static const char *const files[] = {"net.plist", kOwnWeights};
    for (int i = 0; i < 2 && !rc; i++) {
        char from[1700], to[1800];
        struct stat fst;
        snprintf(from, sizeof from, "%.*s/%s", (int)(strlen(found) - strlen("/net.plist")), found, files[i]);
        snprintf(to, sizeof to, "%s/%s", tmpdir, files[i]);
        if (lstat(from, &fst) || !S_ISREG(fst.st_mode)) { if (i == 0) rc = -1; continue; }   // the weight file is optional
        const int in = open_file(from);
        if (in < 0 || as_copy(in, to)) rc = -1;
        if (in >= 0) close(in);
        const struct timespec times[2] = {fst.st_atimespec, fst.st_mtimespec};              // the staleness test above
        if (!rc && i == 0 && utimensat(AT_FDCWD, to, times, AT_SYMLINK_NOFOLLOW)) rc = -1;
    }
    return commit_entry(graph_dir, tmpdir, rc, why, why_len);
}

int as_open_weights(void *ctx, const char *graph_dir, const char *named)
{
    (void)ctx;
    char local[1700], part[1760], name[65];
    struct stat st;
    const char *base = strrchr(named, '/') ? strrchr(named, '/') + 1 : named;
    if (snprintf(local, sizeof local, "%s/" kOwnWeights, graph_dir) >= (int)sizeof local - 60) return -1;
    int fd = strcmp(base, kOwnWeights) ? -1 : open_file(local);
    if (fd >= 0 || named[0] != '/') return fd;

    as_sha256_hex(named, name);
    snprintf(local, sizeof local, "%.1600s/weights-%.40s", graph_dir, name);
    if ((fd = open_file(local)) >= 0) return fd;
    // As an unprivileged user: the whole path has to be reachable and the file readable by anyone.
    const int flags = O_RDONLY | O_NONBLOCK | O_CLOEXEC;
    fd = open_regular(geteuid() == 0 ? open_as(AS_UID_NOBODY, (gid_t)-2, AT_FDCWD, named, flags, NULL) : open(named, flags));
    if (fd < 0 || as_sealed(fd)) return fd;
    if (as_beside(local, "new", part, sizeof part)) { close(fd); return -1; }
    as_wrote();
    const int rc = fstat(fd, &st) || !(st.st_mode & S_IROTH) || as_copy(fd, part);
    close(fd);
    if (rc) return -1;
    if (rename(part, local)) { unlink(part); return -1; }
    return open_file(local);
}
