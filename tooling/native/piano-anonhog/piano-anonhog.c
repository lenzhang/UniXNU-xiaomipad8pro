// SPDX-License-Identifier: GPL-2.0-or-later
// piano-anonhog: anonymous memory pressure for the swap session (tooling/native/swap-pressure-run.sh, docs/swap.md section 7,
// the E3 session). It maps the whole cap at once and touches it in steps of STEP MiB, writing an xorshift64* stream to every
// byte of every page: random data, so the compressor gains nothing in it and pressure past its pool has to reach swap or jetsam.
//   ANONHOG start pid=N cap_bytes=B step_bytes=B hold_seconds=H max_seconds=T pagesize=P
//   ANONHOG step=K bytes=B ms=M step_ms=S     per step, flushed at once: B bytes touched since the start, M ms since the start
//   ANONHOG cap bytes=B ms=M hold_seconds=H   the cap is reached: H seconds without touching a page
//   ANONHOG usr1 bytes=B ms=M hold_seconds=H  SIGUSR1 during the climb: it stops within a page, then the same hold
//   ANONHOG rehold ms=M hold_seconds=H        SIGUSR1 during the hold: the hold starts again (a swap file that came late)
//   ANONHOG hold-end ms=M
//   ANONHOG free bytes=B ms=M                 munmap done
//   ANONHOG_END rc=N                          0 held to the end; 2 SIGTERM, SIGINT or SIGHUP; 3 its own alarm; 5 its parent died
// It frees and leaves on each of them. A jetsam kill is the kernel's: no line, status 137 at the caller.
// No privileges, no files, no device access. Build on the Mac: make -C tooling/native/piano-anonhog
#include <errno.h>
#include <inttypes.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define MAX_CAP_MIB (1024ULL * 1024) /* 1 TiB: the mapping is made at once, so it has to fit the address space */

static volatile sig_atomic_t holdRequested, usr1Count, stopRequested, timedOut, orphaned;

static uint64_t nowMs(void)
{
  static mach_timebase_info_data_t tb;
  if (!tb.denom) mach_timebase_info(&tb);
  return (uint64_t)((double)mach_absolute_time() * tb.numer / tb.denom / 1e6);
}

static uint64_t random64(uint64_t *state)
{
  uint64_t x = *state;
  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  *state = x;
  return x * 2685821657736338717ULL;
}

static void onHold(int sig) { (void)sig; holdRequested = 1; ++usr1Count; }
static void onStop(int sig) { (void)sig; stopRequested = 1; }
static void onAlarm(int sig) { (void)sig; timedOut = 1; stopRequested = 1; }

static void watch(int sig, void (*handler)(int))
{
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = handler; /* no SA_RESTART: a signal also cuts the hold's sleep */
  sigemptyset(&sa.sa_mask);
  if (sigaction(sig, &sa, NULL) != 0) {
    fprintf(stderr, "piano-anonhog: sigaction(%d): %s\n", sig, strerror(errno));
    exit(1);
  }
}

static int parse(const char *text, uint64_t *value)
{
  char *end = NULL;
  unsigned long long parsed;
  if (!text || !*text || *text == '-') return 0;
  errno = 0;
  parsed = strtoull(text, &end, 10);
  if (errno != 0 || end == text || *end != '\0') return 0;
  *value = parsed;
  return 1;
}

static int usage(void)
{
  fputs("usage: piano-anonhog [--step-mib N] --cap-mib M [--hold-seconds H] [--max-seconds T]\n", stderr);
  return 1;
}

