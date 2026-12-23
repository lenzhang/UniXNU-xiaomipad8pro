// SPDX-License-Identifier: GPL-2.0-or-later
// fake_suite: a stand-in suite program for the conformance runner's self-test. It speaks three of the runner's formats and
// does what each case name says, so the runner's crash isolation, hang watchdog, resume and diff can be tested on the host.
//
//   fake_suite --gtest_list_tests                 gtest list of FAKE_CASES (comma list), each with "/Metal_<FAKE_ADAPTER>"
//   fake_suite --gtest_filter=A:B:C               gtest output for these cases, in order
//   fake_suite --one NAME                         one case, piglit style ("PIGLIT: {"result": ...}")
//   fake_suite --matrix-list                      "@@LIST name" for each of FAKE_CASES
//   fake_suite --matrix CASEFILE OUTDIR           "@@CASE" / "@@RESULT" lines, 16x16 RGBA8 readback files in OUTDIR
//   fake_suite --deqp-caselist-file=F --deqp-log-filename=Q   dEQP style: "Test case '...'.." on stdout, qpa records in Q
// Behaviour by name prefix (after "Suite."): Pass, Fail, Skip, Crash (SIGSEGV), Abort, Hang (no output, sleeps), Slow (1 s),
// PadFail / PadCrash / PadHang / PadSkip / PadPixel (only when FAKE_ROLE=pad; a pass otherwise), Stop (dEQP mode: fails and
// ends the run), Poison + PadAfter (PadAfter fails on the pad after a Poison case ran in the same process). FAKE_SETUP_CRASH=1: the gtest
// mode dies before its first case.
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int is_pad(void) {
  const char *r = getenv("FAKE_ROLE");
  return r && !strcmp(r, "pad");
}

static const char *body(const char *name) {
  const char *dot = strchr(name, '.');
  return dot ? dot + 1 : name;
}

static int starts(const char *s, const char *p) { return !strncmp(s, p, strlen(p)); }

static int poisoned;  // set by a Poison case: a later PadAfter case in the same process fails on the pad

// 0 pass, 1 fail, 2 skip; crashes and hangs do not return
static int behave(const char *name) {
  const char *b = body(name);
  int pad = is_pad();
  if (starts(b, "Poison")) { poisoned = 1; return 0; }
  if (starts(b, "Big")) {  // piglit-style chatter far over padside's 64 KB per case; the result comes last
    for (int i = 0; i < 4000; i++) printf("Testing subcase %d of a long run, with the chatter of a big test\n", i);
    return starts(b + 3, "Skip") ? 2 : starts(b + 3, "Fail") ? 1 : 0;
  }
  if (starts(b, "PadAfter")) return pad && poisoned ? 1 : 0;
  if (starts(b, "PadFail")) return pad ? 1 : 0;
  if (starts(b, "PadSkip")) return pad ? 2 : 0;
  if (starts(b, "PadCrash") && pad) raise(SIGSEGV);
  if (starts(b, "PadHang") && pad) for (;;) sleep(1);
  if (starts(b, "Pass") || starts(b, "Pad")) return 0;
  if (starts(b, "Fail")) return 1;
  if (starts(b, "Skip")) return 2;
  if (starts(b, "Crash")) raise(SIGSEGV);
  if (starts(b, "Abort")) abort();
  if (starts(b, "Hang")) for (;;) sleep(1);
  if (starts(b, "Slow")) { sleep(1); return 0; }
  return 1;
}

static char *cases_env(void) {
  const char *c = getenv("FAKE_CASES");
  return strdup(c ? c : "Fake.Pass1,Fake.Fail1,Fake.Skip1,Fake.Pass2");
}

