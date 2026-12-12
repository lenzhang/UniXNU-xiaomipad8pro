// SPDX-License-Identifier: GPL-2.0-or-later
// oryon_isa_stream_bench: SM8750 Oryon ISA and memory-bandwidth microbenchmark for the native macOS on piano (the prod-bench
// kit, 2026-12-11). One standalone arm64 binary: no device access, no privileges, no network, no Apple-private API.
// It keeps three things apart that an application feature string (Geekbench's) mixes together:
//   ADVERTISED   what the kernel says: every sysctl under hw.optional (the hw.optional.arm.FEAT_* names and the legacy
//                hw.optional.* spellings), enumerated at run time and read one by one.
//   TESTED_EL0   what this process may really execute: each optional family runs a known-answer kernel at EL0 behind a
//                SIGILL/SIGBUS/SIGSEGV sigsetjmp guard, on every thread of a pool at once, and
//                the answer is compared with a scalar C reference. pass = the answer matches; exec = the instruction ran but has
//                no answer to compare (sb, ldapr, ...); mismatch = it ran and the answer is wrong; SIGILL = trapped; skipped =
//                not advertised and --probe-el0 was not given. A kernel runs its throughput loop only after pass or exec.
//   THROUGHPUT   Gop/s of the SIMD and crypto families, the LSE round-trip latency between every pair of workers, and STREAM
//                Copy/Scale/Add/Triad on one thread and on all threads (GB/s, decimal).
// Limits, on purpose: no SVE/SME (streaming mode is not enabled), LSE2 and DIT are advertised-only (their tests are
// multi-copy-atomicity and interrupt-latency measurements, not one instruction), and the cluster of a thread is inferred from
// its measured clock (a dependent-add chain, one add per cycle), because macOS has no API that names the running CPU.
// Lines: "ISA feature=NAME advertised=yes|no|absent tested_el0=PASS|EXEC|MISMATCH|SIGILL|SKIPPED threads=k/n sysctl=NAME=VALUE ..."
//        "OPT hw.optional.NAME=VALUE", "TPUT name=NAME unit=FLOP|OP|BYTE threads=N gops_best=N gops_median=N gbs_best=N status=ok|skip",
//        "LSE pair=A,B ns=N clk_a_mhz=N clk_b_mhz=N class=same|cross|unknown",
//        "STREAM kernel=NAME threads=N gbps_best=N gbps_median=N verify=ok|FAIL", "ORYON_END rc=N".
//   rc 0 = every advertised family passed its known answer; 1 = one did not (or the self-test failed); 2 = usage or output error.
// Build: clang -arch arm64 -O3 -Wall -Wextra -o oryon_isa_stream_bench oryon_isa_stream_bench.c
//   --json [FILE]      also write one JSON object: to FILE, or to stdout (then the table goes only to --out FILE, else it is dropped)
//   --probe-el0        run the known-answer kernels of the unadvertised families too (the guard turns a trap into SIGILL)
//   --threads N        pool size for the kernels, the LSE pairs and the all-thread STREAM (default: every online CPU)
//   --repeat N         timing repeats per kernel and STREAM case, best and median are kept (default 5)
//   --budget-ms N      calibration target per timing repeat (default 300); --quick uses 40, 2 repeats and a 16 MiB STREAM
//   --stream-mib N     bytes per STREAM array, three arrays (default 512)
//   --no-throughput --no-lse --no-stream --self-test (the reference implementations against published answers, then --quick)
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define VERSION "1.1"
#define NELEM(a) (sizeof(a) / sizeof((a)[0]))

/* The integrated assembler checks inline asm against the features of the command line, not against the target attribute
 * of the surrounding function, and a plain "clang -arch arm64" leaves some of the families this file probes out (bf16,
 * i8mm, frintts, the ldapur form of lrcpc2). Open them once for the whole file: every optional instruction must
 * assemble on any build host, because whether it executes is exactly what the run-time guard finds out. The C code the
 * compiler generates stays on the baseline features; only the kernel functions carry a target attribute. */
__asm__(".arch armv8.6-a\n\t.arch_extension bf16\n\t.arch_extension i8mm");

static double now_s(void)
{
  static mach_timebase_info_data_t tb;
  if (!tb.denom) mach_timebase_info(&tb);
  return (double)mach_absolute_time() * tb.numer / tb.denom * 1e-9;
}

/* ---- growable text and the JSON writer (no library) ------------------------------------------------------------------ */
struct buf { char *p; size_t n, cap; };

static void bput(struct buf *b, const char *s, size_t n)
{
  if (b->n + n + 1 > b->cap) {
    b->cap = (b->n + n + 1) * 2 + 256;
    b->p = realloc(b->p, b->cap);
    if (!b->p) { fprintf(stderr, "oryon: out of memory\n"); exit(2); }
  }
  memcpy(b->p + b->n, s, n);
  b->n += n;
  b->p[b->n] = 0;
}

static __attribute__((format(printf, 2, 3))) void bfmt(struct buf *b, const char *fmt, ...)
{
  char tmp[512];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
  va_end(ap);
  if (n < 0) n = 0;
  if (n > (int)sizeof tmp - 1) n = (int)sizeof tmp - 1;   /* a line longer than tmp is cut, never read past it */
  bput(b, tmp, (size_t)n);
}

static void bs(struct buf *b, const char *s) { bput(b, s, strlen(s)); }

static void bjson_str(struct buf *b, const char *s)
{
  bput(b, "\"", 1);
  for (; *s; ++s) {
    unsigned char c = (unsigned char)*s;
    if (c == '"' || c == '\\') { char q[2] = { (char)c, 0 }; bput(b, "\\", 1); bput(b, q, 1); }
    else if (c < 0x20 || c >= 0x7f) bfmt(b, "\\u%04x", c);   /* Latin-1 escapes: always valid JSON */
    else bput(b, (const char *)&c, 1);
  }
  bput(b, "\"", 1);
}

/* ---- sysctl ---------------------------------------------------------------------------------------------------------------- */
/* A sysctl as text. 0 = out holds it NUL-terminated without a trailing newline, -1 = no such OID or a value that does
 * not fit. Integer OIDs answer their binary value (an int of 4 bytes, an int64 of 8), so the size is asked for first
 * and such answers are printed in decimal. */
static int sysctl_cstr(const char *name, char *out, size_t cap)
{
  size_t len = 0;
  if (sysctlbyname(name, NULL, &len, NULL, 0) != 0) return -1;
  if (len <= 8) {
    unsigned char raw[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    if (sysctlbyname(name, raw, &len, NULL, 0) != 0) return -1;
    int64_t v = 0;
    if (len == 1) v = (int8_t)raw[0];
    else if (len == 2) v = (int16_t)(raw[0] | raw[1] << 8);
    else if (len == 4) v = (int32_t)((uint32_t)raw[0] | (uint32_t)raw[1] << 8 | (uint32_t)raw[2] << 16 | (uint32_t)raw[3] << 24);
    else if (len == 8) memcpy(&v, raw, 8);
    else return -1;
    snprintf(out, cap, "%" PRId64, v);
    return 0;
  }
  // The CPU state OID returns its full allocation size on the sizing call.
  unsigned char raw[4096];
  if (len > sizeof raw) return -1;
  if (sysctlbyname(name, raw, &len, NULL, 0) != 0) return -1;
  size_t plain = len;
  while (plain && raw[plain - 1] == 0) --plain;
  int text = 1;
  for (size_t i = 0; i < plain; ++i) text &= raw[i] >= 0x20 && raw[i] < 0x7f;
  if (!text) {   /* an opaque blob (hw.optional.arm.caps on some builds): lower-case hex, never raw bytes */
    if (len * 2 + 3 > cap) return -1;
    char *o = out;
    *o++ = '0';
    *o++ = 'x';
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; ++i) {
      *o++ = hex[raw[i] >> 4];
      *o++ = hex[raw[i] & 15];
    }
    *o = 0;
    return 0;
  }
  if (plain + 1 > cap) return -1;
  memcpy(out, raw, plain);
  out[plain] = 0;
  len = plain;
  while (len && (out[len - 1] == '\n' || out[len - 1] == ' ')) out[--len] = 0;
  if (!len) { out[0] = '0'; out[1] = 0; }
  return 0;
}

/* An integer sysctl, whatever width the OID has. 0 = *out is the value, -1 = no such OID or not an integer. */
static int sysctl_i64(const char *name, int64_t *out)
{
  char tmp[64], *end = NULL;
  if (sysctl_cstr(name, tmp, sizeof tmp) != 0) return -1;
  const long long v = strtoll(tmp, &end, 10);
  if (end == tmp || *end) return -1;
  *out = v;
  return 0;
}

static int64_t host_int(const char *name, int64_t fallback)
{
  int64_t v;
  return sysctl_i64(name, &v) == 0 ? v : fallback;
}

static void host_str(const char *name, char *out, size_t cap, const char *fallback)
{
  if (sysctl_cstr(name, out, cap) != 0) snprintf(out, cap, "%s", fallback);
}

/* One hw.optional leaf with its printed value. numeric says the value is one decimal integer (the x86 leaves and sme_max_svl_b
 * included; hw.optional.arm.caps is a 64-bit integer and is kept as its signed decimal text). */
struct opt { char name[72]; char value[32]; int numeric; };
struct optlist { struct opt *v; size_t n; };

static int opt_cmp(const void *a, const void *b)
{
  return strcmp(((const struct opt *)a)->name, ((const struct opt *)b)->name);
}

/* Every leaf under hw.optional, by name. XNU has no documented C call that walks the tree, so the list comes from the
 * system's own /usr/sbin/sysctl -a -N (names only); each name is then read with sysctlbyname, so the value never
 * comes from the child. Without an answer (no system tool on the image) a fixed list of the ARM names is tried and
 * the kernel keeps the last word on which of them exist. */
static const char *const kOptCandidates[] = {
    "hw.optional.arm.AdvSIMD", "hw.optional.arm.AdvSIMD_HPFPCvt", "hw.optional.arm.FEAT_AES",
    "hw.optional.arm.FEAT_AFP", "hw.optional.arm.FEAT_BF16", "hw.optional.arm.FEAT_BTI", "hw.optional.arm.FEAT_CPA",
    "hw.optional.arm.FEAT_CPA2", "hw.optional.arm.FEAT_CRC32", "hw.optional.arm.FEAT_CSSC",
    "hw.optional.arm.FEAT_CSV2", "hw.optional.arm.FEAT_CSV3", "hw.optional.arm.FEAT_DIT", "hw.optional.arm.FEAT_DPB",
    "hw.optional.arm.FEAT_DPB2", "hw.optional.arm.FEAT_DotProd", "hw.optional.arm.FEAT_EBF16",
    "hw.optional.arm.FEAT_ECV", "hw.optional.arm.FEAT_FAMINMAX", "hw.optional.arm.FEAT_FCMA",
    "hw.optional.arm.FEAT_FHM", "hw.optional.arm.FEAT_FP16", "hw.optional.arm.FEAT_FP8", "hw.optional.arm.FEAT_FPAC",
    "hw.optional.arm.FEAT_FPACCOMBINE", "hw.optional.arm.FEAT_FPMR", "hw.optional.arm.FEAT_FRINTTS",
    "hw.optional.arm.FEAT_FlagM", "hw.optional.arm.FEAT_FlagM2", "hw.optional.arm.FEAT_HBC",
    "hw.optional.arm.FEAT_I8MM", "hw.optional.arm.FEAT_JSCVT", "hw.optional.arm.FEAT_LRCPC",
    "hw.optional.arm.FEAT_LRCPC2", "hw.optional.arm.FEAT_LSE", "hw.optional.arm.FEAT_LSE2",
    "hw.optional.arm.FEAT_LUT", "hw.optional.arm.FEAT_MTE", "hw.optional.arm.FEAT_MTE2", "hw.optional.arm.FEAT_MTE3",
    "hw.optional.arm.FEAT_MTE4", "hw.optional.arm.FEAT_MTE_ASYNC", "hw.optional.arm.FEAT_MTE_CANONICAL_TAGS",
    "hw.optional.arm.FEAT_MTE_NO_ADDRESS_TAGS", "hw.optional.arm.FEAT_MTE_STORE_ONLY", "hw.optional.arm.FEAT_PACIMP",
    "hw.optional.arm.FEAT_PAuth", "hw.optional.arm.FEAT_PAuth2", "hw.optional.arm.FEAT_PAuth_LR",
    "hw.optional.arm.FEAT_PMULL", "hw.optional.arm.FEAT_RDM", "hw.optional.arm.FEAT_RPRES", "hw.optional.arm.FEAT_SB",
    "hw.optional.arm.FEAT_SHA1", "hw.optional.arm.FEAT_SHA256", "hw.optional.arm.FEAT_SHA3",
    "hw.optional.arm.FEAT_SHA512", "hw.optional.arm.FEAT_SME", "hw.optional.arm.FEAT_SME2",
    "hw.optional.arm.FEAT_SME2p1", "hw.optional.arm.FEAT_SME_B16B16", "hw.optional.arm.FEAT_SME_F16F16",
    "hw.optional.arm.FEAT_SME_F64F64", "hw.optional.arm.FEAT_SME_F8F16", "hw.optional.arm.FEAT_SME_F8F32",
    "hw.optional.arm.FEAT_SME_I16I64", "hw.optional.arm.FEAT_SME_LUTv2", "hw.optional.arm.FEAT_SPECRES",
    "hw.optional.arm.FEAT_SPECRES2", "hw.optional.arm.FEAT_SSBS", "hw.optional.arm.FEAT_SVE_B16B16",
    "hw.optional.arm.FEAT_WFxT", "hw.optional.arm.FP_SyncExceptions", "hw.optional.arm.SME_B16F32",
    "hw.optional.arm.SME_BI32I32", "hw.optional.arm.SME_F16F32", "hw.optional.arm.SME_F32F32",
    "hw.optional.arm.SME_I16I32", "hw.optional.arm.SME_I8I32", "hw.optional.arm.caps",
    "hw.optional.arm.sme_max_svl_b", "hw.optional.arm64", "hw.optional.armv8_1_atomics", "hw.optional.armv8_2_fhm",
    "hw.optional.armv8_2_sha3", "hw.optional.armv8_2_sha512", "hw.optional.armv8_3_compnum",
    "hw.optional.armv8_crc32", "hw.optional.armv8_gpi", "hw.optional.breakpoint", "hw.optional.floatingpoint",
    "hw.optional.neon", "hw.optional.neon_fp16", "hw.optional.neon_hpfp", "hw.optional.ucnormal_mem",
    "hw.optional.watchpoint",
};

static void opt_add(struct optlist *list, const char *name)
{
  struct opt o;
  memset(&o, 0, sizeof o);
  snprintf(o.name, sizeof o.name, "%s", name);
  if (sysctl_cstr(o.name, o.value, sizeof o.value) != 0) return;
  char *end = NULL;
  (void)strtoll(o.value, &end, 10);
  o.numeric = end && end != o.value && !*end;
  struct opt *grown = realloc(list->v, (list->n + 1) * sizeof *list->v);
  if (!grown) return;
  list->v = grown;
  list->v[list->n++] = o;
}

static void enum_hw_optional(struct optlist *list)
{
  FILE *pipe = popen("/usr/sbin/sysctl -a -N hw.optional 2>/dev/null", "r");
  if (pipe) {
    char line[160];
    while (fgets(line, sizeof line, pipe)) {
      const size_t len = strlen(line);
      if (len < 12 || strncmp(line, "hw.optional.", 12) != 0) continue;
      if (line[len - 1] != '\n') { int ch; while ((ch = fgetc(pipe)) != EOF && ch != '\n') {} continue; }
      line[len - 1] = 0;
      opt_add(list, line);
    }
    pclose(pipe);
  }
  if (!list->n)
    for (size_t i = 0; i < NELEM(kOptCandidates); ++i) opt_add(list, kOptCandidates[i]);
  qsort(list->v, list->n, sizeof *list->v, opt_cmp);
}

static const char *opt_value(const struct optlist *list, const char *name)
{
  for (size_t i = 0; i < list->n; ++i)
    if (strcmp(list->v[i].name, name) == 0) return list->v[i].value;
  return NULL;
}

/* 1 = advertised (a sysctl of the family answered 1), 0 = every present sysctl answered 0, -1 = no sysctl of it exists. */
static int opt_advertised(const struct optlist *list, const char *const *names, size_t count)
{
  int any = 0;
  for (size_t i = 0; i < count; ++i) {
    const char *v = opt_value(list, names[i]);
    if (!v) continue;
    any = 1;
    if (strcmp(v, "1") == 0) return 1;
  }
  return any ? 0 : -1;
}
/* ---- scalar references: plain C written from the definitions; --self-test checks them against published answers ------- */
static float h2f(uint16_t h)   /* binary16 -> float */
{
  const uint32_t sign = (uint32_t)(h & 0x8000) << 16, e = (h >> 10) & 0x1f, frac = h & 0x3ff;
  uint32_t x = sign;
  if (e == 0x1f) x = sign | 0x7f800000 | (frac << 13);
  else if (e) x = sign | ((e - 15 + 127) << 23) | (frac << 13);
  else if (frac) {   /* a binary16 subnormal */
    uint32_t f = frac;
    int e2 = 127 - 14;
    while (!(f & 0x400)) { f <<= 1; --e2; }
    x = sign | ((uint32_t)e2 << 23) | ((f & 0x3ff) << 13);
  }
  float r;
  memcpy(&r, &x, 4);
  return r;
}

