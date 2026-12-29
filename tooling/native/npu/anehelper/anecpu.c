// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "anecpu.h"

#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include "anecpu_wire.h"
#include "anecut.h"
#include "anemil.h"

// Part of every folder's name: raise it when the cut or the child changes what is computed or how it is described.
#define kFormat "piano-ane-cpu 4"
enum { kNobody = -2, kMaxFiles = 4, kMaxFileBytes = 256 << 20 };

static int why_fail(char *why, size_t n, const char *fmt, ...)
{
    if (why && n) { va_list ap; va_start(ap, fmt); vsnprintf(why, n, fmt, ap); va_end(ap); }
    return -1;
}

// ---- files

// The child's group may enter and read; only the cache folder is the child's own. (Without root everything is one user's.)
static int own(int fd, mode_t mode, int childs)
{
    if (geteuid() == 0 && fchown(fd, childs ? (uid_t)kNobody : 0, (gid_t)kNobody)) return -1;
    return fchmod(fd, mode);
}

static int make_folder(const char *path, mode_t mode, int childs)
{
    if (mkdir(path, 0700) && errno != EEXIST) return -1;
    const int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    const int rc = fd < 0 ? -1 : own(fd, mode, childs);
    if (fd >= 0) close(fd);
    return rc;
}

static int write_all(int fd, const char *p, size_t n)
{
    while (n) {
        const ssize_t k = write(fd, p, n < 1 << 30 ? n : 1 << 30);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return -1;
        p += k; n -= (size_t)k;
    }
    return 0;
}

