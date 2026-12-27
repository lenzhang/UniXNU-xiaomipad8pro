// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run a compiler input graph through the graph library and through our own CPU executor, and compare.
// usage: anegraph_ggml_run GRAPH_DIR BACKEND_DIR OUTDIR [--backend NAME] [--runs N] [--max-relative X] input0.f32 ...
//   prints the placement of the graph's nodes, seconds per run for both executors, and per output the largest
//   difference between them; writes the library's outputs as OUTDIR/<i>.f32. An output passes with cosine >= 0.995
//   against our executor's (the acceptance used on the tablet), or, with --max-relative, when the largest difference
//   is at most X times the output's largest magnitude (at least 1). Exit 0 pass, 1 not translated / not run, 3 differs.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "aneggml.h"

static double now_s(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec + ts.tv_nsec * 1e-9; }

int main(int argc, char **argv)
{
    const char *backend = "CPU";
    int runs = 5, first = 4;
    double max_relative = -1;
    if (argc < 5) { fprintf(stderr, "usage: anegraph_ggml_run GRAPH_DIR BACKEND_DIR OUTDIR [--backend NAME] [--runs N] input.f32...\n"); return 2; }
    while (first + 1 < argc && !strncmp(argv[first], "--", 2)) {
        if (!strcmp(argv[first], "--backend")) backend = argv[first + 1];
        else if (!strcmp(argv[first], "--runs")) runs = atoi(argv[first + 1]);
        else if (!strcmp(argv[first], "--max-relative")) max_relative = atof(argv[first + 1]);
        else { fprintf(stderr, "unknown option %s\n", argv[first]); return 2; }
        first += 2;
    }
    char err[256] = "";
    AGGraph *g = ag_load(argv[1], err, sizeof err);
    if (!g) { fprintf(stderr, "refused: %s\n", err); return 1; }
    const int ni = ag_input_count(g), no = ag_output_count(g);
    if (argc - first != ni) { fprintf(stderr, "the graph has %d inputs, %d files given\n", ni, argc - first); return 2; }
    float **in = calloc((size_t)ni, sizeof *in), **ours = calloc((size_t)no, sizeof *ours), **theirs = calloc((size_t)no, sizeof *theirs);
    for (int i = 0; i < ni; i++) {
        const AGPort p = ag_input(g, i);
        const size_t n = (size_t)p.c * p.h * p.w;
        in[i] = malloc(n * sizeof(float));
        FILE *f = fopen(argv[first + i], "rb");
        if (!f || fread(in[i], sizeof(float), n, f) != n) { fprintf(stderr, "input %d (%s) missing or short\n", i, argv[first + i]); return 1; }
        fclose(f);
    }
    for (int i = 0; i < no; i++) {
        const AGPort p = ag_output(g, i);
        ours[i] = malloc((size_t)p.c * p.h * p.w * sizeof(float)); theirs[i] = malloc((size_t)p.c * p.h * p.w * sizeof(float));
    }
    double t = now_s();
    AGGml *m = agg_build(g, argv[2], backend, err, sizeof err);
    if (!m) { fprintf(stderr, "not translated: %s\n", err); return 1; }
    printf("translated units=%d backend=%s build_s=%.3f\n", ag_unit_count(g), backend, now_s() - t);
    agg_write_placement(m, stdout);
    for (int r = 0; r < runs; r++) {
        t = now_s();
        if (agg_run(m, (const float *const *)in, theirs, err, sizeof err)) { fprintf(stderr, "run failed: %s\n", err); return 1; }
        printf("library run %d seconds=%.4f\n", r, now_s() - t);
    }
    for (int r = 0; r < 2; r++) {
        t = now_s();
        if (ag_run(g, (const float *const *)in, ours, 1, err, sizeof err)) { fprintf(stderr, "our executor failed: %s\n", err); return 1; }
        printf("our executor run %d seconds=%.4f\n", r, now_s() - t);
    }
    int bad = 0;
    for (int i = 0; i < no; i++) {
        const AGPort p = ag_output(g, i);
        const size_t n = (size_t)p.c * p.h * p.w;
        double top = 0, diff = 0, dot = 0, na = 0, nb = 0;
        for (size_t k = 0; k < n; k++) {
            const double a = ours[i][k], b = theirs[i][k];
            if (fabs(a) > top) top = fabs(a);
            if (!(fabs(a - b) <= diff)) diff = fabs(a - b);        // a NaN makes the difference NaN
            dot += a * b; na += a * a; nb += b * b;
        }
        const double cosine = dot / (sqrt(na) * sqrt(nb) + 1e-30);
        printf("output %d %s [%d,%d,%d] max|ours|=%.4f max|diff|=%.5f relative=%.5f cosine=%.6f\n", i, p.name, p.c, p.h, p.w, top, diff, diff / (top > 0 ? top : 1), cosine);
        if (max_relative >= 0 ? !(diff <= max_relative * (top > 1 ? top : 1)) : !(cosine >= 0.995)) bad++;
        char path[1200];
        snprintf(path, sizeof path, "%s/%d.f32", argv[3], i);
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(theirs[i], sizeof(float), n, f); fclose(f); }
    }
    printf("compare %s: %d of %d outputs within the acceptance\n", bad ? "FAIL" : "PASS", no - bad, no);
    agg_free(m);
    ag_free(g);
    return bad ? 3 : 0;
}