static uint16_t f2h(float f)   /* float -> binary16, round to nearest even; the test values are normal and finite */
{
  uint32_t x;
  memcpy(&x, &f, 4);
  const uint32_t sign = (x >> 16) & 0x8000;
  const uint32_t e = (x >> 23) & 0xff;
  if (!e) return sign;
  if (e > 142) return sign | 0x7c00;   /* 2^16 and up does not fit */
  uint32_t sig = (x & 0x7fffff) | 0x800000, ex = e - 127 + 15;
  sig = (sig + 0x0fff + ((sig >> 13) & 1)) >> 13;
  if (sig & 0x800) { sig >>= 1; ++ex; }
  if (ex >= 0x1f) return (uint16_t)(sign | 0x7c00);
  return (uint16_t)(sign | (ex << 10) | (sig & 0x3ff));
}

static float bf2f(uint16_t b) { uint32_t x = (uint32_t)b << 16; float f; memcpy(&f, &x, 4); return f; }

static uint32_t u32f(float f) { uint32_t x; memcpy(&x, &f, 4); return x; }   /* also used by f2bf below */

static uint16_t f2bf(float f)   /* float -> bfloat16, round to nearest even (the test values are exact) */
{
  uint32_t x = u32f(f);
  x += 0x7fffu + ((x >> 16) & 1u);
  return (uint16_t)(x >> 16);
}

/* AES-128 (FIPS-197): the S-box is computed from its definition (inverse in GF(2^8), then the affine map), nothing is typed in. */
static uint8_t gf_mul(uint8_t a, uint8_t b)
{
  uint8_t r = 0;
  for (int i = 0; i < 8; ++i) {
    if (b & 1) r ^= a;
    a = (uint8_t)((a << 1) ^ ((a & 0x80) ? 0x1b : 0));
    b >>= 1;
  }
  return r;
}

static void aes_sbox(uint8_t s[256])
{
  for (int x = 0; x < 256; ++x) {
    uint8_t inv = 0;
    for (int y = 1; y < 256; ++y)
      if (gf_mul((uint8_t)x, (uint8_t)y) == 1) { inv = (uint8_t)y; break; }
    uint8_t r = (uint8_t)(0x63 ^ inv), t = inv;   /* the affine map: c ^ x ^ x<<<1 ^ x<<<2 ^ x<<<3 ^ x<<<4 */
    for (int i = 0; i < 4; ++i) { t = (uint8_t)((t << 1) | (t >> 7)); r ^= t; }
    s[x] = r;
  }
}

static void aes128_expand(const uint8_t key[16], uint8_t rk[176])
{
  static const uint8_t rcon[10] = { 1, 2, 4, 8, 16, 32, 64, 128, 0x1b, 0x36 };
  uint8_t s[256];
  aes_sbox(s);
  memcpy(rk, key, 16);
  for (int i = 4; i < 44; ++i) {
    uint8_t t[4];
    memcpy(t, rk + (i - 1) * 4, 4);
    if (i % 4 == 0) {
      const uint8_t first = t[0];
      t[0] = s[t[1]] ^ rcon[i / 4 - 1]; t[1] = s[t[2]]; t[2] = s[t[3]]; t[3] = s[first];
    }
    for (int j = 0; j < 4; ++j) rk[i * 4 + j] = rk[(i - 4) * 4 + j] ^ t[j];
  }
}

static void aes128_encrypt(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16])
{
  uint8_t s[256], st[16];
  aes_sbox(s);
  for (int i = 0; i < 16; ++i) st[i] = in[i] ^ rk[i];
  for (int round = 1; round <= 10; ++round) {
    uint8_t t[16];
    for (int i = 0; i < 16; ++i) t[i] = s[st[i]];                                   /* SubBytes */
    for (int c = 0; c < 4; ++c)                                                     /* ShiftRows: column-major state */
      for (int r = 0; r < 4; ++r) st[r + 4 * c] = t[r + 4 * ((c + r) & 3)];
    if (round < 10)
      for (int c = 0; c < 4; ++c) {                                                 /* MixColumns */
        uint8_t *p = st + 4 * c;
        for (int r = 0; r < 4; ++r)
          t[r] = (uint8_t)(gf_mul(p[r], 2) ^ gf_mul(p[(r + 1) & 3], 3) ^ p[(r + 2) & 3] ^ p[(r + 3) & 3]);
        memcpy(p, t, 4);
      }
    for (int i = 0; i < 16; ++i) st[i] ^= rk[round * 16 + i];
  }
  memcpy(out, st, 16);
}

static const uint32_t K256[64] = {
  0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
  0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
  0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
  0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
  0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
  0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
  0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
  0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
static const uint32_t H256[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
static const uint64_t K512[80] = {
  0x428a2f98d728ae22, 0x7137449123ef65cd, 0xb5c0fbcfec4d3b2f, 0xe9b5dba58189dbbc, 0x3956c25bf348b538,
  0x59f111f1b605d019, 0x923f82a4af194f9b, 0xab1c5ed5da6d8118, 0xd807aa98a3030242, 0x12835b0145706fbe,
  0x243185be4ee4b28c, 0x550c7dc3d5ffb4e2, 0x72be5d74f27b896f, 0x80deb1fe3b1696b1, 0x9bdc06a725c71235,
  0xc19bf174cf692694, 0xe49b69c19ef14ad2, 0xefbe4786384f25e3, 0x0fc19dc68b8cd5b5, 0x240ca1cc77ac9c65,
  0x2de92c6f592b0275, 0x4a7484aa6ea6e483, 0x5cb0a9dcbd41fbd4, 0x76f988da831153b5, 0x983e5152ee66dfab,
  0xa831c66d2db43210, 0xb00327c898fb213f, 0xbf597fc7beef0ee4, 0xc6e00bf33da88fc2, 0xd5a79147930aa725,
  0x06ca6351e003826f, 0x142929670a0e6e70, 0x27b70a8546d22ffc, 0x2e1b21385c26c926, 0x4d2c6dfc5ac42aed,
  0x53380d139d95b3df, 0x650a73548baf63de, 0x766a0abb3c77b2a8, 0x81c2c92e47edaee6, 0x92722c851482353b,
  0xa2bfe8a14cf10364, 0xa81a664bbc423001, 0xc24b8b70d0f89791, 0xc76c51a30654be30, 0xd192e819d6ef5218,
  0xd69906245565a910, 0xf40e35855771202a, 0x106aa07032bbd1b8, 0x19a4c116b8d2d0c8, 0x1e376c085141ab53,
  0x2748774cdf8eeb99, 0x34b0bcb5e19b48a8, 0x391c0cb3c5c95a63, 0x4ed8aa4ae3418acb, 0x5b9cca4f7763e373,
  0x682e6ff3d6b2b8a3, 0x748f82ee5defb2fc, 0x78a5636f43172f60, 0x84c87814a1f0ab72, 0x8cc702081a6439ec,
  0x90befffa23631e28, 0xa4506cebde82bde9, 0xbef9a3f7b2c67915, 0xc67178f2e372532b, 0xca273eceea26619c,
  0xd186b8c721c0c207, 0xeada7dd6cde0eb1e, 0xf57d4f7fee6ed178, 0x06f067aa72176fba, 0x0a637dc5a2c898a6,
  0x113f9804bef90dae, 0x1b710b35131c471b, 0x28db77f523047d84, 0x32caab7b40c72493, 0x3c9ebe0a15c9bebc,
  0x431d67c49c100d4c, 0x4cc5d4becb3e42b6, 0x597f299cfc657e2a, 0x5fcb6fab3ad6faec, 0x6c44198c4a475817 };
static const uint64_t H512[8] = { 0x6a09e667f3bcc908, 0xbb67ae8584caa73b, 0x3c6ef372fe94f82b, 0xa54ff53a5f1d36f1,
                                  0x510e527fade682d1, 0x9b05688c2b3e6c1f, 0x1f83d9abfb41bd6b, 0x5be0cd19137e2179 };

static uint32_t ror32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static uint64_t ror64(uint64_t x, int n) { return (x >> n) | (x << (64 - n)); }

/* One SHA-256 or SHA-512 compression: st += f(st, padded block) (FIPS-180-4 section 6). */
static void sha256_ref(uint32_t st[8], const uint8_t p[64])
{
  uint32_t w[64], v[8];
  for (int i = 0; i < 8; ++i) v[i] = st[i];
  for (int i = 0; i < 16; ++i)
    w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
  for (int i = 16; i < 64; ++i) {
    const uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    const uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  for (int i = 0; i < 64; ++i) {
    const uint32_t S1 = ror32(v[4], 6) ^ ror32(v[4], 11) ^ ror32(v[4], 25), ch = (v[4] & v[5]) ^ (~v[4] & v[6]);
    const uint32_t t1 = v[7] + S1 + ch + K256[i] + w[i];
    const uint32_t S0 = ror32(v[0], 2) ^ ror32(v[0], 13) ^ ror32(v[0], 22), mj = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]);
    const uint32_t t2 = S0 + mj;
    memmove(v + 1, v, 7 * sizeof *v);
    v[0] = t1 + t2;
    v[4] += t1;
  }
  for (int i = 0; i < 8; ++i) st[i] += v[i];
}

static void sha512_ref(uint64_t st[8], const uint8_t p[128])
{
  uint64_t w[80], v[8];
  for (int i = 0; i < 8; ++i) v[i] = st[i];
  for (int i = 0; i < 16; ++i) {
    uint64_t x = 0;
    for (int j = 0; j < 8; ++j) x = x << 8 | p[8 * i + j];
    w[i] = x;
  }
  for (int i = 16; i < 80; ++i) {
    const uint64_t s0 = ror64(w[i - 15], 1) ^ ror64(w[i - 15], 8) ^ (w[i - 15] >> 7);
    const uint64_t s1 = ror64(w[i - 2], 19) ^ ror64(w[i - 2], 61) ^ (w[i - 2] >> 6);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  for (int i = 0; i < 80; ++i) {
    const uint64_t S1 = ror64(v[4], 14) ^ ror64(v[4], 18) ^ ror64(v[4], 41), ch = (v[4] & v[5]) ^ (~v[4] & v[6]);
    const uint64_t t1 = v[7] + S1 + ch + K512[i] + w[i];
    const uint64_t S0 = ror64(v[0], 28) ^ ror64(v[0], 34) ^ ror64(v[0], 39), mj = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]);
    const uint64_t t2 = S0 + mj;
    memmove(v + 1, v, 7 * sizeof *v);
    v[0] = t1 + t2;
    v[4] += t1;
  }
  for (int i = 0; i < 8; ++i) st[i] += v[i];
}

/* One SHA-256 compression with the ARMv8 crypto instructions. sha256h produces the next four "a" values of a round
 * group and sha256h2 the next four "e" values; the latter still needs the previous "a..d", hence the copy. The
 * message ring holds four groups; group k is rebuilt in place from groups k, k+1, k+2, k+3 once it has been added
 * to its constants, so the fourth pass rebuilds groups that are never consumed. */
#define G256(s, s1, s2, s3) \
    "ld1 {v3.4s}, [%0], #16\n\t" \
    "add v3.4s, v3.4s, v" #s ".4s\n\t" \
    "mov v2.16b, v0.16b\n\t" \
    "sha256su0 v" #s ".4s, v" #s1 ".4s\n\t" \
    "sha256h q0, q1, v3.4s\n\t" \
    "sha256su1 v" #s ".4s, v" #s2 ".4s, v" #s3 ".4s\n\t" \
    "sha256h2 q1, q2, v3.4s\n\t"
__attribute__((target("+sha2")))
static void sha256_neon_block(uint32_t st[8], const uint8_t p[64])
{
  const uint32_t *kp = K256;
  __asm__ volatile(
      "ld1 {v0.4s-v1.4s}, [%1]\n\t"
      "mov v12.16b, v0.16b\n\tmov v13.16b, v1.16b\n\t"
      "ld1 {v8.4s-v11.4s}, [%2]\n\t"
      "rev32 v8.16b, v8.16b\n\trev32 v9.16b, v9.16b\n\trev32 v10.16b, v10.16b\n\trev32 v11.16b, v11.16b\n\t"
      "mov w9, #4\n"
      "1:\n\t"
      G256(8, 9, 10, 11) G256(9, 10, 11, 8) G256(10, 11, 8, 9) G256(11, 8, 9, 10)
      "subs w9, w9, #1\n\t"
      "b.ne 1b\n\t"
      "add v0.4s, v0.4s, v12.4s\n\tadd v1.4s, v1.4s, v13.4s\n\t"
      "st1 {v0.4s-v1.4s}, [%1]\n\t"
      : "+r"(kp)
      : "r"(st), "r"(p)
      : "memory", "v0", "v1", "v2", "v3", "v8", "v9", "v10", "v11", "v12", "v13", "w9", "cc");
}

/* One SHA-512 compression. sha512h yields the two T1 sums of a round pair and sha512h2 the two new "a" values;
 * (T1 of the second round, T1 of the first) added to (c, d) is the next (e, f). The five working registers rotate
 * their roles with period 5 and the eight message-pair registers with period 8, so the block is unrolled: each row
 * is (ab, cd, ef, gh, spare, then the ring slots holding group k, k+1, k+7, k+4, k+5). */
#define R512PRE(r1, r2, r3, a) \
    "ld1 {v7.2d}, [%0], #16\n\t" \
    "ext v5.16b, v" #r2 ".16b, v" #r3 ".16b, #8\n\t" \
    "ext v6.16b, v" #r1 ".16b, v" #r2 ".16b, #8\n\t" \
    "add v7.2d, v7.2d, v" #a ".2d\n\t" \
    "ext v7.16b, v7.16b, v7.16b, #8\n\t" \
    "add v" #r3 ".2d, v" #r3 ".2d, v7.2d\n\t"
#define SCH_A1(a, b, c, d, e) \
    "ext v7.16b, v" #d ".16b, v" #e ".16b, #8\n\t" \
    "sha512su0 v" #a ".2d, v" #b ".2d\n\t"
#define SCH_B1(a, b, c, d, e) "sha512su1 v" #a ".2d, v" #c ".2d, v7.2d\n\t"
#define SCH_A0(a, b, c, d, e) ""
#define SCH_B0(a, b, c, d, e) ""
#define R512(s, r0, r1, r2, r3, r4, a, b, c, d, e) \
    R512PRE(r1, r2, r3, a) SCH_A##s(a, b, c, d, e) \
    "sha512h q" #r3 ", q5, v6.2d\n\t" \
    SCH_B##s(a, b, c, d, e) \
    "add v" #r4 ".2d, v" #r1 ".2d, v" #r3 ".2d\n\t" \
    "sha512h2 q" #r3 ", q" #r1 ", v" #r0 ".2d\n\t"
__attribute__((target("+sha3")))
static void sha512_neon_block(uint64_t st[8], const uint8_t p[128])
{
  const uint64_t *kp = K512;
  const uint8_t *pp = p;
  __asm__ volatile(
      "ld1 {v0.2d-v3.2d}, [%2]\n\t"
      "mov v18.16b, v0.16b\n\tmov v19.16b, v1.16b\n\tmov v20.16b, v2.16b\n\tmov v21.16b, v3.16b\n\t"
      "ld1 {v8.2d-v11.2d}, [%1], #64\n\t"
      "ld1 {v12.2d-v15.2d}, [%1]\n\t"
      "rev64 v8.16b, v8.16b\n\trev64 v9.16b, v9.16b\n\trev64 v10.16b, v10.16b\n\trev64 v11.16b, v11.16b\n\t"
      "rev64 v12.16b, v12.16b\n\trev64 v13.16b, v13.16b\n\trev64 v14.16b, v14.16b\n\trev64 v15.16b, v15.16b\n\t"
      R512(1,0,1,2,3,4, 8,9,15,12,13)       R512(1,3,0,4,2,1, 9,10,8,13,14)
      R512(1,2,3,1,4,0, 10,11,9,14,15)       R512(1,4,2,0,1,3, 11,12,10,15,8)
      R512(1,1,4,3,0,2, 12,13,11,8,9)       R512(1,0,1,2,3,4, 13,14,12,9,10)
      R512(1,3,0,4,2,1, 14,15,13,10,11)       R512(1,2,3,1,4,0, 15,8,14,11,12)
      R512(1,4,2,0,1,3, 8,9,15,12,13)       R512(1,1,4,3,0,2, 9,10,8,13,14)
      R512(1,0,1,2,3,4, 10,11,9,14,15)       R512(1,3,0,4,2,1, 11,12,10,15,8)
      R512(1,2,3,1,4,0, 12,13,11,8,9)       R512(1,4,2,0,1,3, 13,14,12,9,10)
      R512(1,1,4,3,0,2, 14,15,13,10,11)       R512(1,0,1,2,3,4, 15,8,14,11,12)
      R512(1,3,0,4,2,1, 8,9,15,12,13)       R512(1,2,3,1,4,0, 9,10,8,13,14)
      R512(1,4,2,0,1,3, 10,11,9,14,15)       R512(1,1,4,3,0,2, 11,12,10,15,8)
      R512(1,0,1,2,3,4, 12,13,11,8,9)       R512(1,3,0,4,2,1, 13,14,12,9,10)
      R512(1,2,3,1,4,0, 14,15,13,10,11)       R512(1,4,2,0,1,3, 15,8,14,11,12)
      R512(1,1,4,3,0,2, 8,9,15,12,13)       R512(1,0,1,2,3,4, 9,10,8,13,14)
      R512(1,3,0,4,2,1, 10,11,9,14,15)       R512(1,2,3,1,4,0, 11,12,10,15,8)
      R512(1,4,2,0,1,3, 12,13,11,8,9)       R512(1,1,4,3,0,2, 13,14,12,9,10)
      R512(1,0,1,2,3,4, 14,15,13,10,11)       R512(1,3,0,4,2,1, 15,8,14,11,12)
      R512(0,2,3,1,4,0, 8,9,15,12,13)       R512(0,4,2,0,1,3, 9,10,8,13,14)
      R512(0,1,4,3,0,2, 10,11,9,14,15)       R512(0,0,1,2,3,4, 11,12,10,15,8)
      R512(0,3,0,4,2,1, 12,13,11,8,9)       R512(0,2,3,1,4,0, 13,14,12,9,10)
      R512(0,4,2,0,1,3, 14,15,13,10,11)       R512(0,1,4,3,0,2, 15,8,14,11,12)
      "add v0.2d, v0.2d, v18.2d\n\tadd v1.2d, v1.2d, v19.2d\n\t"
      "add v2.2d, v2.2d, v20.2d\n\tadd v3.2d, v3.2d, v21.2d\n\t"
      "st1 {v0.2d-v3.2d}, [%2]\n\t"
      : "+r"(kp), "+r"(pp)
      : "r"(st)
      : "memory", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11", "v12", "v13", "v14",
        "v15", "v18", "v19", "v20", "v21");
}
/* ---- the known-answer kernels --------------------------------------------------------------------------------------------- */
/* Every value below is exact in its format (small integers), so a reference in float arithmetic is exact too and no rounding
 * rule of an implementation can differ from it. */