static const char *adapter(void) {
  const char *a = getenv("FAKE_ADAPTER");
  return a ? a : "Mac_GPU";
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc >= 2 && !strcmp(argv[1], "--gtest_list_tests")) {
    char *c = cases_env(), *save = NULL, *last_suite = NULL;
    printf("Testing configuration (noise the parser must skip)\n  - \"Fake adapter\" - backend Metal\n");
    for (char *t = strtok_r(c, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
      char *dot = strchr(t, '.');
      if (!dot) continue;
      *dot = 0;
      if (!last_suite || strcmp(last_suite, t)) { printf("%s.\n", t); last_suite = t; }
      printf("  %s/Metal_%s  # GetParam() = Metal\n", dot + 1, adapter());
    }
    return 0;
  }
  if (argc >= 2 && starts(argv[1], "--gtest_filter=")) {
    if (getenv("FAKE_SETUP_CRASH")) raise(SIGSEGV);  // dies before its first case (device setup failure)
    char *f = strdup(argv[1] + strlen("--gtest_filter=")), *save = NULL;
    int ran = 0, failed = 0;
    printf("[==========] Running tests\n");
    for (char *t = strtok_r(f, ":", &save); t; t = strtok_r(NULL, ":", &save)) {
      printf("[ RUN      ] %s\n", t);
      fflush(stdout);
      int r = behave(t);
      ran++;
      if (r == 0) printf("[       OK ] %s (1 ms)\n", t);
      else if (r == 2) printf("fake.cc:1: Skipped\nunsupported on this adapter\n[  SKIPPED ] %s (0 ms)\n", t);
      else {
        failed++;
        /* gtest appends ", where GetParam() = ..." to FAILED lines of parameterized tests */
        if (strchr(t, '/')) printf("fake.cc:42: Failure\nExpected: 255, actual: %d\n[  FAILED  ] %s, where GetParam() = Fake GPU (2 ms)\n", 7 + ran, t);
        else printf("fake.cc:42: Failure\nExpected: 255, actual: %d\n[  FAILED  ] %s (2 ms)\n", 7 + ran, t);
      }
    }
    printf("[==========] %d tests from 1 test suite ran. (5 ms total)\n", ran);
    if (failed) printf("[  FAILED  ] %d tests, listed below:\n", failed);
    return failed ? 1 : 0;
  }
  if (argc >= 3 && !strcmp(argv[1], "--one")) {
    int r = behave(argv[2]);
    printf("PIGLIT: {\"result\": \"%s\" }%s", r == 0 ? "pass" : r == 2 ? "skip" : "fail",
           strstr(argv[2], "NoNL") ? "" : "\n");  // NoNL: no final newline
    return r == 1 ? 1 : 0;
  }
  if (argc >= 2 && !strcmp(argv[1], "--matrix-list")) {
    char *c = cases_env(), *save = NULL;
    for (char *t = strtok_r(c, ",", &save); t; t = strtok_r(NULL, ",", &save)) printf("@@LIST %s\n", t);
    return 0;
  }
  if (argc >= 4 && !strcmp(argv[1], "--matrix")) {
    FILE *cf = fopen(argv[2], "r");
    char line[512];
    int n = 0;
    if (!cf) return 2;
    while (fgets(line, sizeof line, cf)) {
      line[strcspn(line, "\r\n")] = 0;
      if (!line[0]) continue;
      printf("@@CASE %s\n", line);
      fflush(stdout);
      int r = behave(line);
      unsigned char px[16 * 16 * 4];
      for (int i = 0; i < (int)sizeof px; i++) px[i] = (unsigned char)(i * 7);
      if (is_pad() && starts(body(line), "PadPixel")) px[100] ^= 0x80;  // one pixel far off
      if (is_pad() && starts(body(line), "PadNoise")) px[101] += 1;      // within tolerance
      char path[1024], raw[64];
      snprintf(raw, sizeof raw, "c%04d.raw", n++);
      snprintf(path, sizeof path, "%s/%s", argv[3], raw);
      FILE *o = fopen(path, "wb");
      if (o) { fwrite(px, 1, sizeof px, o); fclose(o); }
      printf("@@RESULT %s status=%s ms=1 w=16 h=16 fmt=rgba8unorm tol=u8:2:0 raw=%s hash=%08x msg=fake\n", line,
             r == 0 ? "ok" : r == 2 ? "unsupported" : "error", raw, (unsigned)px[100] * 31u + px[101]);
    }
    fclose(cf);
    return 0;
  }
  if (argc >= 3 && starts(argv[1], "--deqp-caselist-file=") && starts(argv[2], "--deqp-log-filename=")) {
    FILE *cf = fopen(argv[1] + strlen("--deqp-caselist-file="), "r");
    FILE *q = fopen(argv[2] + strlen("--deqp-log-filename="), "w");
    char line[512];
    if (!cf || !q) return 2;
    setvbuf(q, NULL, _IONBF, 0);  // a crash leaves the open record in the log, as dEQP's own writer does
    fprintf(q, "#sessionInfo targetName \"fake\"\n#beginSession\n");
    while (fgets(line, sizeof line, cf)) {
      line[strcspn(line, "\r\n")] = 0;
      if (!line[0]) continue;
      printf("Test case '%s'..\n", line);
      fprintf(q, "\n#beginTestCaseResult %s\n<TestCaseResult CasePath=\"%s\">\n", line, line);
      int r = behave(line);
      const char *code = r == 0 ? "Pass" : r == 2 ? "NotSupported" : "Fail";
      printf("  %s (%s)\n", code, r == 1 ? "Image comparison failed" : code);
      fprintf(q, " <Result StatusCode=\"%s\">%s</Result>\n</TestCaseResult>\n#endTestCaseResult\n", code,
              r == 1 ? "Image comparison failed" : code);
      if (starts(body(line), "Stop")) {  // dEQP ends the whole run after a device loss
        printf("Test run was ABORTED!\n");
        break;
      }
    }
    fprintf(q, "#endSession\n");
    fclose(q);
    fclose(cf);
    return 0;
  }
  fprintf(stderr, "usage: fake_suite --gtest_list_tests | --gtest_filter=... | --one NAME | --matrix-list | --matrix F D\n");
  return 64;
}