int main(int argc, char **argv)
{
  uint64_t stepMiB = 1024, capMiB = 0, holdSeconds = 120, maxSeconds = 0, state = 0x9E3779B97F4A7C15ULL;
  const pid_t parent = getppid();

  for (int i = 1; i < argc; ++i) {
    uint64_t *target = NULL;
    if (i + 1 >= argc) return usage();
    if (!strcmp(argv[i], "--step-mib")) target = &stepMiB;
    else if (!strcmp(argv[i], "--cap-mib")) target = &capMiB;
    else if (!strcmp(argv[i], "--hold-seconds")) target = &holdSeconds;
    else if (!strcmp(argv[i], "--max-seconds")) target = &maxSeconds;
    else return usage();
    if (!parse(argv[++i], target)) return usage();
  }
  if (stepMiB == 0 || capMiB == 0 || capMiB > MAX_CAP_MIB || holdSeconds > 86400 || maxSeconds > 604800) return usage();
  if (maxSeconds == 0) maxSeconds = capMiB / 1024 * 60 + 120 + holdSeconds;

  const size_t page = (size_t)getpagesize();
  const size_t capBytes = (size_t)capMiB << 20;
  const size_t stepBytesMax = (size_t)stepMiB << 20;
  uint64_t *region = mmap(NULL, capBytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
  if (region == MAP_FAILED) {
    printf("ANONHOG_ERROR mmap errno=%d cap_bytes=%zu\n", errno, capBytes);
    puts("ANONHOG_END rc=4");
    return 4;
  }

  watch(SIGUSR1, onHold);
  watch(SIGTERM, onStop);
  watch(SIGINT, onStop);
  watch(SIGHUP, onStop);
  watch(SIGALRM, onAlarm);
  alarm((unsigned int)maxSeconds);

  const uint64_t started = nowMs();
  printf("ANONHOG start pid=%d cap_bytes=%zu step_bytes=%zu hold_seconds=%" PRIu64 " max_seconds=%" PRIu64
         " pagesize=%zu\n",
         (int)getpid(), capBytes, stepBytesMax, holdSeconds, maxSeconds, page);
  fflush(stdout);

  size_t bytes = 0;
  uint64_t steps = 0;
  while (bytes < capBytes && !holdRequested && !stopRequested && !orphaned) {
    const size_t left = capBytes - bytes, stepBytes = left < stepBytesMax ? left : stepBytesMax;
    const uint64_t began = nowMs();
    size_t offset = 0;
    for (; offset + page <= stepBytes; offset += page) {
      uint64_t *p;
      if (holdRequested || stopRequested || getppid() != parent) {
        if (!holdRequested && !stopRequested) orphaned = 1;
        break;
      }
      p = (uint64_t *)((char *)region + bytes + offset);
      for (size_t i = 0; i < page / (2 * sizeof(uint64_t)); ++i) {
        p[2 * i] = random64(&state);
        p[2 * i + 1] = random64(&state);
      }
    }
    bytes += offset;
    if (holdRequested || stopRequested || orphaned) break;
    ++steps;
    const uint64_t now = nowMs();
    printf("ANONHOG step=%" PRIu64 " bytes=%zu ms=%" PRIu64 " step_ms=%" PRIu64 "\n", steps, bytes, now - started,
           now - began);
    fflush(stdout);
  }

  const int hold = !stopRequested && !orphaned && (holdRequested || bytes >= capBytes);
  if (hold) {
    printf("ANONHOG %s bytes=%zu ms=%" PRIu64 " hold_seconds=%" PRIu64 "\n", holdRequested ? "usr1" : "cap", bytes,
           nowMs() - started, holdSeconds);
    fflush(stdout);
    uint64_t until = nowMs() + holdSeconds * 1000;
    sig_atomic_t seen = usr1Count;
    while (!stopRequested && getppid() == parent && nowMs() < until) {
      if (usr1Count != seen) {
        seen = usr1Count;
        until = nowMs() + holdSeconds * 1000;
        printf("ANONHOG rehold ms=%" PRIu64 " hold_seconds=%" PRIu64 "\n", nowMs() - started, holdSeconds);
        fflush(stdout);
      }
      sleep(1);
    }
    if (getppid() != parent) orphaned = 1;
    printf("ANONHOG hold-end ms=%" PRIu64 "\n", nowMs() - started);
    fflush(stdout);
  }

  const int rc = timedOut ? 3 : orphaned ? 5 : stopRequested ? 2 : 0;
  if (rc != 0) {
    printf("ANONHOG %s bytes=%zu ms=%" PRIu64 "\n", timedOut ? "timeout" : orphaned ? "orphan" : "term", bytes,
           nowMs() - started);
    fflush(stdout);
  }
  munmap(region, capBytes);
  printf("ANONHOG free bytes=%zu ms=%" PRIu64 "\n", bytes, nowMs() - started);
  printf("ANONHOG_END rc=%d\n", rc);
  fflush(stdout);
  return rc;
}