struct inputs {
  uint32_t w[16];             /* pseudo-random words (integers, packed halves and bytes) */
  uint16_t h_a[8], h_b[8], h_acc[8], h_acc2[8];   /* binary16 */
  uint16_t bf_a[8], bf_b[8];
  uint32_t bf_acc[4];
  uint64_t d[4];              /* for pmull, fjcvtzs and frintts */
};
static struct inputs g_in;

static const float kSmall[8] = { 1.5f, -2.0f, 0.5f, 3.0f, 0.25f, 1.0f, -0.75f, 2.5f };
static const float kSmallB[8] = { 2.0f, 1.0f, -4.0f, 0.5f, 8.0f, -1.0f, 2.0f, 0.25f };
static const float kAcc[8] = { 1.0f, 0.5f, 10.0f, -3.0f, 0.125f, 2.0f, 0.0f, 4.0f };

static float f32(uint32_t x) { float f; memcpy(&f, &x, 4); return f; }

static void inputs_build(void)
{
  uint32_t s = 0x2545F491u;   /* xorshift32: a fixed stream, the same on every run */
  for (int i = 0; i < 16; ++i) { s ^= s << 13; s ^= s >> 17; s ^= s << 5; g_in.w[i] = s | 1u; }
  for (int i = 0; i < 8; ++i) {
    g_in.h_a[i] = f2h(kSmall[i]);
    g_in.h_b[i] = f2h(kSmallB[i]);
    g_in.h_acc[i] = f2h(kAcc[i]);
    g_in.h_acc2[i] = f2h(kAcc[i] * 0.5f);
    g_in.bf_a[i] = f2bf(kSmall[i]);
    g_in.bf_b[i] = f2bf(kSmallB[i]);
  }
  for (int i = 0; i < 4; ++i) g_in.bf_acc[i] = u32f(kAcc[i]);
  g_in.d[0] = 0x0123456789abcdefull;
  g_in.d[1] = 0xfedcba9876543210ull;
  g_in.d[2] = 0x000000003f800000ull;   /* the float 1.0 in its low word (fjcvtzs, frintts read the low 32 or 64 bits) */
  g_in.d[3] = 0xc020000000000000ull;   /* the float -2.5 in its low word */
}

#define V0_7 "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7"
#define LD3(a, b) "ld1 {v1.16b}, [%[a]]\n\tld1 {v2.16b}, [%[b]]\n\t"

/* baseline NEON: four word adds */
static void kat_neon(uint32_t *g)
{
  __asm__ volatile("ld1 {v1.4s}, [%[a]]\n\tld1 {v2.4s}, [%[b]]\n\tadd v0.4s, v1.4s, v2.4s\n\tst1 {v0.4s}, [%[g]]"
                   : : [g] "r"(g), [a] "r"(g_in.w), [b] "r"(g_in.w + 4) : "v0", "v1", "v2", "memory");
}
static void ref_neon(uint32_t *e) { for (int i = 0; i < 4; ++i) e[i] = g_in.w[i] + g_in.w[4 + i]; }

__attribute__((target("+fullfp16")))
static void kat_fp16(uint32_t *g)
{
  __asm__ volatile("ld1 {v1.8h}, [%[a]]\n\tld1 {v2.8h}, [%[b]]\n\tfadd v0.8h, v1.8h, v2.8h\n\tst1 {v0.8h}, [%[g]]\n\t"
                   "fmul v0.8h, v1.8h, v2.8h\n\tst1 {v0.8h}, [%[g2]]"
                   : : [g] "r"(g), [g2] "r"(g + 4), [a] "r"(g_in.h_a), [b] "r"(g_in.h_b) : "v0", "v1", "v2", "memory");
}
static void ref_fp16(uint32_t *e)
{
  uint16_t add[8], mul[8];
  for (int i = 0; i < 8; ++i) {
    add[i] = f2h(h2f(g_in.h_a[i]) + h2f(g_in.h_b[i]));
    mul[i] = f2h(h2f(g_in.h_a[i]) * h2f(g_in.h_b[i]));
  }
  memcpy(e, add, 16);
  memcpy(e + 4, mul, 16);
}

__attribute__((target("+fullfp16,+fp16fml")))
static void kat_fhm(uint32_t *g)
{
  __asm__ volatile("ld1 {v0.8h}, [%[c]]\n\t" LD3(a, b) "fmla v0.8h, v1.8h, v2.8h\n\tst1 {v0.8h}, [%[g]]"
                   : : [g] "r"(g), [c] "r"(g_in.h_acc), [a] "r"(g_in.h_a), [b] "r"(g_in.h_b) : "v0", "v1", "v2", "memory");
}
static void ref_fhm(uint32_t *e)
{
  uint16_t r[8];
  for (int i = 0; i < 8; ++i) r[i] = f2h(h2f(g_in.h_acc[i]) + h2f(g_in.h_a[i]) * h2f(g_in.h_b[i]));
  memcpy(e, r, 16);
}

__attribute__((target("+bf16")))
static void kat_bf16(uint32_t *g)
{
  __asm__ volatile("ld1 {v0.4s}, [%[c]]\n\t" LD3(a, b) "bfdot v0.4s, v1.8h, v2.8h\n\tst1 {v0.4s}, [%[g]]\n\t"
                   "ld1 {v0.4s}, [%[c]]\n\tbfmmla v0.4s, v1.8h, v2.8h\n\tst1 {v0.4s}, [%[g2]]"
                   : : [g] "r"(g), [g2] "r"(g + 4), [c] "r"(g_in.bf_acc), [a] "r"(g_in.bf_a), [b] "r"(g_in.bf_b)
                   : "v0", "v1", "v2", "memory");
}
static void ref_bf16(uint32_t *e)
{
  for (int i = 0; i < 4; ++i) e[i] = u32f(f32(g_in.bf_acc[i]) + bf2f(g_in.bf_a[2 * i]) * bf2f(g_in.bf_b[2 * i]) + bf2f(g_in.bf_a[2 * i + 1]) * bf2f(g_in.bf_b[2 * i + 1]));
  for (int r = 0; r < 2; ++r)   /* Vd[2r+c] += sum_k Vn[4r+k] * Vm[4c+k] */
    for (int c = 0; c < 2; ++c) {
      float s = f32(g_in.bf_acc[2 * r + c]);
      for (int k = 0; k < 4; ++k) s += bf2f(g_in.bf_a[4 * r + k]) * bf2f(g_in.bf_b[4 * c + k]);
      e[4 + 2 * r + c] = u32f(s);
    }
}

__attribute__((target("+i8mm")))
static void kat_i8mm(uint32_t *g)
{
  __asm__ volatile("ld1 {v0.4s}, [%[c]]\n\t" LD3(a, b) "smmla v0.4s, v1.16b, v2.16b\n\tst1 {v0.4s}, [%[g]]\n\t"
                   "ld1 {v0.4s}, [%[c]]\n\tummla v0.4s, v1.16b, v2.16b\n\tst1 {v0.4s}, [%[g2]]"
                   : : [g] "r"(g), [g2] "r"(g + 4), [c] "r"(g_in.w + 8), [a] "r"(g_in.w), [b] "r"(g_in.w + 4)
                   : "v0", "v1", "v2", "memory");
}
static void kat_i8mm_ref(uint32_t *e, int sign)
{   /* Vd[2r+c] += sum_k (s|u)8(Vn[8r+k]) * (s|u)8(Vm[8c+k]); the bytes come from w[0..3] and w[4..7] in memory order */
  const uint8_t *a = (const uint8_t *)g_in.w, *b = (const uint8_t *)(g_in.w + 4);
  for (int r = 0; r < 2; ++r)
    for (int c = 0; c < 2; ++c) {
      int32_t s = (int32_t)g_in.w[8 + 2 * r + c];
      for (int k = 0; k < 8; ++k) s += sign ? (int32_t)(int8_t)a[8 * r + k] * (int32_t)(int8_t)b[8 * c + k] : (int32_t)a[8 * r + k] * (int32_t)b[8 * c + k];
      e[sign ? 2 * r + c : 4 + 2 * r + c] = (uint32_t)s;
    }
}
static void ref_i8mm(uint32_t *e) { kat_i8mm_ref(e, 1); kat_i8mm_ref(e, 0); }

__attribute__((target("+dotprod")))
static void kat_dot(uint32_t *g)
{
  __asm__ volatile("ld1 {v0.4s}, [%[c]]\n\t" LD3(a, b) "sdot v0.4s, v1.16b, v2.16b\n\tst1 {v0.4s}, [%[g]]\n\t"
                   "ld1 {v0.4s}, [%[c]]\n\tudot v0.4s, v1.16b, v2.16b\n\tst1 {v0.4s}, [%[g2]]"
                   : : [g] "r"(g), [g2] "r"(g + 4), [c] "r"(g_in.w + 8), [a] "r"(g_in.w), [b] "r"(g_in.w + 4)
                   : "v0", "v1", "v2", "memory");
}
static void kat_dot_ref(uint32_t *e, int sign)
{
  const uint8_t *a = (const uint8_t *)g_in.w, *b = (const uint8_t *)(g_in.w + 4);
  for (int i = 0; i < 4; ++i) {
    int32_t s = (int32_t)g_in.w[8 + i];
    for (int k = 0; k < 4; ++k) s += sign ? (int32_t)(int8_t)a[4 * i + k] * (int32_t)(int8_t)b[4 * i + k] : (int32_t)a[4 * i + k] * (int32_t)b[4 * i + k];
    e[sign ? i : 4 + i] = (uint32_t)s;
  }
}
static void ref_dot(uint32_t *e) { kat_dot_ref(e, 1); kat_dot_ref(e, 0); }

__attribute__((target("+rdm")))
static void kat_rdm(uint32_t *g)
{
  __asm__ volatile("ld1 {v0.8h}, [%[c]]\n\t" LD3(a, b) "sqrdmlah v0.8h, v1.8h, v2.8h\n\tst1 {v0.8h}, [%[g]]"
                   : : [g] "r"(g), [c] "r"(g_in.w + 8), [a] "r"(g_in.w), [b] "r"(g_in.w + 4) : "v0", "v1", "v2", "memory");
}
static void ref_rdm(uint32_t *e)
{   /* Vd[i] = sat16(Vd[i] + ((Vn[i] * Vm[i] + 2^14) >> 15)) on signed 16-bit halves in memory order */
  const int16_t *a = (const int16_t *)g_in.w, *b = (const int16_t *)(g_in.w + 4), *c = (const int16_t *)(g_in.w + 8);
  int16_t r[8];
  for (int i = 0; i < 8; ++i) {
    const int32_t m = ((int32_t)a[i] * (int32_t)b[i] + 0x4000) >> 15, s = (int32_t)c[i] + m;
    r[i] = (int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s);
  }
  memcpy(e, r, 16);
}

/* FCMLA and FCADD take fp16 pairs in the .8h form (the .4s form is single precision: two complex fp32 per register). The #rot
 * turns the second operand by 0, 90, 180 or 270 degrees before the multiply or add. */
__attribute__((target("+fullfp16,+fp16fml")))
static void kat_fcma(uint32_t *g)
{
  __asm__ volatile("ld1 {v0.8h}, [%[c]]\n\t" LD3(a, b) "fcmla v0.8h, v1.8h, v2.8h, #0\n\tst1 {v0.8h}, [%[g]]\n\t"
                   "ld1 {v0.8h}, [%[c]]\n\tfcmla v0.8h, v1.8h, v2.8h, #90\n\tst1 {v0.8h}, [%[g2]]\n\t"
                   "ld1 {v0.8h}, [%[c]]\n\tfcmla v0.8h, v1.8h, v2.8h, #180\n\tst1 {v0.8h}, [%[g3]]\n\t"
                   "fcadd v0.8h, v1.8h, v2.8h, #90\n\tst1 {v0.8h}, [%[g4]]\n\t"
                   "fcadd v0.8h, v1.8h, v2.8h, #270\n\tst1 {v0.8h}, [%[g5]]"
                   : : [g] "r"(g), [g2] "r"(g + 4), [g3] "r"(g + 8), [g4] "r"(g + 12), [g5] "r"(g + 16),
                       [c] "r"(g_in.h_acc), [a] "r"(g_in.h_a), [b] "r"(g_in.h_b) : "v0", "v1", "v2", "memory");
}
static void ref_fcma(uint32_t *e)
{
  uint16_t *out = (uint16_t *)e;
  /* FCMLA adds one partial product pair, chosen by the rotation (it takes two of them, #0 then #90, for a full complex
   * multiply): #0 re += ar*br, im += ar*bi; #90 re -= ai*bi, im += ai*br; #180 re -= ar*br, im -= ar*bi. */
  for (int rot = 0; rot <= 180; rot += 90)
    for (int k = 0; k < 4; ++k) {
      const float ar = h2f(g_in.h_a[2 * k]), ai = h2f(g_in.h_a[2 * k + 1]);
      const float br = h2f(g_in.h_b[2 * k]), bi = h2f(g_in.h_b[2 * k + 1]);
      float cr = h2f(g_in.h_acc[2 * k]), ci = h2f(g_in.h_acc[2 * k + 1]);
      if (rot == 0) { cr += ar * br; ci += ar * bi; }
      if (rot == 90) { cr -= ai * bi; ci += ai * br; }
      if (rot == 180) { cr -= ar * br; ci -= ar * bi; }
      out[rot / 90 * 8 + 2 * k] = f2h(cr);   /* exact values, so the order of the products and the sum does not matter */
      out[rot / 90 * 8 + 2 * k + 1] = f2h(ci);
    }
  for (int rot = 90; rot <= 270; rot += 180)
    for (int k = 0; k < 4; ++k) {
      float br = h2f(g_in.h_b[2 * k]), bi = h2f(g_in.h_b[2 * k + 1]);
      if (rot == 90) { const float t = br; br = -bi; bi = t; }
      if (rot == 270) { const float t = br; br = bi; bi = -t; }
      out[24 + (rot - 90) / 180 * 8 + 2 * k] = f2h(h2f(g_in.h_a[2 * k]) + br);
      out[24 + (rot - 90) / 180 * 8 + 2 * k + 1] = f2h(h2f(g_in.h_a[2 * k + 1]) + bi);
    }
}

__attribute__((target("+jsconv")))
static void kat_jscvt(uint32_t *g)   /* fjcvtzs converts a double: the four floats are widened first */
{
  const uint32_t v[4] = { u32f(3.75f), u32f(-3.75f), u32f(2.5e9f), u32f(f32(0x7fc00000)) };
  __asm__ volatile("ld1 {v0.4s}, [%[v]]\n\tfcvtl v1.2d, v0.2s\n\tfcvtl2 v2.2d, v0.4s\n\t"
                   "fjcvtzs %w[o0], d1\n\tmov v3.d[0], v1.d[1]\n\tfjcvtzs %w[o1], d3\n\t"
                   "fjcvtzs %w[o2], d2\n\tmov v3.d[0], v2.d[1]\n\tfjcvtzs %w[o3], d3\n\t"
                   : [o0] "=r"(g[0]), [o1] "=r"(g[1]), [o2] "=r"(g[2]), [o3] "=r"(g[3])
                   : [v] "r"(v) : "v0", "v1", "v2", "v3", "memory");
}
static void ref_jscvt(uint32_t *e)
{   /* the JavaScript ToInt32: truncation toward zero, then wrapped modulo 2^32 (2.5e9 -> 2.5e9 - 2^32); a NaN gives 0 */
  e[0] = 3;
  e[1] = (uint32_t)-3;
  e[2] = 2500000000u;
  e[3] = 0;
}

static const double kFrintIn[2] = { 2.5, 3.5 };   /* ties: to even is 2 and 4, toward zero is 2 and 3 */

__attribute__((target("+fptoint")))
static void kat_frintts(uint32_t *g)
{
  double x0, z0, x1, z1;
  __asm__ volatile("frint32x %d[x0], %d[i0]\n\tfrint32z %d[z0], %d[i0]\n\tfrint32x %d[x1], %d[i1]\n\tfrint32z %d[z1], %d[i1]\n\t"
                   : [x0] "=&w"(x0), [z0] "=&w"(z0), [x1] "=&w"(x1), [z1] "=&w"(z1)
                   : [i0] "w"(kFrintIn[0]), [i1] "w"(kFrintIn[1]));
  const double o[4] = { x0, z0, x1, z1 };
  memcpy(g, o, 32);
}
static void ref_frintts(uint32_t *e)
{   /* frint32x rounds to an integral value in the int32 range with the current mode (nearest even), frint32z toward zero */
  const double o[4] = { 2.0, 2.0, 4.0, 3.0 };
  memcpy(e, o, 32);
}

/* FlagM: CFINV inverts C. SETF8 takes the flags from a nine-bit difference: N and Z of its low byte, V when bit 8
 * disagrees with the sign, C cleared. Every answer of the two flag families is NZCV as mrs nzcv reads it back, one
 * hex digit (N = 8, Z = 4, C = 2, V = 1). */
