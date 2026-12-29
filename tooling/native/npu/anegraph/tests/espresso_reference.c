// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reference outputs for anegraph: run a network through the system's Espresso runtime on a Mac (engine 0 = CPU) and
// dump named blobs as raw float32 [C, H, W]. Not built by any image; a developer tool for the host.
//   xcrun clang -O1 -o espresso_reference espresso_reference.c
//   espresso_reference NET.espresso.net INPUT_NAME input.f32 C H W OUTDIR ENGINE blob1 [blob2 ...]
// Notes learned the hard way (macOS 27): espresso_network_bind_buffer takes THREE integers after the buffer
// (0x10000 input / 0x20000 output, 0x10000, 0x10000); with fewer it returns 0 and binds nothing. The input buffer is
// Espresso's: bind a zeroed struct, then copy the data into the pointer it returns. Blob names are the layers' "top"
// names (the unit names of the compiler input graph), not the layer names.
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct { void *plan; int network_index; } espresso_network_t;
typedef struct {
  void *data; void *reserved; uint64_t dim[4]; uint64_t stride[4];
  uint64_t width, height, channels, batch_number, sequence_length;
  uint64_t stride_width, stride_height, stride_channels, stride_batch_number, stride_sequence_length;
  int storage_type;
} espresso_buffer_t;
#define SYM(ret, name, ...) ret (*name)(__VA_ARGS__) = dlsym(h, #name); if (!name) { fprintf(stderr, "missing %s\n", #name); return 2; }
int main(int argc, char **argv) {
  if (argc < 10) { fprintf(stderr, "usage\n"); return 2; }
  void *h = dlopen("/System/Library/PrivateFrameworks/Espresso.framework/Espresso", RTLD_NOW);
  if (!h) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 2; }
  SYM(void *, espresso_create_context, int, int)
  SYM(void *, espresso_create_plan, void *, int)
  SYM(int, espresso_plan_add_network, void *, const char *, int, espresso_network_t *)
  SYM(int, espresso_network_declare_output, espresso_network_t, const char *)
  SYM(int, espresso_plan_build, void *)
  SYM(int, espresso_network_bind_buffer, espresso_network_t, const char *, espresso_buffer_t *, int, int, int)
  SYM(int, espresso_plan_execute_sync, void *)
  SYM(const char *, espresso_plan_get_error_info, void *)
  const int X6 = 0x10000;
  int C = atoi(argv[4]), H = atoi(argv[5]), W = atoi(argv[6]); const char *outdir = argv[7]; int engine = atoi(argv[8]);
  void *ctx = espresso_create_context(engine, -1); if (!ctx) { fprintf(stderr, "no context for engine %d\n", engine); return 1; }
  void *plan = espresso_create_plan(ctx, 0);
  espresso_network_t net = {0};
  int r = espresso_plan_add_network(plan, argv[1], 65568, &net); printf("add_network rc=%d\n", r); if (r) return 1;
  for (int i = 9; i < argc; i++) { r = espresso_network_declare_output(net, argv[i]); printf("declare_output %s rc=%d\n", argv[i], r); }
  r = espresso_plan_build(plan); printf("build rc=%d %s\n", r, r ? espresso_plan_get_error_info(plan) : ""); if (r) return 1;
  espresso_buffer_t in = {0};
  size_t n = (size_t)C * H * W; float *data = calloc(n, 4);
  FILE *f = fopen(argv[3], "rb"); if (!f || fread(data, 4, n, f) != n) { fprintf(stderr, "input read failed\n"); return 1; } fclose(f);
  r = espresso_network_bind_buffer(net, argv[2], &in, 0x10000, 0x10000, X6);
  printf("bind input data=%p (ours %p) w=%llu h=%llu c=%llu storage=0x%x\n", in.data, (void *)data, in.width, in.height, in.channels, in.storage_type);
  if (!r && in.data && in.width * in.height * in.channels == n) memcpy(in.data, data, n * 4); else { fprintf(stderr, "input bind unusable\n"); return 1; }
  printf("bind input rc=%d\n", r); if (r) return 1;
  espresso_buffer_t out[64] = {0};
  for (int i = 9; i < argc; i++) { r = espresso_network_bind_buffer(net, argv[i], &out[i - 9], 0x20000, 0x10000, X6); if (r) printf("bind output %s rc=%d\n", argv[i], r); }
  r = espresso_plan_execute_sync(plan); printf("execute rc=%d %s\n", r, r ? espresso_plan_get_error_info(plan) : ""); if (r) return 1;
  for (int i = 9; i < argc; i++) {
    espresso_buffer_t *b = &out[i - 9]; size_t m = b->width * b->height * b->channels * (b->batch_number ? b->batch_number : 1);
    char path[2048], safe[512]; snprintf(safe, sizeof safe, "%s", argv[i]); for (char *p = safe; *p; p++) if (*p == '/' || *p == ' ') *p = '_';
    snprintf(path, sizeof path, "%s/%s.c%llu_h%llu_w%llu.f32", outdir, safe, b->channels, b->height, b->width);
    printf("blob %s c=%llu h=%llu w=%llu storage=0x%x data=%p -> %s\n", argv[i], b->channels, b->height, b->width, b->storage_type, b->data, path);
    if (!b->data) continue; FILE *o = fopen(path, "wb"); fwrite(b->data, 4, m, o); fclose(o);
  }
  return 0;
}
