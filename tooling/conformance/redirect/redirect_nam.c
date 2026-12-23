// SPDX-License-Identifier: GPL-2.0-or-later
// redirect_nam.dylib: load a candidate NativeAdrenoMetal into ONE process without installing it (the redirect method).
// Inserted with DYLD_INSERT_LIBRARIES into an ordinary (non-platform, non-hardened) suite process; PIANO_ALT_NAM_EXEC names the
// candidate bundle's executable. Metal's plugin load of ".../NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal"
// (whichever installed path it picks) becomes a load of the candidate; everything else passes through. One line on stderr per
// redirected load ("redirect_nam: FROM -> TO") is the who-proof next to dyld's own DYLD_PRINT_LIBRARIES list.
#include <dlfcn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DYLD_INTERPOSE(_replacement, _replacee)                                                         \
  __attribute__((used)) static struct {                                                                  \
    const void *replacement;                                                                             \
    const void *replacee;                                                                                \
  } _interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = {(const void *)(unsigned long)&_replacement, \
                                                                              (const void *)(unsigned long)&_replacee};

static const char kSuffix[] = "/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal";

static const char *redirect(const char *path) {
  const char *alt = getenv("PIANO_ALT_NAM_EXEC");
  if (!path || !alt || !*alt) return path;
  size_t n = strlen(path), k = sizeof kSuffix - 1;
  if (n < k || strcmp(path + n - k, kSuffix) != 0 || strcmp(path, alt) == 0) return path;
  fprintf(stderr, "redirect_nam: %s -> %s\n", path, alt);
  return alt;
}

static void *redirect_dlopen(const char *path, int mode) { return dlopen(redirect(path), mode); }
DYLD_INTERPOSE(redirect_dlopen, dlopen)

static bool redirect_dlopen_preflight(const char *path) { return dlopen_preflight(redirect(path)); }
DYLD_INTERPOSE(redirect_dlopen_preflight, dlopen_preflight)