__attribute__((target("+flagm")))
static void kat_flagm(uint32_t *g)
{
  uint64_t r[5];
  __asm__ volatile("cmp %w[a], %w[b]\n\tcfinv\n\tmrs %0, nzcv\n\t"
                   "msr nzcv, xzr\n\tsetf8 %w[v0]\n\tmrs %1, nzcv\n\tmsr nzcv, xzr\n\tsetf8 %w[v1]\n\tmrs %2, nzcv\n\t"
                   "msr nzcv, xzr\n\tsetf8 %w[v2]\n\tmrs %3, nzcv\n\tmsr nzcv, xzr\n\tsetf8 %w[v3]\n\tmrs %4, nzcv\n\t"
                   : "=&r"(r[0]), "=&r"(r[1]), "=&r"(r[2]), "=&r"(r[3]), "=&r"(r[4])
                   : [a] "r"(3), [b] "r"(5), [v0] "r"(0u), [v1] "r"(0x80u), [v2] "r"(0x100u), [v3] "r"(0x180u) : "cc");
  for (int i = 0; i < 5; ++i) g[i] = (uint32_t)(r[i] >> 28);
}
/* The flags SETF8 (bits = 8) or SETF16 (bits = 16) gives a value, packed N Z C V in bits 3..0. */
static uint32_t flags_of(uint32_t v, int bits)
{
  const uint32_t sign = 1u << (bits - 1);
  return ((v & sign) ? 8u : 0u) | ((v & (2 * sign - 1)) == 0 ? 4u : 0u) |
         ((((v >> bits) ^ (v >> (bits - 1))) & 1) ? 1u : 0u);
}
static void ref_flagm(uint32_t *e)
{
  e[0] = 0xa;   /* 3 < 5 leaves N = 1 and C = 0; CFINV sets C */
  e[1] = flags_of(0, 8);
  e[2] = flags_of(0x80, 8);
  e[3] = flags_of(0x100, 8);
  e[4] = flags_of(0x180, 8);
}

/* FlagM2: AXFLAG converts flags from the alternative format to the standard one, XAFLAG the other way (the answers are
 * in ref_flagm2); SETF16 is SETF8 at 16 bits. RMIF and SETF32 belong to the family too, but the integrated assembler has no spelling of them without a -march extension. */
__attribute__((target("+altnzcv")))
static void kat_flagm2(uint32_t *g)
{
  uint64_t r[12];
  __asm__ volatile("msr nzcv, %[n0]\n\taxflag\n\tmrs %0, nzcv\n\tmsr nzcv, %[n1]\n\taxflag\n\tmrs %1, nzcv\n\t"
                   "msr nzcv, %[n2]\n\taxflag\n\tmrs %2, nzcv\n\tmsr nzcv, %[n3]\n\taxflag\n\tmrs %3, nzcv\n\t"
                   "msr nzcv, %[x0]\n\txaflag\n\tmrs %4, nzcv\n\tmsr nzcv, %[x1]\n\txaflag\n\tmrs %5, nzcv\n\t"
                   "msr nzcv, %[x2]\n\txaflag\n\tmrs %6, nzcv\n\tmsr nzcv, %[x3]\n\txaflag\n\tmrs %7, nzcv\n\t"
                   "msr nzcv, xzr\n\tsetf16 %w[v0]\n\tmrs %8, nzcv\n\tmsr nzcv, xzr\n\tsetf16 %w[v1]\n\tmrs %9, nzcv\n\t"
                   "msr nzcv, xzr\n\tsetf16 %w[v2]\n\tmrs %10, nzcv\n\tmsr nzcv, xzr\n\tsetf16 %w[v3]\n\tmrs %11, nzcv\n\t"
                   : "=&r"(r[0]), "=&r"(r[1]), "=&r"(r[2]), "=&r"(r[3]), "=&r"(r[4]), "=&r"(r[5]), "=&r"(r[6]),
                     "=&r"(r[7]), "=&r"(r[8]), "=&r"(r[9]), "=&r"(r[10]), "=&r"(r[11])
                   : [n0] "r"(1ull << 28), [n1] "r"(2ull << 28), [n2] "r"(3ull << 28), [n3] "r"(6ull << 28),
                     [x0] "r"(0ull << 28), [x1] "r"(2ull << 28), [x2] "r"(4ull << 28), [x3] "r"(6ull << 28),
                     [v0] "r"(0u), [v1] "r"(0x8000u), [v2] "r"(0x10000u), [v3] "r"(0x18000u) : "cc");
  for (int i = 0; i < 12; ++i) g[i] = (uint32_t)(r[i] >> 28);
}
static void ref_flagm2(uint32_t *e)
{   /* the flags as NZCV bits N=8 Z=4 C=2 V=1, from the Arm pseudocode: AXFLAG N = 0, Z = Z|V, C = C&!V, V = 0;
     * XAFLAG (all from the old flags) N = !C&!Z, Z = Z&C, C = C|Z, V = !C&Z */
  static const uint32_t ax[4] = { 1, 2, 3, 6 }, xa[4] = { 0, 2, 4, 6 };
  for (int i = 0; i < 4; ++i) {
    const uint32_t z = (ax[i] >> 2) & 1, c = (ax[i] >> 1) & 1, v = ax[i] & 1;
    e[i] = (z | v) << 2 | (c & !v) << 1;
    const uint32_t z2 = (xa[i] >> 2) & 1, c2 = (xa[i] >> 1) & 1;
    e[4 + i] = ((!c2) & (!z2)) << 3 | (z2 & c2) << 2 | (c2 | z2) << 1 | ((!c2) & z2);
  }
  e[8] = flags_of(0, 16);
  e[9] = flags_of(0x8000, 16);
  e[10] = flags_of(0x10000, 16);
  e[11] = flags_of(0x18000, 16);
}

__attribute__((target("+sb")))
static void kat_sb(uint32_t *g) { __asm__ volatile("sb" ::: "memory"); g[0] = 1; }
static void ref_sb(uint32_t *e) { e[0] = 1; }   /* exec only: a barrier has no result */

static const uint32_t kLd[4] = { 0x11223344u, 0x55667788u, 0x99aabbccu, 0xddeeff01u };

__attribute__((target("+rcpc")))
static void kat_lrcpc(uint32_t *g)
{
  __asm__ volatile("ldapr %w0, [%1]" : "=r"(g[0]) : "r"(kLd + 2) : "memory");
}
static void ref_lrcpc(uint32_t *e) { e[0] = kLd[2]; }   /* a load: the value is the only answer there is */

__attribute__((target("+rcpc-immo")))
static void kat_lrcpc2(uint32_t *g)
{
  __asm__ volatile("ldapur %w0, [%1, #8]" : "=r"(g[0]) : "r"(kLd + 2) : "memory");
}
static void ref_lrcpc2(uint32_t *e) { e[0] = kLd[3]; }

/* LSE on one 64-bit cell that starts at 5: ldaddal (32), swpal (32), casal (32), ldaddal (64). */
__attribute__((target("+lse")))
static void kat_lse(uint32_t *g)
{
  uint64_t cell = 5;
  uint32_t o1, o2, t;
  uint64_t o5;
  __asm__ volatile("ldaddal %w[a1], %w[o1], [%[c]]\n\tswpal %w[a2], %w[o2], [%[c]]\n\t"
                   "mov %w[t], %w[a3]\n\tcasal %w[t], %w[a4], [%[c]]\n\tldaddal %[a5], %[o5], [%[c]]\n\t"
                   : [o1] "=&r"(o1), [o2] "=&r"(o2), [t] "=&r"(t), [o5] "=&r"(o5)
                   : [c] "r"(&cell), [a1] "r"(3u), [a2] "r"(40u), [a3] "r"(40u), [a4] "r"(100u), [a5] "r"(0x100000003ull)
                   : "memory");
  g[0] = o1;
  g[1] = o2;
  g[2] = t;
  g[3] = (uint32_t)o5;
  g[4] = (uint32_t)cell;
  g[5] = (uint32_t)(cell >> 32);
}
static void ref_lse(uint32_t *e) { e[0] = 5; e[1] = 8; e[2] = 40; e[3] = 100; e[4] = 0x67; e[5] = 1; }

__attribute__((target("+crc")))
static void kat_crc(uint32_t *g)
{
  const uint64_t *d = g_in.d;
  uint32_t r1, r2;
  __asm__ volatile("crc32cx %w[o1], %w[i], %[v]\n\tcrc32cb %w[o2], %w[i], %w[vb]"
                   : [o1] "=&r"(r1), [o2] "=&r"(r2) : [i] "r"(0xffffffffu), [v] "r"(d[0]), [vb] "r"((uint32_t)(d[1] & 0xff)));
  g[0] = r1;
  g[1] = r2;
}
static uint32_t crc32c_byte(uint32_t crc, uint8_t b)
{
  crc ^= b;
  for (int i = 0; i < 8; ++i) crc = (crc >> 1) ^ (0x82f63b78u & (uint32_t) - (int32_t)(crc & 1));
  return crc;
}
static void ref_crc(uint32_t *e)
{
  const uint64_t *d = g_in.d;
  uint32_t crc = 0xffffffffu;
  for (int i = 0; i < 8; ++i) crc = crc32c_byte(crc, (uint8_t)(d[0] >> (8 * i)));
  e[0] = crc;
  e[1] = crc32c_byte(0xffffffffu, (uint8_t)d[1]);
}

/* AES-128 encrypt and decrypt of one block with aese/aesmc and aesd/aesimc; the round keys come from the C expansion.
 * Measured on the instruction definitions: aese is "xor the key, SubBytes, ShiftRows" and aesmc is MixColumns, so
 * encrypting is ten aese on the keys in order (the first does AddRoundKey 0 and the first SubBytes and ShiftRows
 * together), a MixColumns after each but the last, and a plain xor with the last key. aesd is "xor the key, InvSubBytes,
 * InvShiftRows" and aesimc is InvMixColumns, which is the order of the equivalent inverse cipher of FIPS-197 section
 * 5.3.5: a round is InvSubBytes, InvShiftRows, InvMixColumns, AddRoundKey of an InvMixColumns-transformed key. So
 * the keys are rk10 plain, rk9 to rk1 transformed with aesimc on the way, rk0 plain. The single-register ld1 takes
 * only a non-negative post-index, so the pointer steps down with a sub. A writeback pointer must be an "+r" operand:
 * a post-index on an "r" input modifies a register the compiler believes unchanged. */
#define AESR "aese v0.16b, v1.16b\n\tld1 {v1.16b}, [%[kp]], #16\n\taesmc v0.16b, v0.16b\n\t"
__attribute__((target("+aes")))
static void aes_enc(uint8_t *out, const uint8_t *in, const uint8_t *rk)
{
  const uint8_t *kp = rk;
  __asm__ volatile("ld1 {v0.16b}, [%[in]]\n\tld1 {v1.16b}, [%[kp]], #16\n\t" AESR AESR AESR AESR AESR AESR AESR AESR AESR
                   "aese v0.16b, v1.16b\n\tld1 {v1.16b}, [%[kp]]\n\teor v0.16b, v0.16b, v1.16b\n\tst1 {v0.16b}, [%[out]]"
                   : [kp] "+r"(kp) : [out] "r"(out), [in] "r"(in) : "v0", "v1", "memory");
}
#define AESD "aesd v0.16b, v1.16b\n\taesimc v0.16b, v0.16b\n\tsub %[kp], %[kp], #16\n\tld1 {v1.16b}, [%[kp]]\n\taesimc v1.16b, v1.16b\n\t"
__attribute__((target("+aes")))
static void aes_dec(uint8_t *out, const uint8_t *in, const uint8_t *rk176)
{
  const uint8_t *kp = rk176 + 160;   /* rk10: the pointer walks rk10, rk9, ... rk0 */
  __asm__ volatile("ld1 {v0.16b}, [%[in]]\n\tld1 {v1.16b}, [%[kp]]\n\t"
                   "aesd v0.16b, v1.16b\n\taesimc v0.16b, v0.16b\n\tsub %[kp], %[kp], #16\n\tld1 {v1.16b}, [%[kp]]\n\taesimc v1.16b, v1.16b\n\t"
                   AESD AESD AESD AESD AESD AESD AESD AESD
                   "aesd v0.16b, v1.16b\n\tsub %[kp], %[kp], #16\n\tld1 {v1.16b}, [%[kp]]\n\t"
                   "eor v0.16b, v0.16b, v1.16b\n\tst1 {v0.16b}, [%[out]]"
                   : [kp] "+r"(kp) : [out] "r"(out), [in] "r"(in) : "v0", "v1", "memory");
}
static uint8_t g_aes_rk[176];
static void kat_aes(uint32_t *g)
{
  aes128_expand((const uint8_t *)g_in.w, g_aes_rk);
  aes_enc((uint8_t *)g, (const uint8_t *)(g_in.w + 4), g_aes_rk);
  aes_dec((uint8_t *)(g + 4), (const uint8_t *)g, g_aes_rk);
}
static void ref_aes(uint32_t *e)
{
  aes128_encrypt(g_aes_rk, (const uint8_t *)(g_in.w + 4), (uint8_t *)e);
  memcpy(e + 4, g_in.w + 4, 16);   /* the decrypt of the ciphertext is the plaintext */
}

typedef unsigned __int128 u128;
static u128 clmul64(uint64_t a, uint64_t b)
{
  u128 r = 0;
  for (int i = 0; i < 64; ++i)
    if ((b >> i) & 1) r ^= (u128)a << i;
  return r;
}
__attribute__((target("+aes")))
static void kat_pmull(uint32_t *g)
{
  const uint64_t *d = g_in.d;
  __asm__ volatile("ld1 {v1.2d}, [%[d]]\n\tld1 {v2.2d}, [%[d2]]\n\tpmull v0.1q, v1.1d, v2.1d\n\tst1 {v0.2d}, [%[g]]\n\t"
                   "pmull2 v0.1q, v1.2d, v2.2d\n\tst1 {v0.2d}, [%[g2]]"
                   : : [g] "r"(g), [g2] "r"(g + 4), [d] "r"(d), [d2] "r"(d + 2) : "v0", "v1", "v2", "memory");
}
static void ref_pmull(uint32_t *e)
{
  const uint64_t *d = g_in.d;   /* the 128-bit carry-less product of the low 64-bit elements (pmull) and of the high ones (pmull2), not reduced */
  const u128 lo = clmul64(d[0], d[2]), hi = clmul64(d[1], d[3]);
  const uint64_t o[4] = { (uint64_t)lo, (uint64_t)(lo >> 64), (uint64_t)hi, (uint64_t)(hi >> 64) };
  memcpy(e, o, 32);
}

/* SHA3: eor3, bcax, rax1 and xar (both rotate within each 64-bit lane); the 8-bit pmull belongs to FEAT_SHA3.
 * xar is written in its .2d form: the assembler takes no .16b spelling of it. */
__attribute__((target("+sha3")))
static void kat_sha3(uint32_t *g)
{
  const uint32_t *w = g_in.w;
  __asm__ volatile("ld1 {v1.4s}, [%[a]]\n\tld1 {v2.4s}, [%[b]]\n\tld1 {v3.4s}, [%[c]]\n\t"
                   "eor3 v0.16b, v1.16b, v2.16b, v3.16b\n\tst1 {v0.4s}, [%[g0]]\n\t"
                   "bcax v0.16b, v1.16b, v2.16b, v3.16b\n\tst1 {v0.4s}, [%[g1]]\n\t"
                   "rax1 v0.2d, v1.2d, v2.2d\n\tst1 {v0.2d}, [%[g2]]\n\t"
                   "xar v0.2d, v1.2d, v2.2d, #7\n\tst1 {v0.4s}, [%[g3]]\n\t"
                   "ld1 {v1.8b}, [%[a]]\n\tld1 {v2.8b}, [%[b]]\n\tpmull v0.8h, v1.8b, v2.8b\n\tst1 {v0.8h}, [%[g4]]"
                   : : [g0] "r"(g), [g1] "r"(g + 4), [g2] "r"(g + 8), [g3] "r"(g + 12), [g4] "r"(g + 16),
                       [a] "r"(w), [b] "r"(w + 4), [c] "r"(w + 8) : "v0", "v1", "v2", "v3", "memory");
}
static void ref_sha3(uint32_t *e)
{
  const uint32_t *w = g_in.w;
  for (int i = 0; i < 4; ++i) {
    e[i] = w[i] ^ w[4 + i] ^ w[8 + i];
    e[4 + i] = w[i] ^ (w[4 + i] & ~w[8 + i]);
  }
  for (int j = 0; j < 2; ++j) {
    uint64_t a, b;
    memcpy(&a, w + 2 * j, 8);
    memcpy(&b, w + 4 + 2 * j, 8);
    const uint64_t r = a ^ (b << 1 | b >> 63);
    memcpy(e + 8 + 2 * j, &r, 8);
  }
  for (int j = 0; j < 2; ++j) {
    uint64_t a, b;
    memcpy(&a, w + 2 * j, 8);
    memcpy(&b, w + 4 + 2 * j, 8);
    const uint64_t x = a ^ b, r = x >> 7 | x << 57;   /* XAR rotates each 64-bit lane right */
    memcpy(e + 12 + 2 * j, &r, 8);
  }
  const uint8_t *ba = (const uint8_t *)w, *bb = (const uint8_t *)(w + 4);
  for (int i = 0; i < 8; ++i) {
    uint16_t p = 0;
    for (int k = 0; k < 8; ++k)
      if ((bb[i] >> k) & 1) p = (uint16_t)(p ^ (uint16_t)(ba[i] << k));
    ((uint16_t *)(e + 16))[i] = p;
  }
}

/* SHA-256 and SHA-512 end to end: the 16 input words form exactly one message block and the standard padding is
 * the second block, so the byte-order loads, the schedule, the rounds and the feed-forward must all agree with the
 * scalar compression. The answers are the eight state words of the digest. */
