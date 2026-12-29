// SPDX-License-Identifier: BSD-2-Clause-Patent
// anegraph_run DIR OUTDIR [--fp32] input0.f32 [input1.f32 ...]: run a compiler input graph on the CPU and write
// each output as raw float32 (OUTDIR/<index>.f32). Prints shapes and the run time. Host and tablet test tool.
#include "../anegraph_cpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: anegraph_run DIR OUTDIR [--fp32] input.f32...\n"); return 2; }
    char err[256] = "";
    double t0 = now();
    AGGraph *g = ag_load(argv[1], err, sizeof err);
    if (!g) { fprintf(stderr, "refused: %s\n", err); return 1; }
    printf("loaded units=%d inputs=%d outputs=%d load_s=%.3f\n", ag_unit_count(g), ag_input_count(g), ag_output_count(g), now() - t0);
    int fp16 = 1, arg = 3;
    if (arg < argc && !strcmp(argv[arg], "--fp32")) { fp16 = 0; arg++; }
    const int ni = ag_input_count(g), no = ag_output_count(g);
    const float **in = calloc((size_t)ni, sizeof *in);
    float **out = calloc((size_t)no, sizeof *out);
    for (int i = 0; i < ni; i++) {
        AGPort p = ag_input(g, i);
        size_t n = (size_t)p.c * p.h * p.w;
        float *b = calloc(n, sizeof(float));
        in[i] = b;
        if (arg + i < argc) { FILE *f = fopen(argv[arg + i], "rb"); if (!f || fread(b, 4, n, f) != n) { fprintf(stderr, "input %d: cannot read %zu floats\n", i, n); return 1; } fclose(f); }
        printf("input %d %s [%d,%d,%d]\n", i, p.name, p.c, p.h, p.w);
    }
    for (int i = 0; i < no; i++) { AGPort p = ag_output(g, i); out[i] = calloc((size_t)p.c * p.h * p.w, sizeof(float)); }
    for (int rep = 0; rep < 2; rep++) {
        t0 = now();
        if (ag_run(g, in, out, fp16, err, sizeof err)) { fprintf(stderr, "run failed: %s\n", err); return 1; }
        printf("run %d fp16=%d seconds=%.3f\n", rep, fp16, now() - t0);
    }
    for (int i = 0; i < no; i++) {
        AGPort p = ag_output(g, i);
        char path[1024];
        snprintf(path, sizeof path, "%s/%d.f32", argv[2], i);
        FILE *f = fopen(path, "wb");
        if (!f) { fprintf(stderr, "cannot write %s\n", path); return 1; }
        fwrite(out[i], 4, (size_t)p.c * p.h * p.w, f); fclose(f);
        printf("output %d %s [%d,%d,%d]\n", i, p.name, p.c, p.h, p.w);
    }
    ag_free(g);
    return 0;
}
