// SPDX-License-Identifier: MIT
// uiprof: the smoothness profile's pad-side timeline sampler (root, no forks per sample).
//   uiprof OUT GPU_MS CPU_MS STOPFILE
// Every GPU_MS: "G mach_us lvl mhz want why" from machdep.piano_gpu_state and "B mach_us busy_us submits" from machdep.piano_gpu_busy.
// Every CPU_MS: "F mach_us c0_now_mhz c1_now_mhz" from machdep.piano_cpufreq_state and "L mach_us n user,sys,idle,nice ..." per CPU
// (host_processor_info ticks; the reader turns deltas into per-cluster load). mach_us is the flip ring's clock (uiprobe clock).
// Stops when STOPFILE exists; the first line is "W mach_us wall_us" (clock join), the last "END".
#import <Foundation/Foundation.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static uint64_t machUs(void)
{
  static mach_timebase_info_data_t tb;
  if (!tb.denom) mach_timebase_info(&tb);
  return mach_absolute_time() * tb.numer / tb.denom / 1000;
}

static int readStr(const char *name, char *buf, size_t cap)
{
  size_t len = cap - 1;
  if (sysctlbyname(name, buf, &len, NULL, 0) != 0) { buf[0] = 0; return -1; }
  buf[len < cap ? len : cap - 1] = 0;
  return 0;
}

// the token value after "key=" (first match at a word start), copied up to a space; "" when absent
static void field(const char *s, const char *key, char *out, size_t cap)
{
  size_t kl = strlen(key);
  out[0] = 0;
  for (const char *p = s; (p = strstr(p, key)) != NULL; p += kl) {
    if (p != s && p[-1] != ' ' && p[-1] != '|' && p[-1] != '\n') continue;
    if (p[kl] != '=') continue;
    p += kl + 1;
    size_t i = 0;
    while (p[i] && p[i] != ' ' && p[i] != '\n' && i + 1 < cap) { out[i] = p[i]; i++; }
    out[i] = 0;
    return;
  }
}

int main(int argc, char **argv)
{
  @autoreleasepool {
    if (argc < 5) { fprintf(stderr, "usage: uiprof OUT GPU_MS CPU_MS STOPFILE\n"); return 2; }
    FILE *f = fopen(argv[1], "w");
    if (!f) { perror("uiprof"); return 1; }
    setvbuf(f, NULL, _IOFBF, 1 << 20);
    const uint64_t gpuUs = strtoull(argv[2], NULL, 10) * 1000, cpuUs = strtoull(argv[3], NULL, 10) * 1000;
    const char *stop = argv[4];
    static char st[8192], c0[64], c1[64], a[64], b[64], c[64], d[64];
    struct timeval tv;
    gettimeofday(&tv, NULL);
    fprintf(f, "W %llu %llu\n", (unsigned long long)machUs(), (unsigned long long)tv.tv_sec * 1000000ULL + tv.tv_usec);
    uint64_t nextCpu = 0, nextStop = 0;
    for (;;) {
      const uint64_t t = machUs();
      if (t >= nextStop) {
        if (access(stop, F_OK) == 0) break;
        nextStop = t + 200000;
      }
      if (readStr("machdep.piano_gpu_state", st, sizeof st) == 0) {
        field(st, "lvl", a, sizeof a); field(st, "mhz", b, sizeof b); field(st, "want", c, sizeof c); field(st, "why", d, sizeof d);
        fprintf(f, "G %llu %s %s %s %s\n", (unsigned long long)t, a, b, c, d);
      }
      if (readStr("machdep.piano_gpu_busy", st, sizeof st) == 0) {
        // "busy_us N low_busy_us N submits N ..." (space separated key value pairs)
        const char *p = strstr(st, "busy_us ");
        const char *q = strstr(st, " submits ");
        fprintf(f, "B %llu %llu %llu\n", (unsigned long long)t, p ? strtoull(p + 8, NULL, 10) : 0ULL,
                q ? strtoull(q + 9, NULL, 10) : 0ULL);
      }
      if (t >= nextCpu) {
        nextCpu = t + cpuUs;
        if (readStr("machdep.piano_cpufreq_state", st, sizeof st) == 0) {
          const char *s0 = strstr(st, "| c0 "), *s1 = strstr(st, "| c1 ");
          c0[0] = c1[0] = 0;
          if (s0) field(s0 + 2, "now_mhz", c0, sizeof c0);
          if (s1) field(s1 + 2, "now_mhz", c1, sizeof c1);
          fprintf(f, "F %llu %s %s\n", (unsigned long long)t, c0, c1);
        }
        natural_t n = 0;
        processor_info_array_t info = NULL;
        mach_msg_type_number_t cnt = 0;
        if (host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &n, &info, &cnt) == KERN_SUCCESS) {
          fprintf(f, "L %llu %u", (unsigned long long)t, n);
          for (natural_t i = 0; i < n; i++) {
            const integer_t *x = info + i * CPU_STATE_MAX;
            fprintf(f, " %d,%d,%d,%d", x[CPU_STATE_USER], x[CPU_STATE_SYSTEM], x[CPU_STATE_IDLE], x[CPU_STATE_NICE]);
          }
          fputc('\n', f);
          vm_deallocate(mach_task_self(), (vm_address_t)info, cnt * sizeof(integer_t));
        }
      }
      const uint64_t done = machUs() - t;
      if (done < gpuUs) usleep((useconds_t)(gpuUs - done));
    }
    fprintf(f, "END %llu\n", (unsigned long long)machUs());
    fclose(f);
  }
  return 0;
}