static void kat_sha256(uint32_t *g)
{
  uint8_t blk[64];
  uint32_t h[8];
  memcpy(h, H256, sizeof h);
  memcpy(blk, g_in.w, sizeof blk);
  sha256_neon_block(h, blk);
  memset(blk, 0, sizeof blk);
  blk[0] = 0x80;
  blk[62] = 0x02;   /* message length 512 bits, big-endian in the last 8 bytes */
  sha256_neon_block(h, blk);
  memcpy(g, h, sizeof h);
}
static void ref_sha256(uint32_t *e)
{
  uint8_t blk[64];
  uint32_t h[8];
  memcpy(h, H256, sizeof h);
  memcpy(blk, g_in.w, sizeof blk);
  sha256_ref(h, blk);
  memset(blk, 0, sizeof blk);
  blk[0] = 0x80;
  blk[62] = 0x02;
  sha256_ref(h, blk);
  memcpy(e, h, sizeof h);
}
static void sha512_message(uint8_t blk[128])
{
  for (int i = 0; i < 16; ++i) {
    const uint64_t x = (uint64_t)g_in.w[i] << 32 | g_in.w[(7 * i + 3) & 15];
    for (int j = 0; j < 8; ++j) blk[8 * i + j] = (uint8_t)(x >> (56 - 8 * j));
  }
}
static void kat_sha512(uint32_t *g)
{
  uint8_t blk[128];
  uint64_t h[8];
  memcpy(h, H512, sizeof h);
  sha512_message(blk);
  sha512_neon_block(h, blk);
  memset(blk, 0, sizeof blk);
  blk[0] = 0x80;
  blk[126] = 0x04;   /* message length 1024 bits, big-endian in the last 16 bytes */
  sha512_neon_block(h, blk);
  memcpy(g, h, sizeof h);
}
static void ref_sha512(uint32_t *e)
{
  uint8_t blk[128];
  uint64_t h[8];
  memcpy(h, H512, sizeof h);
  sha512_message(blk);
  sha512_ref(h, blk);
  memset(blk, 0, sizeof blk);
  blk[0] = 0x80;
  blk[126] = 0x04;
  sha512_ref(h, blk);
  memcpy(e, h, sizeof h);
}
/* ---- the guard and the probe table ---------------------------------------------------------------------------------------- */
static _Thread_local sigjmp_buf g_jmp;
static _Thread_local volatile sig_atomic_t g_armed;

static void on_trap(int sig)
{
  if (g_armed) {   /* an armed probe: unwind to its sigsetjmp with the signal number */
    g_armed = 0;
    siglongjmp(g_jmp, sig);
  }
  struct sigaction sa;   /* not ours: the default action back, so that a real crash stays a crash */
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = SIG_DFL;
  sigaction(sig, &sa, NULL);
  raise(sig);
}

static void guard_install(void)
{
  static const int sigs[] = { SIGILL, SIGBUS, SIGSEGV, SIGFPE, SIGTRAP };
  struct sigaction sa;
  for (size_t i = 0; i < NELEM(sigs); ++i) {
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_trap;
    sigemptyset(&sa.sa_mask);
    for (size_t k = 0; k < NELEM(sigs); ++k) sigaddset(&sa.sa_mask, sigs[k]);
    sigaction(sigs[i], &sa, NULL);
  }
}

enum { ST_PASS, ST_EXEC, ST_MISMATCH, ST_TRAP, ST_SKIPPED, ST_COUNT };
static const char *const st_name[ST_COUNT] = { "PASS", "EXEC", "MISMATCH", "SIGILL", "SKIPPED" };

#define PROBE_WORDS 24
struct probe {
  const char *name;            /* the family, as the table prints it */
  const char *const *sysctls;  /* every spelling the kernel may use for it, NULL-terminated */
  int words;                   /* words of the answer that are compared */
  int exec_only;               /* 1 = a barrier or a load: running without a trap is the result */
  void (*run)(uint32_t *g);    /* the kernel: writes the answer into g */
  void (*ref)(uint32_t *e);    /* plain C: the expected answer */
};

static const char *const sc_neon[] = { "hw.optional.arm.AdvSIMD", "hw.optional.neon", "hw.optional.arm64", NULL };
static const char *const sc_fp16[] = { "hw.optional.arm.FEAT_FP16", "hw.optional.neon_fp16", NULL };
static const char *const sc_fhm[] = { "hw.optional.arm.FEAT_FHM", "hw.optional.armv8_2_fhm", NULL };
static const char *const sc_bf16[] = { "hw.optional.arm.FEAT_BF16", NULL };
static const char *const sc_i8mm[] = { "hw.optional.arm.FEAT_I8MM", NULL };
static const char *const sc_dot[] = { "hw.optional.arm.FEAT_DotProd", NULL };
static const char *const sc_rdm[] = { "hw.optional.arm.FEAT_RDM", NULL };
static const char *const sc_fcma[] = { "hw.optional.arm.FEAT_FCMA", "hw.optional.armv8_3_compnum", NULL };
static const char *const sc_jscvt[] = { "hw.optional.arm.FEAT_JSCVT", "hw.optional.arm.AdvSIMD_HPFPCvt", NULL };
static const char *const sc_frintts[] = { "hw.optional.arm.FEAT_FRINTTS", NULL };
static const char *const sc_flagm[] = { "hw.optional.arm.FEAT_FlagM", NULL };
static const char *const sc_flagm2[] = { "hw.optional.arm.FEAT_FlagM2", NULL };
static const char *const sc_sb[] = { "hw.optional.arm.FEAT_SB", NULL };
static const char *const sc_lrcpc[] = { "hw.optional.arm.FEAT_LRCPC", NULL };
static const char *const sc_lrcpc2[] = { "hw.optional.arm.FEAT_LRCPC2", NULL };
static const char *const sc_lse[] = { "hw.optional.arm.FEAT_LSE", "hw.optional.armv8_1_atomics", NULL };
static const char *const sc_crc32[] = { "hw.optional.arm.FEAT_CRC32", "hw.optional.armv8_crc32", NULL };
static const char *const sc_aes[] = { "hw.optional.arm.FEAT_AES", NULL };
static const char *const sc_pmull[] = { "hw.optional.arm.FEAT_PMULL", NULL };
static const char *const sc_sha256[] = { "hw.optional.arm.FEAT_SHA256", NULL };
static const char *const sc_sha512[] = { "hw.optional.arm.FEAT_SHA512", "hw.optional.armv8_2_sha512", NULL };
static const char *const sc_sha3[] = { "hw.optional.arm.FEAT_SHA3", "hw.optional.armv8_2_sha3", NULL };

static const struct probe kProbes[] = {
  { "AdvSIMD", sc_neon, 4, 0, kat_neon, ref_neon },
  { "FP16", sc_fp16, 8, 0, kat_fp16, ref_fp16 },
  { "FP16-FML", sc_fhm, 4, 0, kat_fhm, ref_fhm },
  { "BF16", sc_bf16, 8, 0, kat_bf16, ref_bf16 },
  { "I8MM", sc_i8mm, 8, 0, kat_i8mm, ref_i8mm },
  { "DotProd", sc_dot, 8, 0, kat_dot, ref_dot },
  { "RDM", sc_rdm, 4, 0, kat_rdm, ref_rdm },
  { "FCMA", sc_fcma, 20, 0, kat_fcma, ref_fcma },
  { "JSCVT", sc_jscvt, 4, 0, kat_jscvt, ref_jscvt },
  { "FRINTTS", sc_frintts, 8, 0, kat_frintts, ref_frintts },
  { "FlagM", sc_flagm, 5, 0, kat_flagm, ref_flagm },
  { "FlagM2", sc_flagm2, 12, 0, kat_flagm2, ref_flagm2 },
  { "SB", sc_sb, 1, 1, kat_sb, ref_sb },
  { "LRCPC", sc_lrcpc, 1, 1, kat_lrcpc, ref_lrcpc },
  { "LRCPC2", sc_lrcpc2, 1, 1, kat_lrcpc2, ref_lrcpc2 },
  { "LSE", sc_lse, 6, 0, kat_lse, ref_lse },
  { "CRC32", sc_crc32, 2, 0, kat_crc, ref_crc },
  { "AES", sc_aes, 8, 0, kat_aes, ref_aes },
  { "PMULL", sc_pmull, 8, 0, kat_pmull, ref_pmull },
  { "SHA256", sc_sha256, 8, 0, kat_sha256, ref_sha256 },
  { "SHA512", sc_sha512, 16, 0, kat_sha512, ref_sha512 },
  { "SHA3", sc_sha3, 22, 0, kat_sha3, ref_sha3 },
};
#define NPROBES ((int)NELEM(kProbes))
#define MAXTHREADS 64

/* One probe under the guard, on the calling thread. *sig gets the number of the signal that stopped it. */
static int probe_one(const struct probe *p, uint32_t *got, uint32_t *exp, int *sig)
{
  *sig = 0;
  memset(got, 0, PROBE_WORDS * 4);
  g_armed = 1;
  const int s = sigsetjmp(g_jmp, 1);
  if (s != 0) {
    *sig = s;
    return ST_TRAP;
  }
  p->run(got);
  g_armed = 0;
  if (p->exec_only) return ST_EXEC;
  memset(exp, 0, PROBE_WORDS * 4);
  p->ref(exp);
  return memcmp(got, exp, (size_t)p->words * 4) == 0 ? ST_PASS : ST_MISMATCH;
}

/* Every thread of the pool runs every probe, all at once: the kernels then execute on all cores, both clusters included. */
struct kjob {
  int probe_el0, nth;
  int go;                           /* set with a release store once every thread is running */
  int8_t st[MAXTHREADS * NPROBES];   /* [thread][probe] */
  int8_t sg[MAXTHREADS * NPROBES];   /* the signal that stopped a trapped probe */
  int8_t adv[NPROBES];               /* 1 advertised, 0 not, -1 no sysctl of the family exists */
  uint32_t got[NPROBES * PROBE_WORDS], exp[NPROBES * PROBE_WORDS];   /* thread 0's answers, for the detail column */
};
struct karg { struct kjob *j; int idx; };

static void kat_worker(struct kjob *j, int idx)
{
  uint32_t got[PROBE_WORDS], exp[PROBE_WORDS];
  while (!__atomic_load_n(&j->go, __ATOMIC_ACQUIRE)) __asm__ volatile("yield");
  for (int i = 0; i < NPROBES; ++i) {
    int sig = 0, st = ST_SKIPPED;
    if (j->adv[i] != 0 || j->probe_el0) {
      st = probe_one(&kProbes[i], got, exp, &sig);
      if (idx == 0) {
        memcpy(j->got + i * PROBE_WORDS, got, PROBE_WORDS * 4);
        memcpy(j->exp + i * PROBE_WORDS, exp, PROBE_WORDS * 4);
      }
    }
    j->st[idx * NPROBES + i] = (int8_t)st;
    j->sg[idx * NPROBES + i] = (int8_t)sig;
  }
}

static void *kat_thread(void *p)
{
  struct karg *a = p;
  kat_worker(a->j, a->idx);
  return NULL;
}

/* The worst status of a column: a trap or a wrong answer on one core is the family's verdict. */
static int probe_worst(const struct kjob *j, int i, int *good)
{
  int worst = ST_PASS;
  *good = 0;
  for (int t = 0; t < j->nth; ++t) {
    const int s = j->st[t * NPROBES + i];
    if (s == ST_PASS || s == ST_EXEC) ++*good;
    if (s > worst) worst = s;
  }
  return worst;
}

static void run_probes(struct kjob *j, const struct optlist *list, int nth, int probe_el0)
{
  memset(j, 0, sizeof *j);
  j->probe_el0 = probe_el0;
  j->nth = nth > MAXTHREADS ? MAXTHREADS : nth;
  for (int i = 0; i < NPROBES; ++i) {
    size_t n = 0;
    while (kProbes[i].sysctls[n]) ++n;
    j->adv[i] = (int8_t)opt_advertised(list, kProbes[i].sysctls, n);
  }
  pthread_t tid[MAXTHREADS];
  struct karg args[MAXTHREADS];
  for (int t = 1; t < j->nth; ++t) {
    args[t].j = j;
    args[t].idx = t;
    if (pthread_create(&tid[t], NULL, kat_thread, &args[t])) { j->nth = t; break; }
  }
  __atomic_store_n(&j->go, 1, __ATOMIC_RELEASE);
  kat_worker(j, 0);
  for (int t = 1; t < j->nth; ++t) pthread_join(tid[t], NULL);
}

/* ---- the worker pool ------------------------------------------------------------------------------------------------------ */
/* Park between jobs. Spinning here turned each nominal solo trial into a full-pool load.
 * Persistent worker threads, the calling thread among them as worker 0. pool_run hands every worker the same task; each
 * worker times its own interval, so an aggregate is n times the mean per-worker rate and start-up jitter does not count. */
struct pool_arg { struct pool *p; int idx; };
struct pool {
  int n, seq, done;
  pthread_mutex_t lock;
  pthread_cond_t start, finished;
  void (*fn)(void *targ, int idx);
  void *targ;
  pthread_t tid[MAXTHREADS];
  struct pool_arg arg[MAXTHREADS];
};

static void *pool_thread(void *p_)
{
  struct pool *p = ((struct pool_arg *)p_)->p;
  const int idx = ((struct pool_arg *)p_)->idx;
  int seen = 0;
  pthread_mutex_lock(&p->lock);
  for (;;) {
    while (p->seq == seen) pthread_cond_wait(&p->start, &p->lock);
    if (p->seq < 0) break;
    seen = p->seq;
    pthread_mutex_unlock(&p->lock);
    p->fn(p->targ, idx);
    pthread_mutex_lock(&p->lock);
    if (++p->done == p->n - 1) pthread_cond_signal(&p->finished);
  }
  pthread_mutex_unlock(&p->lock);
  return NULL;
}

static void pool_start(struct pool *p, int n)
{
  memset(p, 0, sizeof *p);
  p->n = n;
  pthread_mutex_init(&p->lock, NULL);
  pthread_cond_init(&p->start, NULL);
  pthread_cond_init(&p->finished, NULL);
  for (int t = 1; t < n; ++t) {
    p->arg[t].p = p;
    p->arg[t].idx = t;
    if (pthread_create(&p->tid[t], NULL, pool_thread, &p->arg[t]) != 0) { p->n = t; break; }
  }
}

static void pool_run(struct pool *p, void (*fn)(void *, int), void *targ)
{
  pthread_mutex_lock(&p->lock);
  p->fn = fn;
  p->targ = targ;
  p->done = 0;
  ++p->seq;
  pthread_cond_broadcast(&p->start);
  pthread_mutex_unlock(&p->lock);
  fn(targ, 0);
  pthread_mutex_lock(&p->lock);
  while (p->done != p->n - 1) pthread_cond_wait(&p->finished, &p->lock);
  pthread_mutex_unlock(&p->lock);
}

static void pool_stop(struct pool *p)
{
  pthread_mutex_lock(&p->lock);
  p->seq = -1;
  pthread_cond_broadcast(&p->start);
  pthread_mutex_unlock(&p->lock);
  for (int t = 1; t < p->n; ++t) pthread_join(p->tid[t], NULL);
  pthread_cond_destroy(&p->finished);
  pthread_cond_destroy(&p->start);
  pthread_mutex_destroy(&p->lock);
  p->n = 0;
}

/* ---- throughput kernels --------------------------------------------------------------------------------------------------- */
/* A kernel is (buffer, iterations). Its loop is ".rept 8" of a fixed group of instructions on eight independent
 * accumulators, so the operations per iteration are exact and the loop's own two instructions are a small fraction.
 * v8..v15 and v16..v23 hold the two operand sets, v0..v7 the accumulators; the result is stored after the inputs. */
#define VREGS "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15", \
    "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24"
#define GRP8(I) I(0, 8, 16) I(1, 9, 17) I(2, 10, 18) I(3, 11, 19) I(4, 12, 20) I(5, 13, 21) I(6, 14, 22) I(7, 15, 23)
#define DEFINE_TKERNEL(fname, attr, body) \
__attribute__((target(attr))) \
static void fname(uint8_t *buf, uint32_t iters) \
{ \
  const uint8_t *src = buf; \
  __asm__ volatile( \
      "ld1 {v8.2d-v11.2d}, [%0], #64\n\t" \
      "ld1 {v12.2d-v15.2d}, [%0], #64\n\t" \
      "ld1 {v16.2d-v19.2d}, [%0], #64\n\t" \
      "ld1 {v20.2d-v23.2d}, [%0], #64\n\t" \
      "movi v0.2d, #0\n\tmovi v1.2d, #0\n\tmovi v2.2d, #0\n\tmovi v3.2d, #0\n\t" \
      "movi v4.2d, #0\n\tmovi v5.2d, #0\n\tmovi v6.2d, #0\n\tmovi v7.2d, #0\n\t" \
      "1:\n\t.rept 8\n\t" body ".endr\n\t" \
      "subs %w1, %w1, #1\n\tb.ne 1b\n\t" \
      "st1 {v0.2d-v3.2d}, [%0], #64\n\tst1 {v4.2d-v7.2d}, [%0]\n\t" \
      : "+r"(src), "+r"(iters) : : "memory", VREGS, "cc"); \
}
#define I_FMLA32(a, x, y) "fmla v" #a ".4s, v" #x ".4s, v" #y ".4s\n\t"
#define I_FMUL16(a, x, y) "fmul v" #a ".8h, v" #a ".8h, v" #x ".8h\n\t"
#define I_FMLA16(a, x, y) "fmla v" #a ".8h, v" #x ".8h, v" #y ".8h\n\t"
#define I_BFDOT(a, x, y) "bfdot v" #a ".4s, v" #x ".8h, v" #y ".8h\n\t"
#define I_BFMMLA(a, x, y) "bfmmla v" #a ".4s, v" #x ".8h, v" #y ".8h\n\t"
#define I_SMMLA(a, x, y) "smmla v" #a ".4s, v" #x ".16b, v" #y ".16b\n\t"
#define I_UDOT(a, x, y) "udot v" #a ".4s, v" #x ".16b, v" #y ".16b\n\t"
#define I_PMULL(a, x, y) "pmull v24.1q, v" #x ".1d, v" #y ".1d\n\teor v" #a ".16b, v" #a ".16b, v24.16b\n\t"
#define I_EOR3(a, x, y) "eor3 v" #a ".16b, v" #a ".16b, v" #x ".16b, v" #y ".16b\n\t"
#define I_RAX1(a, x, y) "rax1 v" #a ".2d, v" #a ".2d, v" #x ".2d\n\t"
#define I_AES(a, key) "aese v" #a ".16b, v" #key ".16b\n\taesmc v" #a ".16b, v" #a ".16b\n\t"
#define AESGRP(I) I(0, 8) I(1, 9) I(2, 10) I(3, 11) I(4, 8) I(5, 9) I(6, 10) I(7, 11)
DEFINE_TKERNEL(t_fp32, "+simd", GRP8(I_FMLA32))
DEFINE_TKERNEL(t_fp16mul, "+fullfp16", GRP8(I_FMUL16))
DEFINE_TKERNEL(t_fp16fmla, "+fp16fml", GRP8(I_FMLA16))
DEFINE_TKERNEL(t_bfdot, "+bf16", GRP8(I_BFDOT))
DEFINE_TKERNEL(t_bfmmla, "+bf16", GRP8(I_BFMMLA))
DEFINE_TKERNEL(t_smmla, "+i8mm", GRP8(I_SMMLA))
DEFINE_TKERNEL(t_udot, "+dotprod", GRP8(I_UDOT))
DEFINE_TKERNEL(t_eor3, "+sha3", GRP8(I_EOR3))
DEFINE_TKERNEL(t_rax1, "+sha3", GRP8(I_RAX1))
DEFINE_TKERNEL(t_aes, "+aes", AESGRP(I_AES))
DEFINE_TKERNEL(t_pmull, "+aes", ".rept 4\n\t" GRP8(I_PMULL) ".endr\n\t")

