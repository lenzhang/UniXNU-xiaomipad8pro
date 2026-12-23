/* SPDX-License-Identifier: MIT */
/*
 * The AIR parse cache (air/LibraryCache.rs). Weather (VFX) re-parsed its whole metallib,
 * SHA-256 of every function included, for each argument encoder, linked function and
 * specialization (smooth-1220/s1, 12-20). The cache must:
 *  1. share one cold parse across concurrent requests, then hit from a different
 *     buffer with the same content;
 *  2. return the same reflection as an uncached parse;
 *  3. never serve a library for different bytes at the same address and length (content key);
 *  4. stay correct after many distinct contents went through it (eviction).
 * Reads a host metallib (QuartzCore or Core Image); exits 77 (meson skip) when none is present.
 */
#include <stdbool.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool piano_air_functions(const void *bytes, size_t length, void *context,
                         void (*visit)(void *, const void *, size_t, uint32_t));
bool piano_direct_compute_reflection(const void *input, size_t bytes, const char *entry,
                                     const void *constants, size_t constant_count, void *context,
                                     void (*visit)(void *, const void *, size_t, const void *));
void piano_air_parse_stats(uint64_t *hits, uint64_t *misses);

struct pick { char name[256]; uint32_t want; };
static void pick_kernel(void *context, const void *name, size_t length, uint32_t kind)
{
   struct pick *p = context;
   if (!p->name[0] && kind == p->want && length < sizeof(p->name)) {
      memcpy(p->name, name, length);
      p->name[length] = 0;
   }
}
struct refl { unsigned count; unsigned long sum; };
static void reflect(void *context, const void *name, size_t length, const void *binding)
{
   struct refl *r = context;
   (void)binding;
   ++r->count;
   for (size_t i = 0; i < length; ++i)
      r->sum = r->sum * 31 + ((const unsigned char *)name)[i];
}
static unsigned char *slurp(const char *path, size_t *size)
{
   FILE *f = fopen(path, "rb");
   if (!f)
      return NULL;
   fseek(f, 0, SEEK_END);
   long n = ftell(f);
   fseek(f, 0, SEEK_SET);
   unsigned char *bytes = n > 0 ? malloc((size_t)n) : NULL;
   if (bytes && fread(bytes, 1, (size_t)n, f) != (size_t)n) {
      free(bytes);
      bytes = NULL;
   }
   fclose(f);
   *size = bytes ? (size_t)n : 0;
   return bytes;
}
static void stats(uint64_t *h, uint64_t *m) { piano_air_parse_stats(h, m); }
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); return 1; } } while (0)

struct cold_gate {
   pthread_mutex_t mutex;
   pthread_cond_t changed;
   bool go;
};
struct cold_request {
   struct cold_gate *gate;
   const unsigned char *bytes;
   size_t length;
   const char *entry;
   struct refl result;
   bool ok;
};
static void *cold_reflect(void *context)
{
   struct cold_request *req = context;
   pthread_mutex_lock(&req->gate->mutex);
   while (!req->gate->go)
      pthread_cond_wait(&req->gate->changed, &req->gate->mutex);
   pthread_mutex_unlock(&req->gate->mutex);
   req->ok = piano_direct_compute_reflection(req->bytes, req->length, req->entry,
                                              NULL, 0, &req->result, reflect);
   return NULL;
}