static int write_file(const char *dir, const char *name, const char *text, size_t len)
{
    char path[1300], part[1340];
    if (snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path || as_beside(path, "new", part, sizeof part)) return -1;
    const int fd = open(part, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    int rc = write_all(fd, text, len) || own(fd, 0640, 0);
    if (close(fd) || rc || rename(part, path)) { unlink(part); return -1; }
    return 0;
}

// A weight file: in place where nobody can change it, else a copy.
static int place_file(int from, const char *to)
{
    struct stat st;
    char path[MAXPATHLEN];
    if (fstat(from, &st)) return -1;
    if (!S_ISREG(st.st_mode)) { errno = EFTYPE; return -1; }
    if (as_sealed(from) && !fcntl(from, F_GETPATH, path)) return symlink(path, to);
    if (as_copy(from, to)) return -1;
    const int fd = open(to, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    const int rc = fd < 0 ? -1 : own(fd, 0640, 0);
    if (fd >= 0) close(fd);
    return rc;
}

int ac_root(const ASConfig *cfg, char *out, size_t len)
{
    if (snprintf(out, len, "%s/run", cfg->store_root) >= (int)len || len > 1024) return -1;
    return make_folder(cfg->store_root, 0711, 0) || make_folder(out, 0710, 0) ? -1 : 0;
}

// ---- the network's parts

typedef struct {
    struct { const char *name; ACText text; } made[2];                       // the files we write
    struct { char name[1024]; int fd; } file[kMaxFiles];                     // the weight files, as the network names them
    int n_file;
} Parts;

static int keep_file(void *ctx, const char *rel, int len, int fd)
{
    Parts *x = ctx;
    if (x->n_file == kMaxFiles || len < 1 || len >= (int)sizeof x->file[0].name || (x->file[x->n_file].fd = fcntl(fd, F_DUPFD_CLOEXEC, 0)) < 0) return -1;
    snprintf(x->file[x->n_file++].name, sizeof x->file[0].name, "%.*s", len, rel);
    return 0;
}

// A file of a model's folder, read with the client's rights and unpacked. 1: it is not there.
static int read_text(ASRights *rights, const char *folder, const char *name, ACText *out, char *why, size_t n)
{
    struct stat st;
    const int fd = as_open_model(rights, folder, name);
    if (fd < 0) return 1;
    char *b = NULL;
    size_t got = 0;
    int rc = 0;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size > kMaxFileBytes || !(b = malloc((size_t)st.st_size + 1))) rc = why_fail(why, n, "%.100s not readable", name);
    while (!rc && got < (size_t)st.st_size) {
        const ssize_t k = read(fd, b + got, (size_t)st.st_size - got);
        if (k <= 0) rc = why_fail(why, n, "%.100s not readable", name);
        else got += (size_t)k;
    }
    close(fd);
    if (!rc) rc = ac_unpack(b, got, out, why, n);
    free(b);
    return rc;
}

static int cut_older(const char *source, ASRights *rights, APProgram *p, Parts *x, char *why, size_t n)
{
    static const char tail[] = ".net";
    char path[1200], shape_name[300], weights[300];
    ACText net = {NULL, 0}, shape = {NULL, 0};
    ACInfo info;
    if (as_net_path(source, path, sizeof path)) return why_fail(why, n, "no older-format network at the program's source");
    char *name = strrchr(path, '/');
    if (!name || name == path) return why_fail(why, n, "the network's path");
    *name++ = 0;
    const int stem = (int)strlen(name) - (int)sizeof tail + 1;
    if (stem < 1 || stem > 250 || strcmp(name + stem, tail)) return why_fail(why, n, "the network's name");
    snprintf(shape_name, sizeof shape_name, "%.*s.shape", stem, name);
    int rc = read_text(rights, path, name, &net, why, n);
    if (rc > 0) rc = why_fail(why, n, "the network %.120s is not readable for the program's client", name);
    if (!rc && read_text(rights, path, shape_name, &shape, why, n) < 0) rc = -1;
    if (!rc) rc = ac_cut_net(&net, &shape, p, kACWeightsFile, &x->made[0].text, &x->made[1].text, &info, why, n);
    x->made[0].name = kACNetFile; x->made[1].name = kACShapeFile;
    ac_free(&net); ac_free(&shape);
    if (rc) return -1;
    snprintf(weights, sizeof weights, "%.*s.weights", stem, name);
    const int fd = as_open_model(rights, path, info.stored_name[0] ? info.stored_name : weights);
    // Not there: as beside the programs compiled ahead of time whose weights are only in the compiled file (FRC, AppleDepth).
    if (fd < 0 && info.stored_name[0] && errno == ENOENT) return why_fail(why, n, "no weight file %.120s beside the network", info.stored_name);
    if (fd < 0) return info.stored_name[0] ? why_fail(why, n, "the network's weight file %.120s is not readable", info.stored_name) : 0;
    rc = keep_file(x, kACWeightsFile, (int)strlen(kACWeightsFile), fd);
    close(fd);
    return rc ? why_fail(why, n, "the network's weight file") : 0;
}

static int cut_program(ASRights *rights, APProgram *p, Parts *x, char *why, size_t n)
{
    const AGOpeners openers = {.weights = as_open_weights, .model = as_open_model, .ctx = rights};
    ACText *t = &x->made[0].text;
    x->made[0].name = kACMilFile;
    FILE *f = open_memstream(&t->text, &t->len);
    if (!f) return why_fail(why, n, "out of memory");
    const int rc = ag_cut_mil(p->model, p, &openers, f, keep_file, x, why, n);
    return fclose(f) || rc ? (rc ? -1 : why_fail(why, n, "out of memory")) : 0;
}

// Everything the computation depends on: our own form, the system, the texts, the weight files, the program's inputs.
static void name_of(const APProgram *p, const Parts *x, char out[41])
{
    CC_SHA256_CTX c;
    unsigned char d[CC_SHA256_DIGEST_LENGTH];
    char line[256], os[64] = "";
    size_t len = sizeof os - 1;
    sysctlbyname("kern.osversion", os, &len, NULL, 0);
    CC_SHA256_Init(&c);
#define ADD(...) CC_SHA256_Update(&c, line, (CC_LONG)strnlen(line, (size_t)snprintf(line, sizeof line, __VA_ARGS__) + 1))
    ADD("%s\n%s\n%d\n", kFormat, os, p->n_proc);
    for (int i = 0; i < 2; i++) if (x->made[i].text.text) {
        ADD("%zu\n", x->made[i].text.len);
        CC_SHA256_Update(&c, x->made[i].text.text, (CC_LONG)x->made[i].text.len);
    }
    for (int i = 0; i < x->n_file; i++) {
        struct stat st = {0};
        fstat(x->file[i].fd, &st);
        ADD("file %d %llu %lld %lld.%09ld\n", (int)st.st_dev, (unsigned long long)st.st_ino, (long long)st.st_size, (long long)st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec);
    }
    for (int i = 0; i < p->n_proc; i++) {
        const APProcedure *q = &p->proc[i];
        ADD("%.120s %d %d\n", q->config, q->n_in, q->n_out);
        for (int k = 0; k < q->n_in + q->n_out; k++) {
            uint32_t b[4] = {0};
            if (!q->port[k].output) ap_blob_shape(&q->port[k], b);
            ADD("%u %u %u %u\n", b[0], b[1], b[2], b[3]);
            CC_SHA256_Update(&c, q->port[k].blob, (CC_LONG)strlen(q->port[k].blob) + 1);
        }
    }
#undef ADD
    CC_SHA256_Final(d, &c);
    for (int i = 0; i < 20; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}

// The network's files in a folder of their own: a weight file has the name its network gives it, and that may be any.
static int fill_folder(const char *dir, const Parts *x)
{
    char net[1200], path[2300];
    if (snprintf(net, sizeof net, "%s/" kACNetFolder, dir) >= (int)sizeof net || make_folder(net, 0750, 0)) return -1;
    for (int i = 0; i < 2; i++) if (x->made[i].text.text && write_file(net, x->made[i].name, x->made[i].text.text, x->made[i].text.len)) return -1;
    for (int i = 0; i < x->n_file; i++) {
        for (const char *s = strchr(x->file[i].name, '/'); s; s = strchr(s + 1, '/')) {          // "weights/weight.bin"; the parser refused ".."
            snprintf(path, sizeof path, "%s/%.*s", net, (int)(s - x->file[i].name), x->file[i].name);
            if (make_folder(path, 0750, 0)) return -1;
        }
        snprintf(path, sizeof path, "%s/%s", net, x->file[i].name);
        if (place_file(x->file[i].fd, path)) return -1;
    }
    snprintf(path, sizeof path, "%s/" kACCacheFolder, dir);
    return make_folder(path, 0700, 1);
}

// ---- what the runtime said about a folder

#define kProof "proof"
int ac_remember(const ACNetwork *w, const APProgram *p, const char *refused)
{
    as_wrote();                                                // the child's cache is there now
    char *text = NULL;
    size_t len = 0;
    FILE *f = open_memstream(&text, &len);
    if (!f) return -1;
    if (refused) {
        fprintf(f, "refused ");
        for (const char *s = refused; *s; s++) fputc((unsigned char)*s < 0x20 ? ' ' : *s, f);
        fputc('\n', f);
    } else {
        fprintf(f, "ran %d\n", p->n_proc);
        for (int i = 0; i < p->n_proc; i++) {
            const APProcedure *q = &p->proc[i];
            if (q->failed[0]) {
                fprintf(f, "failed ");
                for (const char *s = q->failed; *s; s++) fputc((unsigned char)*s < 0x20 ? ' ' : *s, f);
                fputc('\n', f);
                continue;
            }
            fprintf(f, "%.6f %d\n", q->seconds, q->n_out);
            for (int k = q->n_in; k < q->n_in + q->n_out; k++) {
                uint32_t b[4];
                ap_blob_shape(&q->port[k], b);
                fprintf(f, "%u %u %u %u\n", b[0], b[1], b[2], b[3]);
            }
        }
    }
    const int rc = fclose(f) || write_file(w->dir, kProof, text, len);
    free(text);
    return rc ? -1 : 0;
}

static void recall(ACNetwork *w, APProgram *p)
{
    char path[1300], line[260], why[200];
    int n = 0;
    snprintf(path, sizeof path, "%s/" kProof, w->dir);
    const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    FILE *f = fd < 0 ? NULL : fdopen(fd, "r");
    if (!f) { if (fd >= 0) close(fd); return; }
    if (!fgets(line, sizeof line, f)) line[0] = 0;
    if (!strncmp(line, "refused ", 8)) { line[strcspn(line, "\n")] = 0; snprintf(w->refused, sizeof w->refused, "%s", line + 8); }
    int ok = sscanf(line, "ran %d", &n) == 1 && n == p->n_proc;
    for (int i = 0; ok && i < n; i++) {
        APProcedure *q = &p->proc[i];
        int outs = 0;
        ok = fgets(line, sizeof line, f) != NULL;
        if (ok && !strncmp(line, "failed ", 7)) {                  // its proof did not build it; its requests fail with this
            line[strcspn(line, "\n")] = 0;
            snprintf(q->failed, sizeof q->failed, "%.*s", (int)sizeof q->failed - 1, line + 7);
            continue;
        }
        ok = ok && sscanf(line, "%lf %d", &q->seconds, &outs) == 2 && outs == q->n_out && q->seconds >= 0 && q->seconds < 1e6;
        for (int k = q->n_in; ok && k < q->n_in + q->n_out; k++) {
            uint32_t b[4];
            ok = fgets(line, sizeof line, f) && sscanf(line, "%u %u %u %u", &b[0], &b[1], &b[2], &b[3]) == 4 && !ap_set_shape(&q->port[k], b, why, sizeof why);
        }
    }
    fclose(f);
    w->proven = ok;
}

int ac_prepare(const ASConfig *cfg, const char *source, ASRights *rights, APProgram *p, ACNetwork *w, char *why, size_t n)
{
    Parts x = {0};
    char root[1000], part[1100], name[41];
    const char *held = NULL;
    struct stat st;
    memset(w, 0, sizeof *w);
    int rc = p->is_mil ? cut_program(rights, p, &x, why, n) : cut_older(source, rights, p, &x, why, n);
    if (!rc) {
        name_of(p, &x, name);
        if (snprintf(root, sizeof root, "%s/run", cfg->store_root) >= (int)sizeof root - 60) rc = why_fail(why, n, "store path too long");
        snprintf(w->dir, sizeof w->dir, "%.900s/%s", root, name);
        snprintf(w->name, sizeof w->name, "run/%s", name);
        as_hold(held = w->name);
    }
    if (!rc && lstat(w->dir, &st)) {                          // made aside and put in place in one step
        as_wrote();
        if (as_beside(w->dir, "new", part, sizeof part)) rc = why_fail(why, n, "store path too long");
        else if (ac_root(cfg, root, sizeof root) || make_folder(part, 0750, 0) || fill_folder(part, &x) || rename(part, w->dir)) {
            const int e = errno;
            as_remove(part);
            if (lstat(w->dir, &st)) rc = why_fail(why, n, "cannot write the network's folder: error %d", e);        // else another program of this network was faster
        }
    } else if (!rc) {
        as_used(w->dir);
        recall(w, p);
    }
    if (rc && held) ac_release(w);
    for (int i = 0; i < 2; i++) ac_free(&x.made[i].text);
    for (int i = 0; i < x.n_file; i++) close(x.file[i].fd);
    return rc;
}

void ac_release(ACNetwork *w)
{
    if (w->name[0]) as_release(w->name);
    w->name[0] = 0;
}

// ---- one procedure as the child's work

static size_t bytes_of(const APPort *p, int count, int net)
{
    size_t at = 0;
    for (int i = 0; i < count; i++) at = ac_after(at, net ? ap_net_count(&p[i]) : ap_count(&p[i]));
    return at;
}
size_t ac_input_at(const APProcedure *q, int i) { return bytes_of(q->port, i, 1) / sizeof(float); }
size_t ac_output_at(const APProcedure *q, int i) { return bytes_of(q->port + q->n_in, i, 0) / sizeof(float); }

static void write_job(void *ctx, void *block)
{
    const ACWork *k = ctx;
    const APProcedure *q = k->procedure;
    ACJob *j = block;
    j->kind = k->program->is_mil ? kACMil : kACNet;
    j->n_in = (uint32_t)q->n_in; j->n_out = (uint32_t)q->n_out; j->prove = (uint32_t)k->prove;
    snprintf(j->dir, sizeof j->dir, "%s", k->network->dir);
    snprintf(j->config, sizeof j->config, "%s", q->config);
    snprintf(j->function, sizeof j->function, "%s", q->function);
    for (int i = 0; i < q->n_in + q->n_out; i++) {
        snprintf(j->tensor[i].name, sizeof j->tensor[i].name, "%s", q->port[i].blob);
        if (i < q->n_in) ap_blob_shape(&q->port[i], j->tensor[i].shape);
    }
}

static size_t built(void *ctx, const void *block, char *why, size_t n)
{
    const ACWork *k = ctx;
    APProcedure *q = k->procedure;
    const ACJob *j = block;
    for (int i = q->n_in; i < q->n_in + q->n_out; i++) {
        uint32_t shape[4];                                    // read once: the child can still write there
        memcpy(shape, j->tensor[i].shape, sizeof shape);
        if (ap_set_shape(&q->port[i], shape, why, n)) return 0;
    }
    return bytes_of(q->port + q->n_in, q->n_out, 0);
}

AWSpec ac_spec(ACWork *k, double limit)
{
    const APProcedure *q = k->procedure;
    return (AWSpec){.job_bytes = sizeof(ACJob) + (size_t)(q->n_in + q->n_out) * sizeof(ACTensor), .in_bytes = bytes_of(q->port, q->n_in, 1), .write_job = write_job, .built = built, .ctx = k, .build_limit_s = limit};
}