/* The two hash kernels are a serial chain of blocks through one state: the rate of one stream, as an application sees it. */
static void t_sha256(uint8_t *buf, uint32_t iters)
{
  uint32_t h[8];
  memcpy(h, H256, sizeof h);
  for (uint32_t i = 0; i < iters; ++i) sha256_neon_block(h, buf + 256);
}
static void t_sha512(uint8_t *buf, uint32_t iters)
{
  uint64_t h[8];
  memcpy(h, H512, sizeof h);
  for (uint32_t i = 0; i < iters; ++i) sha512_neon_block(h, buf + 256);
}

/* unit: FLOP counts a multiply-add as two, OP is one integer multiply-accumulate pair (two for smmla and udot, whose
 * per-instruction count here is products x 2) or one carry-less multiply, BYTE is a byte of input transformed. */
struct tkernel {
  const char *name;      /* as printed */
  const char *family;    /* the ISA family whose pass allows the kernel (NULL: always) */
  const char *unit;
  double per_iter;       /* units per iteration */
  void (*run)(uint8_t *, uint32_t);
};
static const struct tkernel kTput[] = {
  { "fp32_fmla", "AdvSIMD", "FLOP", 512, t_fp32 },          /* 64 x 4 lanes x 2 */
  { "fp16_fmul", "FP16", "FLOP", 512, t_fp16mul },          /* 64 x 8 lanes */
  { "fp16_fmla", "FP16-FML", "FLOP", 1024, t_fp16fmla },    /* 64 x 8 lanes x 2 */
  { "bf16_bfdot", "BF16", "FLOP", 1024, t_bfdot },          /* 64 x 4 lanes x 2 products x 2 */
  { "bf16_bfmmla", "BF16", "FLOP", 2048, t_bfmmla },        /* 64 x 16 products x 2 */
  { "i8mm_smmla", "I8MM", "OP", 4096, t_smmla },            /* 64 x 32 products x 2 */
  { "dotprod_udot", "DotProd", "OP", 2048, t_udot },        /* 64 x 16 products x 2 */
  { "aes128", "AES", "BYTE", 102.4, t_aes },                /* 64 aese / 10 rounds per block x 16 bytes */
  { "pmull64", "PMULL", "OP", 256, t_pmull },               /* 256 carry-less multiplies */
  { "sha256", "SHA256", "BYTE", 64, t_sha256 },             /* one block per iteration */
  { "sha512", "SHA512", "BYTE", 128, t_sha512 },
  { "sha3_eor3", "SHA3", "BYTE", 1024, t_eor3 },            /* 64 x 16 bytes */
  { "sha3_rax1", "SHA3", "BYTE", 1024, t_rax1 },
};
#define NTKERNEL ((int)NELEM(kTput))
#define TBUF_BYTES 512

/* 256 bytes of inputs and 128 bytes for the result. The first operand set is the 32-bit pattern 0x3f800000 (1.0f as
 * 32-bit lanes; 1.875 and 0 as 16-bit lanes); the second set is zero for timing, the same pattern for the sanity check. */
static void tbuf_init(uint8_t *buf, int both)
{
  for (int i = 0; i < TBUF_BYTES; ++i)
    buf[i] = (i < 128 || (both && i < 256)) ? (uint8_t)(0x3f800000u >> (8 * (i & 3))) : 0;
}

/* ---- timing ---------------------------------------------------------------------------------------------------------------- */
#define MAXREP 15
struct timing { double v[MAXREP]; int n; };

static int cmp_double(const void *a, const void *b)
{
  const double x = *(const double *)a, y = *(const double *)b;
  return x < y ? -1 : x > y;
}
static double timing_best(const struct timing *t)
{
  double b = 0;
  for (int i = 0; i < t->n; ++i) if (t->v[i] > b) b = t->v[i];
  return b;
}
static double timing_mid(const struct timing *t) { return t->n ? t->v[t->n / 2] : 0; }
static double timing_median(struct timing *t)   /* the upper median, sorted in place */
{
  if (!t->n) return 0;
  qsort(t->v, (size_t)t->n, sizeof *t->v, cmp_double);
  return t->v[t->n / 2];
}

struct twork {
  const struct tkernel *k;
  uint8_t *buf;              /* TBUF_BYTES per worker */
  uint32_t iters;
  double rate[MAXTHREADS];   /* units per second of each worker */
};

static void twork_run(void *arg, int idx)
{
  struct twork *w = arg;
  uint8_t *buf = w->buf + (size_t)idx * TBUF_BYTES;
  tbuf_init(buf, 0);
  const double t0 = now_s();
  w->k->run(buf, w->iters);
  const double dt = now_s() - t0;
  w->rate[idx] = dt > 0 ? w->k->per_iter * w->iters / dt : 0;
}

/* Iteration count that makes one run take about the budget, grown from one. */
static uint32_t calibrate(void (*run)(uint8_t *, uint32_t), uint8_t *buf, double budget)
{
  uint32_t iters = 1;
  for (;;) {
    const double t0 = now_s();
    run(buf, iters);
    const double dt = now_s() - t0;
    if (dt >= budget * 0.5 || iters >= (1u << 30)) return iters;
    const double want = (double)iters * budget * 0.6 / (dt > 1e-9 ? dt : 1e-9);
    const uint32_t next = want > (double)iters * 2 ? iters * 2 : (uint32_t)(want < iters + 1 ? iters + 1 : want);
    iters = next;
  }
}

/* Match PianoThermal chainMhz. Assume one cycle per dependent ADD. No counter
 * reads or timer calls inside the chain. Workers are unbound, even in solo runs. */
enum { ADD_CYCLES = 200000 };
static double chain_rate(uint64_t ticks, mach_timebase_info_data_t tb)
{
  return ticks ? ADD_CYCLES * 1000.0 * tb.denom / ((double)ticks * tb.numer) : 0;
}

/* Keep one hot 4 KiB loop even when the compiler unrolls the sample loop. */
__attribute__((noinline)) static double chain_mhz(void)
{
  mach_timebase_info_data_t tb;
  mach_timebase_info(&tb);
  uint64_t x = 0;
  const uint64_t start = mach_absolute_time();
  for (unsigned i = 0; i < ADD_CYCLES / 1000; ++i)
    __asm__ volatile(".rept 1000\n\tadd %0, %0, #1\n\t.endr" : "+r"(x) :: "memory");
  const uint64_t ticks = mach_absolute_time() - start;
  return x == ADD_CYCLES ? chain_rate(ticks, tb) : 0;
}

static double clock_mhz(void)
{
  double best = 0;
  for (int i = 0; i < 3; ++i) {
    const double mhz = chain_mhz();
    if (mhz > best) best = mhz;
  }
  return best;
}

struct clkwork {
  double mhz[MAXTHREADS], median[MAXTHREADS];
  int n, warmed, sampled;
};

/* Keep the same load on either side of the sampling window. A worker
 * finishing early must not let its cluster go idle during its peers' trials. */
static void clock_sync(int *count, int n)
{
  if (n == 1) return;
  __atomic_add_fetch(count, 1, __ATOMIC_RELEASE);
  while (__atomic_load_n(count, __ATOMIC_ACQUIRE) < n) (void)chain_mhz();
}

static void clock_worker(void *arg, int idx)
{
  struct clkwork *w = arg;
  struct timing runs = { .n = 9 };
  const double until = now_s() + 0.025;
  do { (void)chain_mhz(); } while (now_s() < until);
  clock_sync(&w->warmed, w->n);
  for (int i = 0; i < runs.n; ++i) runs.v[i] = chain_mhz();
  clock_sync(&w->sampled, w->n);
  w->mhz[idx] = timing_best(&runs);
  w->median[idx] = timing_median(&runs);
}

struct tresult { const struct tkernel *k; int ok; struct timing one, all; double pre_mhz, post_mhz; };

static void tput_measure(struct pool *pool, struct twork *w, struct tresult *r, int repeat, double budget)
{
  r->one.n = r->all.n = 0;
  if (!r->ok) return;
  tbuf_init(w->buf, 0);
  w->iters = calibrate(w->k->run, w->buf, budget);
  for (int i = 0; i < repeat; ++i) {
    const double pre = clock_mhz();
    twork_run(w, 0);
    const double post = clock_mhz();
    if (!i || w->rate[0] > timing_best(&r->one)) {
      r->pre_mhz = pre;
      r->post_mhz = post;
    }
    r->one.v[r->one.n++] = w->rate[0];
    pool_run(pool, twork_run, w);
    double sum = 0;
    for (int t = 0; t < pool->n; ++t) sum += w->rate[t];
    r->all.v[r->all.n++] = sum;
  }
  timing_median(&r->one);
  timing_median(&r->all);
}

/* One iteration with both operand sets non-zero: each accumulating kernel must land on one exact small answer in
 * every 32-bit word of its result. Returns the number of kernels that do not. */
static int tput_sanity(void)
{
  static _Alignas(16) uint8_t buf[TBUF_BYTES];
  static const char *const names[] = { "fp32_fmla", "fp16_fmla", "bf16_bfdot", "bf16_bfmmla", "i8mm_smmla", "dotprod_udot" };
  const float f = h2f(0x3f80) * h2f(0x3f80);        /* binary16 lanes: 0 and 1.875 */
  const uint32_t expect[] = {
    u32f(8.0f), (uint32_t)f2h(8.0f * f) << 16, u32f(8.0f), u32f(16.0f),   /* bfloat16 reads 0x3f80 as 1.0 */
    8u * 2u * (128u * 128u + 63u * 63u), 8u * (128u * 128u + 63u * 63u),
  };
  int bad = 0;
  for (int i = 0; i < (int)NELEM(names); ++i) {
    int k = 0;
    while (k < NTKERNEL && strcmp(kTput[k].name, names[i]) != 0) ++k;
    tbuf_init(buf, 1);
    kTput[k].run(buf, 1);
    const uint32_t *out = (const uint32_t *)(buf + 256);
    int miss = 0;
    for (int j = 0; j < 32; ++j) miss += out[j] != expect[i];
    if (miss) printf("sanity %s: %d of 32 words differ, first is %08x, expected %08x\n", names[i], miss, out[0], expect[i]);
    bad += miss != 0;
  }
  return bad;
}

/* The clock classes of the pool: 1 when every thread measures one clock, 2 when a gap wider than 8 % splits them. */
static int clock_classes(const double *mhz, int n, double *threshold)
{
  double s[MAXTHREADS];
  memcpy(s, mhz, (size_t)n * sizeof *s);
  qsort(s, (size_t)n, sizeof *s, cmp_double);
  double gap = 0;
  int at = 0;
  for (int i = 1; i < n; ++i)
    if (s[i] - s[i - 1] > gap) { gap = s[i] - s[i - 1]; at = i; }
  if (!at || gap < s[at - 1] * 0.08) return 1;
  *threshold = (s[at] + s[at - 1]) / 2;
  return 2;
}

/* ---- LSE round trips ------------------------------------------------------------------------------------------------------- */
#define LSE_STRIDE 16   /* 64-bit words per thread: one line each, 128 bytes apart */

__attribute__((target("+lse")))
static uint64_t lse_load_acq(const uint64_t *p)   /* fetch-add of zero: an acquire load through the atomic unit */
{
  uint64_t v;
  __asm__ volatile("ldaddal xzr, %0, [%1]" : "=r"(v) : "r"(p) : "memory");
  return v;
}
__attribute__((target("+lse")))
static void lse_store_rel(uint64_t *p, uint64_t v)   /* an atomic swap: a release store through the atomic unit */
{
  uint64_t old;
  __asm__ volatile("swpal %1, %0, [%2]" : "=r"(old) : "r"(v), "r"(p) : "memory");
  (void)old;
}

struct lsework {
  _Alignas(128) uint64_t line[MAXTHREADS * LSE_STRIDE];
  double ns[MAXTHREADS * MAXTHREADS];   /* [a * MAXTHREADS + b] for a < b: one round trip in nanoseconds */
  double *samp;                         /* repeat x n x n samples, [i][a][b] */
  int n, round, iters;
};

/* Every pair of threads is measured, and a thread can only be in one pair at a time, so the pairs are scheduled by the
 * circle method: m = n rounded up to an even count, m - 1 rounds, each a perfect matching (a thread matched with the
 * dummy of an odd n idles). The lower index of a pair publishes first; its clock is the round-trip time. */
static int lse_partner(int idx, int r, int n)
{
  const int m = n + (n & 1), k = m - 1;
  int p;
  if (idx == k) {
    p = 0;
    while ((2 * p) % k != r % k) ++p;   /* the position matched with itself in this round pairs with the fixed one */
  } else {
    p = ((r - idx) % k + k) % k;
    if (p == idx) p = k;
  }
  return p < n ? p : -1;
}

static void lse_worker(void *arg, int idx)
{
  struct lsework *w = arg;
  if (idx >= w->n) return;
  const int partner = lse_partner(idx, w->round, w->n);
  if (partner < 0) return;
  uint64_t *mine = w->line + idx * LSE_STRIDE, *peer = w->line + partner * LSE_STRIDE;
  const int initiator = idx < partner;
  const double t0 = now_s();
  for (uint32_t k = 1; k <= (uint32_t)w->iters; ++k) {
    if (initiator) {
      lse_store_rel(mine, 2 * k - 1);
      while (lse_load_acq(peer) != 2 * k) {}
    } else {
      while (lse_load_acq(peer) != 2 * k - 1) {}
      lse_store_rel(mine, 2 * k);
    }
  }
  if (initiator) w->ns[idx * MAXTHREADS + partner] = (now_s() - t0) * 1e9 / w->iters;
}

static double lse_pair_mean(const struct lsework *w, int n, int round)
{
  double sum = 0;
  int cnt = 0;
  for (int a = 0; a < n; ++a) {
    const int b = lse_partner(a, round, n);
    if (b > a) { sum += w->ns[a * MAXTHREADS + b]; ++cnt; }
  }
  return cnt ? sum / cnt : 0;
}

static void lse_measure(struct pool *pool, struct lsework *w, int repeat, double budget)
{
  const int n = pool->n;
  const int rounds = n + (n & 1) - 1;
  w->n = n;
  for (int r = 0; r < rounds; ++r) {
    w->round = r;
    w->iters = 2000;
    memset(w->line, 0, sizeof w->line);
    pool_run(pool, lse_worker, w);
    const double per = lse_pair_mean(w, n, r);
    for (int i = 0; i < repeat; ++i) {
      const double want = budget * 1e9 / (per > 0 ? per : 200.0);
      w->iters = (uint32_t)(want < 1000 ? 1000 : want > 5e6 ? 5e6 : want);
      memset(w->line, 0, sizeof w->line);
      pool_run(pool, lse_worker, w);
      for (int a = 0; a < n; ++a) {
        const int b = lse_partner(a, r, n);
        if (b > a) w->samp[((size_t)i * n + a) * n + b] = w->ns[a * MAXTHREADS + b];
      }
    }
  }
}

/* The median of its repeats replaces each pair's samples. */
static void lse_median(struct lsework *w, int n, int repeat)
{
  double v[MAXREP];
  for (int a = 0; a < n; ++a)
    for (int b = a + 1; b < n; ++b) {
      for (int i = 0; i < repeat; ++i) v[i] = w->samp[((size_t)i * n + a) * n + b];
      qsort(v, (size_t)repeat, sizeof *v, cmp_double);
      w->ns[a * MAXTHREADS + b] = v[repeat / 2];
    }
}

/* ---- STREAM --------------------------------------------------------------------------------------------------------------- */
enum { K_COPY, K_SCALE, K_ADD, K_TRIAD, NSTREAM };
static const char *const stream_name[NSTREAM] = { "Copy", "Scale", "Add", "Triad" };
static const double stream_scalar = 3.0;

/* Three of McCalpin's four loops; Copy is Scale with the factor one, which keeps it a vector loop of this file instead
 * of a memcpy call. Each worker owns a contiguous share of every array, the same share at init time and at run time. */