int main(int argc, char **argv)
{
   static const char *paths[] = {
      "/System/Library/Frameworks/CoreImage.framework/Versions/A/Resources/ci_filters.metallib",
      "/System/Library/Frameworks/CoreImage.framework/Versions/A/Resources/ci_stdlib.metallib",
   };
   size_t size = 0;
   unsigned char *bytes = NULL;
   const char *used = NULL;
   for (int i = argc > 1 ? -1 : 0; i < 2 && !bytes; ++i) {
      used = i < 0 ? argv[1] : paths[i];
      bytes = slurp(used, &size);
   }
   if (!bytes) {
      printf("SKIP no host metallib\n");
      return 77;
   }
   struct pick p = {.want = 3};
   CHECK(piano_air_functions(bytes, size, &p, pick_kernel), "enumerate %s", used);
   if (!p.name[0]) {
      printf("SKIP no kernel in %s\n", used);
      return 77;
   }
   uint64_t h0, m0, h1, m1, h2, m2;
   stats(&h0, &m0);
   enum { callers = 8 };
   struct cold_gate gate = {.mutex = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER};
   struct cold_request requests[callers];
   pthread_t workers[callers];
   unsigned active = 0;
   for (; active < callers; ++active) {
      requests[active] = (struct cold_request){.gate = &gate, .bytes = bytes, .length = size, .entry = p.name};
      if (pthread_create(&workers[active], NULL, cold_reflect, &requests[active]))
         break;
   }
   pthread_mutex_lock(&gate.mutex);
   gate.go = true;
   pthread_cond_broadcast(&gate.changed);
   pthread_mutex_unlock(&gate.mutex);
   for (unsigned i = 0; i < active; ++i)
      pthread_join(workers[i], NULL);
   pthread_cond_destroy(&gate.changed);
   pthread_mutex_destroy(&gate.mutex);
   CHECK(active == callers, "start eight cold library requests");
   const struct refl a = requests[0].result;
   for (unsigned i = 0; i < callers; ++i)
      CHECK(requests[i].ok && requests[i].result.count == a.count && requests[i].result.sum == a.sum,
            "same reflection for caller %u", i);
   stats(&h1, &m1);
   CHECK(m1 == m0 + 1 && h1 == h0 + callers - 1, "cold callers share one parse (hits %llu->%llu misses %llu->%llu)",
         (unsigned long long)h0, (unsigned long long)h1, (unsigned long long)m0, (unsigned long long)m1);
   struct refl b = {0}, c = {0};
   unsigned char *copy = malloc(size);
   CHECK(copy, "allocate alternate input");
   memcpy(copy, bytes, size);
   CHECK(piano_direct_compute_reflection(copy, size, p.name, NULL, 0, &b, reflect), "reflect 2");
   stats(&h2, &m2);
   CHECK(h2 == h1 + 1 && m2 == m1, "same content, other buffer: a hit (hits %llu->%llu misses %llu->%llu)",
         (unsigned long long)h1, (unsigned long long)h2, (unsigned long long)m1, (unsigned long long)m2);
   CHECK(a.count == b.count && a.sum == b.sum && a.count, "same reflection from the cache (%u/%lu vs %u/%lu)",
         a.count, a.sum, b.count, b.sum);
   /* Same address, same length, other content: flip one byte in the last function's region (a
    * byte the container's hashes cover) -> the parse must run again (miss) and, since that
    * bitcode no longer matches its HASH, fail or succeed on its own, never as a hit. */
   copy[size - 1] ^= 0x5a;
   uint64_t h3, m3;
   (void)piano_direct_compute_reflection(copy, size, p.name, NULL, 0, &c, reflect);
   stats(&h3, &m3);
   CHECK(h3 == h2, "changed bytes at the same address must not hit (hits %llu->%llu)",
         (unsigned long long)h2, (unsigned long long)h3);
   /* Bound: 40 more distinct contents (last byte 0..39; those that parse are cached), then the
    * original bytes must still give the original reflection. */
   for (int i = 0; i < 40; ++i) {
      struct refl x = {0};
      copy[size - 1] = (unsigned char)(bytes[size - 1] ^ (0x80 | i));
      (void)piano_direct_compute_reflection(copy, size, p.name, NULL, 0, &x, reflect);
   }
   copy[size - 1] = bytes[size - 1];
   struct refl d = {0};
   CHECK(piano_direct_compute_reflection(copy, size, p.name, NULL, 0, &d, reflect), "reflect after restore");
   CHECK(d.count == a.count && d.sum == a.sum, "restored bytes: same reflection");
   uint64_t h4, m4;
   stats(&h4, &m4);
   printf("ok %s kernel=%s bytes=%zu hits=%llu misses=%llu\n", used, p.name, size, (unsigned long long)h4,
          (unsigned long long)m4);
   free(copy);
   free(bytes);
   return 0;
}
