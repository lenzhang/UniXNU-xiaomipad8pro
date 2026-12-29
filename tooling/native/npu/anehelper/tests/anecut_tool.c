// SPDX-License-Identifier: BSD-2-Clause-Patent
// What the helper makes of a store entry before any runtime sees it: its procedures and tensors, and the cut network.
// usage: anecut_tool ENTRY [NET.espresso.net] [OUTDIR]     ENTRY holds net.plist or a program table (then no NET)
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../anecut.h"
#include "../anemil.h"
#include "../anestore.h"

static void *file(const char *path, size_t *len)
{
    struct stat st;
    const int fd = open(path, O_RDONLY);
    if (fd < 0 || fstat(fd, &st)) { if (fd >= 0) close(fd); return NULL; }
    char *b = malloc((size_t)st.st_size + 1);
    *len = (size_t)st.st_size;
    if (b && read(fd, b, *len) != (ssize_t)*len) { free(b); b = NULL; }
    close(fd);
    return b;
}

static int write_out(const char *dir, const char *name, const ACText *t)
{
    char path[1200];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    return f && fwrite(t->text, 1, t->len, f) == t->len && !fclose(f) ? 0 : -1;
}

static int keep(void *ctx, const char *rel, int n, int fd) { (void)ctx; printf("file %.*s bytes=%lld\n", n, rel, (long long)lseek(fd, 0, SEEK_END)); return 0; }

int main(int argc, char **argv)
{
    char err[256] = "";
    APProgram p;
    ASRights me = {getuid(), getgid()};
    const AGOpeners openers = {.weights = as_open_weights, .model = as_open_model, .ctx = &me};
    if (argc < 2) { fprintf(stderr, "usage: anecut_tool ENTRY [NET] [OUTDIR]\n"); return 2; }
    if (ap_read(argv[1], &openers, &p, err, sizeof err)) { printf("refused ports: %s\n", err); return 1; }
    int rc = 0;
    if (p.is_mil) {
        ACText t = {NULL, 0};
        FILE *f = open_memstream(&t.text, &t.len);
        rc = ag_cut_mil(p.model, &p, &openers, f, keep, NULL, err, sizeof err);
        fclose(f);
        if (rc) printf("refused cut: %s\n", err);
        else if (argc > 2 && write_out(argv[2], "model.mil", &t)) return 2;
        free(t.text);
    } else if (argc > 2) {
        char shape[1200];
        size_t nl = 0, sl = 0, len = strlen(argv[2]);
        void *nb = file(argv[2], &nl);
        snprintf(shape, sizeof shape, "%.*s.shape", (int)(len - 4), argv[2]);
        void *sb = file(shape, &sl);
        ACText net = {0}, shp = {0}, a = {0}, b = {0};
        ACInfo info = {0};
        rc = !nb || ac_unpack(nb, nl, &net, err, sizeof err) || (sb && ac_unpack(sb, sl, &shp, err, sizeof err)) ||
             ac_cut_net(&net, &shp, &p, "model.espresso.weights", &a, &b, &info, err, sizeof err);
        if (rc) printf("refused cut: %s\n", err);
        else {
            printf("cut layers=%d of %d weights=%s\n", info.kept, info.layers, info.stored_name);
            if (argc > 3 && (write_out(argv[3], "model.espresso.net", &a) || write_out(argv[3], "model.espresso.shape", &b))) return 2;
        }
        free(nb); free(sb); ac_free(&net); ac_free(&shp); ac_free(&a); ac_free(&b);
    }
    for (int i = 0; i < p.n_proc; i++) for (int k = 0; k < p.proc[i].n_in + p.proc[i].n_out; k++) {
        const APPort *t = &p.proc[i].port[k];
        printf("port %d %s %s name=%s blob=%s [%d,%d,%d,%d,%d] bytes=%d side=%d strides=%lld,%lld,%lld,%lld span=%llu", i, p.proc[i].config[0] ? p.proc[i].config : "-", t->output ? "out" : "in",
               t->name, t->blob, t->n, t->c, t->d, t->h, t->w, t->elem_bytes, t->interleave, t->batch, t->plane, t->depth, t->row, (unsigned long long)(t->output && !t->n ? 0 : ap_span(t)));
        if (t->net_c) {
            printf(" matrix=");
            for (int a = 0; a < t->net_c; a++) { for (int b = 0; b < t->c; b++) printf("%s%g", b ? "," : a ? ";" : "", (double)t->matrix[a][b]); printf(",+%g", (double)t->bias[a]); }
        }
        printf("\n");
    }
    ap_free(&p);
    return rc ? 1 : 0;
}