__attribute__((noinline)) static void s_scale(double *d, const double *s, double f, size_t n)
{
  for (size_t i = 0; i < n; ++i) d[i] = f * s[i];
}
__attribute__((noinline)) static void s_add(double *c, const double *a, const double *b, size_t n)
{
  for (size_t i = 0; i < n; ++i) c[i] = a[i] + b[i];
}
__attribute__((noinline)) static void s_triad(double *a, const double *b, const double *c, double f, size_t n)
{
  for (size_t i = 0; i < n; ++i) a[i] = b[i] + f * c[i];
}

struct swork { double *a, *b, *c; size_t n; int threads, kernel; };

static void stream_range(const struct swork *w, int idx, size_t *lo, size_t *hi)
{
  *lo = w->n * (size_t)idx / (size_t)w->threads;
  *hi = w->n * (size_t)(idx + 1) / (size_t)w->threads;
}

static void stream_init_worker(void *arg, int idx)
{
  struct swork *w = arg;
  size_t lo, hi;
  if (idx >= w->threads) return;   /* a worker outside the case idles */
  stream_range(w, idx, &lo, &hi);
  for (size_t i = lo; i < hi; ++i) { w->a[i] = 1.0; w->b[i] = 2.0; w->c[i] = 0.0; }
}

static void stream_worker(void *arg, int idx)
{
  struct swork *w = arg;
  size_t lo, hi;
  if (idx >= w->threads) return;
  stream_range(w, idx, &lo, &hi);
  const size_t n = hi - lo;
  switch (w->kernel) {
    case K_COPY: s_scale(w->c + lo, w->a + lo, 1.0, n); break;
    case K_SCALE: s_scale(w->b + lo, w->c + lo, stream_scalar, n); break;
    case K_ADD: s_add(w->c + lo, w->a + lo, w->b + lo, n); break;
    default: s_triad(w->a + lo, w->b + lo, w->c + lo, stream_scalar, n); break;
  }
}

/* Bytes moved per element, the STREAM convention: two 8-byte accesses for Copy and Scale, three for Add and Triad. */
static double stream_bytes(int kernel) { return kernel >= K_ADD ? 24.0 : 16.0; }

/* After the four kernels in order, a = 1, b = 2, c = 0 and the factor 3 leave exact values, and each kernel repeated on
 * its own result leaves the same ones (every case starts from a fresh init). 0 = every element is as expected. */
static size_t stream_verify(const struct swork *w, int kernel)
{
  const double want = kernel == K_COPY ? 1.0 : kernel == K_SCALE ? 3.0 : kernel == K_ADD ? 4.0 : 15.0;
  const double *v = kernel == K_SCALE ? w->b : kernel == K_TRIAD ? w->a : w->c;
  size_t bad = 0;
  for (size_t i = 0; i < w->n; ++i) bad += v[i] != want;
  return bad;
}

struct sresult { struct timing t[2]; int verify; };   /* t[0]: one thread, t[1]: every thread */

static void stream_case(struct pool *pool, struct swork *w, int threads, int repeat, struct sresult *r)
{
  w->threads = threads;
  pool_run(pool, stream_init_worker, w);
  for (int k = 0; k < NSTREAM; ++k) {
    struct timing *t = &r[k].t[threads > 1];
    w->kernel = k;
    w->threads = threads;
    t->n = 0;
    for (int i = 0; i < repeat; ++i) {
      const double t0 = now_s();
      pool_run(pool, stream_worker, w);
      t->v[t->n++] = stream_bytes(k) * (double)w->n / (now_s() - t0);
    }
    timing_median(t);
    const size_t bad = stream_verify(w, k);
    if (bad) printf("stream %s with %d thread(s): %zu elements differ\n", stream_name[k], threads, bad);
    r[k].verify = r[k].verify && bad == 0;
  }
}

/* Three arrays of n doubles each; n is halved until they fit. */
static int stream_alloc(struct swork *w, size_t n)
{
  for (; n >= 1024; n /= 2) {
    void *p[3] = { NULL, NULL, NULL };
    int ok = 1;
    for (int i = 0; i < 3 && ok; ++i) ok = posix_memalign(&p[i], 16384, n * sizeof(double)) == 0;
    if (ok) { w->a = p[0]; w->b = p[1]; w->c = p[2]; w->n = n; return 1; }
    for (int i = 0; i < 3; ++i) free(p[i]);
  }
  return 0;
}

/* ---- self-test ------------------------------------------------------------------------------------------------------------- */
static FILE *g_log;   /* SELFTEST lines: stdout, or stderr when the JSON object owns stdout */

static int check(const char *name, int ok)
{
  fprintf(g_log, "SELFTEST %s %s\n", name, ok ? "ok" : "FAIL");
  return !ok;
}

/* A message of at most two blocks with its FIPS-180-4 padding, through the scalar or the instruction path. */
static void sha256_short(uint32_t h[8], const uint8_t *msg, size_t n, int neon)
{
  uint8_t blk[128];
  memset(blk, 0, sizeof blk);
  memcpy(blk, msg, n);
  blk[n] = 0x80;
  uint8_t *len = blk + (n < 56 ? 56 : 120);   /* the bit length, 64 bits big-endian */
  for (int i = 0; i < 8; ++i) len[i] = (uint8_t)((uint64_t)n * 8 >> (56 - 8 * i));
  memcpy(h, H256, sizeof H256);
  if (neon) { sha256_neon_block(h, blk); if (n >= 56) sha256_neon_block(h, blk + 64); }
  else { sha256_ref(h, blk); if (n >= 56) sha256_ref(h, blk + 64); }
}
static void sha512_short(uint64_t h[8], const uint8_t *msg, size_t n, int neon)
{
  uint8_t blk[256];
  memset(blk, 0, sizeof blk);
  memcpy(blk, msg, n);
  blk[n] = 0x80;
  uint8_t *len = blk + (n < 112 ? 120 : 248);   /* the low 64 of the 128-bit big-endian length; the upper 64 stay zero */
  for (int i = 0; i < 8; ++i) len[i] = (uint8_t)((uint64_t)n * 8 >> (56 - 8 * i));
  memcpy(h, H512, sizeof H512);
  if (neon) { sha512_neon_block(h, blk); if (n >= 112) sha512_neon_block(h, blk + 128); }
  else { sha512_ref(h, blk); if (n >= 112) sha512_ref(h, blk + 128); }
}
static int hex_is(const uint8_t *bytes, size_t n, const char *hex)
{
  for (size_t i = 0; i < n; ++i) {
    unsigned v = 0;
    if (sscanf(hex + 2 * i, "%2x", &v) != 1 || v != bytes[i]) return 0;
  }
  return 1;
}

static uint8_t g_st_pt[16], g_st_rk[176];
static void st_aes(uint32_t *g)   /* the instruction path on the FIPS-197 block: the cipher, then its decryption */
{
  uint8_t e[16], d[16];
  aes_enc(e, g_st_pt, g_st_rk);
  aes_dec(d, e, g_st_rk);
  memcpy(g, e, 16);
  memcpy(g + 4, d, 16);
}
static void st_aes_ref(uint32_t *e)
{
  aes128_encrypt(g_st_rk, g_st_pt, (uint8_t *)e);
  memcpy((uint8_t *)e + 16, g_st_pt, 16);
}

/* Published answers (FIPS-180-4 vectors, FIPS-197 C.1, the CRC-32C check value, IEEE binary16 and bfloat16 bit patterns)
 * for the scalar references, then the instruction paths on the same inputs. Returns the number of failed checks. */
static int self_test(void)
{
  static const struct { const char *name; size_t n; const char *sha256, *sha512; } vec[] = {
    { "abc", 3,
      "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
      "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f" },
    { "empty", 0,
      "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
      "cf83e1357eefb8bdf1542850d66d8007d620e4050b5715dc83f4a921d36ce9ce47d0d13c5d85f2b0ff8318d2877eec2f63b931bd47417a81a538327af927da3e" },
    { "a55", 55,
      "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318",
      "b0220c772cbf6c1822e2cb38a437d0e1d58772417a4bbb21c961364f8b6143e05aa6316dca8d1d7b19e16448419076395f6086cb55101fbd6d5497b148e1745f" },
    { "a56", 56,
      "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a",
      "962b64aae357d2a4fee3ded8b539bdc9d325081822b0bfc55583133aab44f18bafe11d72a7ae16c79ce2ba620ae2242d5144809161945f1367f41b3972e26e04" },
    { "a111", 111,
      "6374f73208854473827f6f6a3f43b1f53eaa3b82c21c1a6d69a2110b2a79baad",
      "fa9121c7b32b9e01733d034cfc78cbf67f926c7ed83e82200ef86818196921760b4beff48404df811b953828274461673c68d04e297b0eb7b2b4d60fc6b566a2" },
    { "a112", 112,
      "f54353008a2553262ecdc4a34749563ba0950e8b0fc8652780b0a614b99683c1",
      "c01d080efd492776a1c43bd23dd99d0a2e626d481e16782e75d54c2503b5dc32bd05f0f1ba33e568b88fd2d970929b719ecbb152f58f130a407c8830604b70ca" },
  };
  int bad = 0;
  uint8_t msg[112], bytes[96];   /* 112 bytes cover the two-block padding of both hashes */
  memset(msg, 'a', sizeof msg);
  for (int neon = 0; neon < 2; ++neon)
    for (int i = 0; i < (int)NELEM(vec); ++i) {
      uint32_t h256[8];
      uint64_t h512[8];
      const uint8_t *m = vec[i].n == 3 ? (const uint8_t *)"abc" : msg;
      sha256_short(h256, m, vec[i].n, neon);
      sha512_short(h512, m, vec[i].n, neon);
      for (int k = 0; k < 8; ++k) {
        for (int j = 0; j < 4; ++j) bytes[4 * k + j] = (uint8_t)(h256[k] >> (24 - 8 * j));
        for (int j = 0; j < 8; ++j) bytes[32 + 8 * k + j] = (uint8_t)(h512[k] >> (56 - 8 * j));
      }
      char name[64];
      snprintf(name, sizeof name, "%s_sha256_sha512_%s", neon ? "neon" : "scalar", vec[i].name);
      bad += check(name, hex_is(bytes, 32, vec[i].sha256) && hex_is(bytes + 32, 64, vec[i].sha512));
    }
  uint8_t key[16];
  for (int i = 0; i < 16; ++i) { key[i] = (uint8_t)i; g_st_pt[i] = (uint8_t)(0x11 * i); }
  aes128_expand(key, g_st_rk);
  aes128_encrypt(g_st_rk, g_st_pt, bytes);
  bad += check("scalar_aes128_fips197", hex_is(bytes, 16, "69c4e0d86a7b0430d8cdb78070b4c55a"));
  {
    const struct probe p = { "AES-FIPS197", sc_aes, 8, 0, st_aes, st_aes_ref };
    uint32_t got[PROBE_WORDS], exp[PROBE_WORDS];
    int sig = 0;
    bad += check("neon_aes128_fips197_enc_dec", probe_one(&p, got, exp, &sig) == ST_PASS);
  }
  uint32_t crc = 0xffffffffu;
  for (const char *s = "123456789"; *s; ++s) crc = crc32c_byte(crc, (uint8_t)*s);
  bad += check("crc32c_check_value", (crc ^ 0xffffffffu) == 0xe3069283u);
  const float halfway = 1.0f + ldexpf(1.0f, -11);
  bad += check("fp16_bit_patterns", f2h(1.0f) == 0x3c00 && f2h(1.875f) == 0x3f80 &&
               f2h(0.5f) == 0x3800 && f2h(-2.0f) == 0xc000 && f2h(65504.0f) == 0x7bff &&
               u32f(h2f(0x0001)) == u32f(ldexpf(1.0f, -24)) && f2h(halfway) == 0x3c00 && f2h(nextafterf(halfway, 2.0f)) == 0x3c01);
  const float bfhalf = 1.0f + ldexpf(1.0f, -8);
  bad += check("bf16_rounding", f2bf(1.0f) == 0x3f80 && f2bf(3.140625f) == 0x4049 && f2bf(256.0f) == 0x4380 &&
               f2bf(bfhalf) == 0x3f80 && f2bf(nextafterf(bfhalf, 2.0f)) == 0x3f81);
  uint8_t sbox[256];
  aes_sbox(sbox);
  bad += check("aes_sbox_entries", sbox[0] == 0x63 && sbox[1] == 0x7c && sbox[0x53] == 0xed && sbox[0xff] == 0x16);
  const double mhz = clock_mhz();
  const mach_timebase_info_data_t tb = { 125, 3 };
  bad += check("clock_chain_timebase", chain_rate(1200, tb) == 4000 && chain_rate(0, tb) == 0);
  double split = 0;
  const double flat[] = { 3500, 3500 }, mixed[] = { 3500, 4300 };
  bad += check("clock_classes", clock_classes(flat, 2, &split) == 1 &&
               clock_classes(mixed, 2, &split) == 2 && split == 3900);
  fprintf(g_log, "SELFTEST clock_chain_mhz %.0f\n", mhz);
  bad += check("clock_chain_plausible", mhz > 100.0 && mhz < 20000.0);
  bad += check("throughput_kernels_exact", tput_sanity() == 0);
  for (int k = 0; k < NTKERNEL; ++k)
    if (kTput[k].run == t_bfmmla)
      bad += check("bfmmla_flop_count", kTput[k].per_iter == 64 * 4 * 4 * 2);
  return bad;
}

/* ---- options, the report and main ----------------------------------------------------------------------------------------- */
struct opts {
  int probe_el0, self_test, no_tput, no_lse, no_stream;
  int threads, repeat;
  double budget;
  size_t stream_mib;
  const char *json;   /* NULL: none; "": stdout (the table is then dropped unless --out names a file); else a file */
  const char *out;    /* NULL: the table goes to stdout */
};

static void usage(FILE *f)
{
  fprintf(f, "usage: oryon_isa_stream_bench [--json [FILE]] [--out FILE] [--probe-el0] [--threads N] [--repeat N]\n"
             "                             [--budget-ms N] [--stream-mib N] [--quick] [--no-throughput] [--no-lse]\n"
             "                             [--no-stream] [--self-test]\n");
}

static int parse_args(int argc, char **argv, struct opts *o)
{
  memset(o, 0, sizeof *o);
  o->threads = (int)host_int("hw.ncpu", 1);
  o->repeat = 5;
  o->budget = 0.3;
  o->stream_mib = 512;
  for (int i = 1; i < argc; ++i) {
    const char *a = argv[i];
    if (!strcmp(a, "--json")) o->json = (i + 1 < argc && argv[i + 1][0] != '-') ? argv[++i] : "";
    else if (i + 1 < argc && !strcmp(a, "--out")) o->out = argv[++i];
    else if (!strcmp(a, "--probe-el0")) o->probe_el0 = 1;
    else if (!strcmp(a, "--self-test")) o->self_test = 1;
    else if (!strcmp(a, "--quick")) { o->budget = 0.04; o->repeat = 2; o->stream_mib = 16; }
    else if (!strcmp(a, "--no-throughput")) o->no_tput = 1;
    else if (!strcmp(a, "--no-lse")) o->no_lse = 1;
    else if (!strcmp(a, "--no-stream")) o->no_stream = 1;
    else if (i + 1 < argc && !strcmp(a, "--threads")) o->threads = atoi(argv[++i]);
    else if (i + 1 < argc && !strcmp(a, "--repeat")) o->repeat = atoi(argv[++i]);
    else if (i + 1 < argc && !strcmp(a, "--budget-ms")) o->budget = atof(argv[++i]) / 1000.0;
    else if (i + 1 < argc && !strcmp(a, "--stream-mib")) o->stream_mib = (size_t)atoll(argv[++i]);
    else if (!strcmp(a, "--help") || !strcmp(a, "-h")) { usage(stdout); return 0; }
    else { fprintf(stderr, "oryon: unknown or incomplete argument: %s\n", a); usage(stderr); exit(2); }
  }
  if (o->threads < 1) o->threads = 1;
  if (o->threads > MAXTHREADS) o->threads = MAXTHREADS;
  if (o->repeat < 1) o->repeat = 1;
  if (o->repeat > MAXREP) o->repeat = MAXREP;
  if (!(o->budget >= 0.005 && o->budget <= 60.0)) o->budget = 0.3;
  if (o->stream_mib < 1) o->stream_mib = 1;
  return 1;
}

struct hostinfo {
  int64_t ncpu, memsize, perf[2];
  int nperf;
  char model[64], brand[96], cpufreq[4096], gpustate[512];
};

static void host_fill(struct hostinfo *h)
{
  memset(h, 0, sizeof *h);
  h->ncpu = host_int("hw.ncpu", 0);
  h->memsize = host_int("hw.memsize", 0);
  host_str("hw.model", h->model, sizeof h->model, "?");
  host_str("machdep.cpu.brand_string", h->brand, sizeof h->brand, "");
  host_str("machdep.piano_cpufreq_state", h->cpufreq, sizeof h->cpufreq, "");
  host_str("machdep.piano_gpu_state", h->gpustate, sizeof h->gpustate, "");
  for (h->nperf = 0; h->nperf < 2; ++h->nperf) {
    char name[48];
    snprintf(name, sizeof name, "hw.perflevel%d.logicalcpu", h->nperf);
    if (sysctl_i64(name, &h->perf[h->nperf]) != 0) break;
  }
}

struct results {
  const struct optlist *list;
  struct kjob kj;
  int worst[NPROBES], good[NPROBES];
  struct tresult tr[NTKERNEL];
  int have_lse, classes, st_ran, st_failed;
  struct clkwork solo, parallel;
  double threshold, clk[MAXTHREADS];
  struct lsework *lse;
  int have_stream;
  struct swork sw;
  struct sresult sr[NSTREAM];
};

static int family_pass(const struct results *r, const char *family)
{
  for (int i = 0; i < NPROBES; ++i)
    if (strcmp(kProbes[i].name, family) == 0) return r->worst[i] == ST_PASS || r->worst[i] == ST_EXEC;
  return 0;
}

static const char *lse_class(const struct results *r, int a, int b)
{
  if (r->classes < 2) return "unknown";
  return (r->clk[a] > r->threshold) == (r->clk[b] > r->threshold) ? "same" : "cross";
}

/* One text table and one JSON object with the same content. */
static void report(struct buf *t, struct buf *j, struct results *r, const struct opts *o, const struct hostinfo *h, int rc)
{
  const int n = r->kj.nth;
  bfmt(t, "ORYON_BEGIN tool=oryon_isa_stream_bench version=%s ncpu=%" PRId64 " threads=%d model=%s\n",
       VERSION, h->ncpu, n, h->model);
  if (h->brand[0]) bfmt(t, "HOST brand=%s\n", h->brand);
  if (h->memsize) bfmt(t, "HOST memsize_bytes=%" PRId64 "\n", h->memsize);
  for (int i = 0; i < h->nperf; ++i) bfmt(t, "HOST perflevel%d_logicalcpu=%" PRId64 "\n", i, h->perf[i]);
  if (h->cpufreq[0]) { bput(t, "HOST cpufreq_state=", 19); bput(t, h->cpufreq, strlen(h->cpufreq)); bput(t, "\n", 1); }
  if (h->gpustate[0]) { bput(t, "HOST gpu_state=", 15); bput(t, h->gpustate, strlen(h->gpustate)); bput(t, "\n", 1); }
  for (int i = 0; i < NPROBES; ++i) {
    const struct probe *p = &kProbes[i];
    const int adv = r->kj.adv[i];
    bfmt(t, "ISA feature=%s advertised=%s tested_el0=%s threads=%d/%d", p->name,
         adv > 0 ? "yes" : adv == 0 ? "no" : "absent", st_name[r->worst[i]], r->good[i], n);
    int shown = 0;
    for (size_t k = 0; p->sysctls[k]; ++k) {
      const char *v = opt_value(r->list, p->sysctls[k]);
      if (v) { bfmt(t, " sysctl=%s=%s", p->sysctls[k], v); shown = 1; }
    }
    if (!shown) bput(t, " sysctl=none", 12);
    if (r->worst[i] == ST_MISMATCH) {
      const uint32_t *got = r->kj.got + i * PROBE_WORDS, *exp = r->kj.exp + i * PROBE_WORDS;
      for (int k = 0; k < p->words; ++k)
        if (got[k] != exp[k]) { bfmt(t, " first_diff=%08x:%08x@%d", got[k], exp[k], k); break; }
    }
    bput(t, "\n", 1);
  }
  for (size_t i = 0; i < r->list->n; ++i) bfmt(t, "OPT %s=%s\n", r->list->v[i].name, r->list->v[i].value);
  bfmt(t, "CLOCK threads=1 worker=0 adds=%d best_mhz=%.1f median_mhz=%.1f\n",
       ADD_CYCLES, r->solo.mhz[0], r->solo.median[0]);
  for (int i = 0; n > 1 && i < n; ++i)
    bfmt(t, "CLOCK threads=%d worker=%d adds=%d best_mhz=%.1f median_mhz=%.1f\n",
         n, i, ADD_CYCLES, r->parallel.mhz[i], r->parallel.median[i]);
  if (!o->no_tput)
    for (int k = 0; k < NTKERNEL; ++k) {
      const struct tresult *x = &r->tr[k];
      if (!x->ok) { bfmt(t, "TPUT name=%s unit=%s status=skip reason=%s-not-pass\n", x->k->name, x->k->unit, x->k->family); continue; }
      bfmt(t, "TPUT name=%s unit=%s threads=1 gops_best=%.4f gops_median=%.4f gbs_best=%.4f status=ok pre_mhz=%.1f post_mhz=%.1f\n",
           x->k->name, x->k->unit, timing_best(&x->one) / 1e9, timing_mid(&x->one) / 1e9,
           strcmp(x->k->unit, "BYTE") == 0 ? timing_best(&x->one) / 1e9 : 0.0, x->pre_mhz, x->post_mhz);
      bfmt(t, "TPUT name=%s unit=%s threads=%d gops_best=%.4f gops_median=%.4f gbs_best=%.4f status=ok\n",
           x->k->name, x->k->unit, n, timing_best(&x->all) / 1e9, timing_mid(&x->all) / 1e9,
           strcmp(x->k->unit, "BYTE") == 0 ? timing_best(&x->all) / 1e9 : 0.0);
    }
  double same_min = 0, cross_min = 0;
  int pairs = 0;
  if (r->have_lse) {
    bfmt(t, "LSE threads=%d clock_classes=%d", n, r->classes);
    for (int i = 0; i < n; ++i) bfmt(t, " clk%d_mhz=%.0f", i, r->clk[i]);
    bput(t, "\n", 1);
    for (int a = 0; a < n; ++a)
      for (int b = a + 1; b < n; ++b) {
        const double ns = r->lse->ns[a * MAXTHREADS + b];
        const char *cls = lse_class(r, a, b);
        ++pairs;
        if (strcmp(cls, "same") == 0 && (!same_min || ns < same_min)) same_min = ns;
        if (strcmp(cls, "cross") == 0 && (!cross_min || ns < cross_min)) cross_min = ns;
        bfmt(t, "LSE pair=%d,%d ns=%.1f clk_a_mhz=%.0f clk_b_mhz=%.0f class=%s\n", a, b, ns, r->clk[a], r->clk[b], cls);
      }
    bfmt(t, "LSE summary pairs=%d same_min_ns=%.1f cross_min_ns=%.1f\n", pairs, same_min, cross_min);
  }
  if (r->have_stream) {
    bfmt(t, "STREAM setup mib_per_array=%zu elements=%zu\n", o->stream_mib, r->sw.n);
    for (int k = 0; k < NSTREAM; ++k)
      for (int c = 0; c < 2; ++c)
        bfmt(t, "STREAM kernel=%s threads=%d gbps_best=%.2f gbps_median=%.2f verify=%s\n", stream_name[k], c ? n : 1,
             timing_best(&r->sr[k].t[c]) / 1e9, timing_mid(&r->sr[k].t[c]) / 1e9, r->sr[k].verify ? "ok" : "FAIL");
  } else if (!o->no_stream) bs(t, "STREAM status=unavailable\n");
  bfmt(t, "ORYON_END rc=%d\n", rc);

  /* the same content as one JSON object */
  bs(j, "{\"tool\":\"oryon_isa_stream_bench\",\"version\":");
  bjson_str(j, VERSION);
  bfmt(j, ",\"rc\":%d,\"host\":{\"ncpu\":%" PRId64 ",\"memsize_bytes\":%" PRId64 ",\"threads\":%d,\"model\":", rc, h->ncpu,
       h->memsize, n);
  bjson_str(j, h->model);
  bs(j, ",\"perflevel_logicalcpu\":[");
  for (int i = 0; i < h->nperf; ++i) bfmt(j, "%s%" PRId64, i ? "," : "", h->perf[i]);
  bs(j, "]");
  if (h->brand[0]) { bs(j, ",\"brand\":"); bjson_str(j, h->brand); }
  if (h->cpufreq[0]) { bs(j, ",\"cpufreq_state\":"); bjson_str(j, h->cpufreq); }
  if (h->gpustate[0]) { bs(j, ",\"gpu_state\":"); bjson_str(j, h->gpustate); }
  bs(j, "},\"args\":{\"probe_el0\":");
  bfmt(j, "%d,\"self_test\":%d,\"repeat\":%d,\"budget_ms\":%.0f,\"stream_mib\":%zu},", o->probe_el0, o->self_test, o->repeat,
       o->budget * 1e3, o->stream_mib);
  bs(j, "\"hw_optional\":{");
  for (size_t i = 0; i < r->list->n; ++i) {
    if (i) bs(j, ",");
    bjson_str(j, r->list->v[i].name);
    bs(j, ":");
    bjson_str(j, r->list->v[i].value);
  }
  bs(j, "},\"isa\":[");
  for (int i = 0; i < NPROBES; ++i) {
    const struct probe *p = &kProbes[i];
    const int adv = r->kj.adv[i];
    if (i) bs(j, ",");
    bs(j, "{\"feature\":");
    bjson_str(j, p->name);
    bfmt(j, ",\"advertised\":\"%s\",\"tested_el0\":\"%s\",\"threads\":%d,\"threads_total\":%d,\"sysctl\":[",
         adv > 0 ? "yes" : adv == 0 ? "no" : "absent", st_name[r->worst[i]], r->good[i], n);
    int first = 1;
    for (size_t k = 0; p->sysctls[k]; ++k) {
      const char *v = opt_value(r->list, p->sysctls[k]);
      if (!v) continue;
      if (!first) bs(j, ",");
      first = 0;
      bs(j, "{\"name\":");
      bjson_str(j, p->sysctls[k]);
      bs(j, ",\"value\":");
      bjson_str(j, v);
      bs(j, "}");
    }
    bs(j, "]}");
  }
  bfmt(j, "],\"clock\":{\"adds\":%d,\"solo\":{\"best_mhz\":%.1f,\"median_mhz\":%.1f},\"workers\":[",
       ADD_CYCLES, r->solo.mhz[0], r->solo.median[0]);
  for (int i = 0; n > 1 && i < n; ++i)
    bfmt(j, "%s{\"worker\":%d,\"best_mhz\":%.1f,\"median_mhz\":%.1f}",
         i ? "," : "", i, r->parallel.mhz[i], r->parallel.median[i]);
  bs(j, "]},\"throughput\":");
  if (o->no_tput) bs(j, "null");
  else {
    bs(j, "[");
    for (int k = 0; k < NTKERNEL; ++k) {
      const struct tresult *x = &r->tr[k];
      const int byte = strcmp(x->k->unit, "BYTE") == 0;
      if (k) bs(j, ",");
      bs(j, "{\"name\":");
      bjson_str(j, x->k->name);
      bs(j, ",\"unit\":");
      bjson_str(j, x->k->unit);
      bs(j, ",\"family\":");
      bjson_str(j, x->k->family);
      if (!x->ok) { bs(j, ",\"status\":\"skip\"}"); continue; }
      bfmt(j, ",\"status\":\"ok\",\"one_thread\":{\"gops_best\":%.6f,\"gops_median\":%.6f,\"gbs_best\":%.6f,\"pre_mhz\":%.1f,\"post_mhz\":%.1f},"
               "\"all_threads\":{\"threads\":%d,\"gops_best\":%.6f,\"gops_median\":%.6f,\"gbs_best\":%.6f}}",
           timing_best(&x->one) / 1e9, timing_mid(&x->one) / 1e9, byte ? timing_best(&x->one) / 1e9 : 0.0, x->pre_mhz, x->post_mhz, n,
           timing_best(&x->all) / 1e9, timing_mid(&x->all) / 1e9, byte ? timing_best(&x->all) / 1e9 : 0.0);
    }
    bs(j, "]");
  }
  bs(j, ",\"lse\":");
  if (!r->have_lse) bs(j, "null");
  else {
    bs(j, "{\"clock_classes\":");
    bfmt(j, "%d,\"clock_mhz\":[", r->classes);
    for (int i = 0; i < n; ++i) bfmt(j, "%s%.1f", i ? "," : "", r->clk[i]);
    bfmt(j, "],\"same_min_ns\":%.3f,\"cross_min_ns\":%.3f,\"pairs\":[", same_min, cross_min);
    pairs = 0;
    for (int a = 0; a < n; ++a)
      for (int b = a + 1; b < n; ++b)
        bfmt(j, "%s{\"a\":%d,\"b\":%d,\"ns\":%.3f,\"class\":\"%s\"}", pairs++ ? "," : "", a, b, r->lse->ns[a * MAXTHREADS + b],
             lse_class(r, a, b));
    bs(j, "]}");
  }
  bs(j, ",\"stream\":");
  if (!r->have_stream) bs(j, "null");
  else {
    int verify = 1;
    for (int k = 0; k < NSTREAM; ++k) verify &= r->sr[k].verify;
    bfmt(j, "{\"mib_per_array\":%zu,\"elements\":%zu,\"verify\":\"%s\",\"cases\":[", o->stream_mib, r->sw.n,
         verify ? "ok" : "FAIL");
    int c = 0;
    for (int k = 0; k < NSTREAM; ++k)
      for (int t = 0; t < 2; ++t)
        bfmt(j, "%s{\"kernel\":\"%s\",\"threads\":%d,\"gbps_best\":%.4f,\"gbps_median\":%.4f}", c++ ? "," : "",
             stream_name[k], t ? n : 1, timing_best(&r->sr[k].t[t]) / 1e9, timing_mid(&r->sr[k].t[t]) / 1e9);
    bs(j, "]}");
  }
  bfmt(j, ",\"selftest\":{\"ran\":%d,\"failed\":%d}}\n", r->st_ran, r->st_failed);
}

static int write_all(const char *path, const struct buf *b, FILE *fallback)
{
  if (!path) { fwrite(b->p, 1, b->n, fallback); return ferror(fallback) != 0; }
  FILE *f = fopen(path, "w");
  if (!f) { fprintf(stderr, "oryon: cannot write %s: %s\n", path, strerror(errno)); return 1; }
  const size_t w = fwrite(b->p, 1, b->n, f);
  if (fclose(f) != 0 || w != b->n) { fprintf(stderr, "oryon: short write on %s\n", path); return 1; }
  return 0;
}

int main(int argc, char **argv)
{
  struct opts o;
  if (!parse_args(argc, argv, &o)) return 0;
  g_log = (o.json && !*o.json && !o.out) ? stderr : stdout;   /* a JSON object on stdout must stay alone there */
  static struct results r;
  static struct lsework lse;
  struct optlist list = { NULL, 0 };
  struct hostinfo h;
  struct buf text = { NULL, 0, 0 }, json = { NULL, 0, 0 };
  memset(&r, 0, sizeof r);
  r.list = &list;
  r.lse = &lse;
  int rc = 0;

  enum_hw_optional(&list);
  inputs_build();
  guard_install();
  host_fill(&h);
  if (o.self_test) {
    r.st_ran = 1;
    r.st_failed = self_test();
    rc |= r.st_failed != 0;
  }
  r.solo.n = 1;
  clock_worker(&r.solo, 0);  /* before any parallel work, including the ISA tests */
  run_probes(&r.kj, &list, o.threads, o.probe_el0);
  const int n = r.kj.nth;
  if (n != o.threads) {
    fprintf(stderr, "oryon: incomplete probe pool\n");
    free(list.v);
    return 2;
  }
  for (int i = 0; i < NPROBES; ++i) {
    r.worst[i] = probe_worst(&r.kj, i, &r.good[i]);
    if (r.kj.adv[i] > 0 && (r.worst[i] == ST_MISMATCH || r.worst[i] == ST_TRAP)) rc = 1;   /* a regression */
  }

  struct pool pool;
  uint8_t *tbuf = NULL;
  pool_start(&pool, n);
  if (pool.n != n) {
    pool_stop(&pool);
    fprintf(stderr, "oryon: incomplete worker pool\n");
    free(list.v);
    return 2;
  }
  r.parallel.n = n;
  if (n > 1) pool_run(&pool, clock_worker, &r.parallel);
  if (!o.no_tput) {
    if (posix_memalign((void **)&tbuf, 16, (size_t)n * TBUF_BYTES) == 0) {
      struct twork w = { NULL, tbuf, 0, { 0 } };
      for (int k = 0; k < NTKERNEL; ++k) {
        r.tr[k].k = &kTput[k];
        r.tr[k].ok = family_pass(&r, kTput[k].family);
        w.k = r.tr[k].k;
        tput_measure(&pool, &w, &r.tr[k], o.repeat, o.budget);
      }
    } else { fprintf(stderr, "oryon: no memory for the throughput buffers\n"); o.no_tput = 1; rc = 2; }
  }
  if (!o.no_lse && n > 1) {
    struct clkwork cw = { .n = n };
    pool_run(&pool, clock_worker, &cw);
    memcpy(r.clk, cw.mhz, (size_t)n * sizeof *r.clk);
    r.classes = clock_classes(r.clk, n, &r.threshold);
    lse.samp = calloc((size_t)MAXREP * (size_t)n * (size_t)n, sizeof(double));
    if (lse.samp) {
      lse_measure(&pool, &lse, o.repeat, o.budget < 0.15 ? o.budget : 0.15);
      lse_median(&lse, n, o.repeat);
      r.have_lse = 1;
    }
    free(lse.samp);
  }
  if (!o.no_stream) {
    r.sw.threads = n;
    if (stream_alloc(&r.sw, (o.stream_mib << 20) / sizeof(double))) {
      r.have_stream = 1;
      for (int k = 0; k < NSTREAM; ++k) r.sr[k].verify = 1;
      pool_run(&pool, stream_init_worker, &r.sw);
      stream_case(&pool, &r.sw, 1, o.repeat, r.sr);
      stream_case(&pool, &r.sw, n, o.repeat, r.sr);
      for (int k = 0; k < NSTREAM; ++k) rc |= !r.sr[k].verify;
      free(r.sw.a);
      free(r.sw.b);
      free(r.sw.c);
    } else { fprintf(stderr, "oryon: no memory for the STREAM arrays\n"); rc = 2; }
  }
  pool_stop(&pool);
  free(tbuf);

  report(&text, &json, &r, &o, &h, rc);
  int bad = 0;
  if (o.json && !*o.json) {   /* the JSON object owns stdout; the table only goes to a file */
    if (o.out) bad |= write_all(o.out, &text, stdout);
    bad |= write_all(NULL, &json, stdout);
  } else {
    bad |= write_all(o.out, &text, stdout);
    if (o.json) bad |= write_all(o.json, &json, stdout);
  }
  free(text.p);
  free(json.p);
  free(list.v);
  return bad ? 2 : rc;
}
