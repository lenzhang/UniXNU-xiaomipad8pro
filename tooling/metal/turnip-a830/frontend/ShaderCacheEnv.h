// SPDX-License-Identifier: MIT
// Copyright (c) 2026, Leo Zhang.
//
// Where this process's Turnip keeps its on-disk shader (ir3) cache, decided before the first device open.
//
// Turnip is built with Mesa's disk cache (build-turnip-a830.sh: -Dshader-cache=enabled). Mesa picks the directory itself from
// MESA_SHADER_CACHE_DIR, then $XDG_CACHE_HOME, then $HOME/.cache, then the passwd entry's home, and makes it on the spot. A sandboxed
// client (Chrome's GPU helper, a system agent) may not write there, and a denied create is a sandbox violation some profiles answer
// with a signal. So the NAM frontend decides first, for the cache root the plugin has already probed (the m2v directory):
//   - the owner's own MESA_SHADER_CACHE_DIR / MESA_SHADER_CACHE_DISABLE (and the old MESA_GLSL_ names) stand as they are;
//   - the sandbox is asked, without a violation report, whether this process may create files in the cache root; only then
//     <root>/ir3 is made (0700) and MESA_SHADER_CACHE_DIR points at it;
//   - anything else sets MESA_SHADER_CACHE_DISABLE=true, so Mesa never goes on to probe $XDG_CACHE_HOME or $HOME/.cache.
// sandbox_check needs SANDBOX_FILTER_PATH to read its argument as a path: with the report flag alone it ignores the path and answers
// "allowed" for every path (checked on macOS 27.2, tooling/metal/turnip-a830/test-cache-fallback-host.sh). It resolves the path, so
// it can only judge one that exists: the cache root (made by the plugin) before the ir3 directory is made, the directory itself after.
#pragma once

#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <string>

// libsystem_sandbox's SPI; weak, so a system without it is judged by the file system alone.
extern "C" int sandbox_check(pid_t pid, const char *operation, int type, ...) __attribute__((weak_import));

namespace piano_shader_cache {

constexpr int kSandboxCheckNoReport = 0x40000000;   // SANDBOX_CHECK_NO_REPORT
constexpr int kSandboxFilterPath = 1;               // SANDBOX_FILTER_PATH

// May this process create something at the existing path (a directory, for a child) under its sandbox profile?
inline bool sandboxAllowsCreate(const char *path)
{
    if (!sandbox_check)
        return true;
    return sandbox_check(getpid(), "file-write-create", kSandboxCheckNoReport | kSandboxFilterPath, path) == 0;
}

// Sets MESA_SHADER_CACHE_DIR to <cache>/ir3 when this process may use it, else MESA_SHADER_CACHE_DISABLE=true; neither overrides a
// value already in the environment. Returns true when a cache directory is in effect, and in `why` says what decided. `why` is a
// string literal. `cache` is the probed cache root (the plugin's m2v directory), which must exist.
inline bool configure(const char *cache, const char **why)
{
    static const char *const owner[] = {"MESA_SHADER_CACHE_DIR", "MESA_SHADER_CACHE_DISABLE", "MESA_GLSL_CACHE_DIR",
                                        "MESA_GLSL_CACHE_DISABLE"};
    const char *reason = "";
    if (!why)
        why = &reason;
    for (const char *name : owner) {
        if (getenv(name)) {
            *why = "the environment already names it";
            return getenv("MESA_SHADER_CACHE_DIR") || getenv("MESA_GLSL_CACHE_DIR");
        }
    }
    struct stat info;
    std::string ir3;
    bool usable = false;
    if (!cache || !cache[0]) {
        *why = "no cache root";
    } else if (stat(cache, &info) != 0 || !S_ISDIR(info.st_mode)) {
        *why = "the cache root is not a directory";
    } else if (!sandboxAllowsCreate(cache)) {
        *why = "the sandbox denies creating files in the cache root";
    } else {
        ir3 = cache;
        while (ir3.size() > 1 && ir3.back() == '/')
            ir3.pop_back();
        ir3 += "/ir3";
        bool made = false;
        if (stat(ir3.c_str(), &info) == 0) {
            if (!S_ISDIR(info.st_mode))
                *why = "ir3 is not a directory";
            else
                usable = true;
        } else if (mkdir(ir3.c_str(), 0700) == 0) {
            made = usable = true;
        } else if (errno == EEXIST) {
            usable = true;
        } else {
            *why = "the ir3 directory cannot be made";
        }
        // The directory exists now, so the sandbox can judge it itself (a profile may name it), and the file system its modes.
        if (usable && !sandboxAllowsCreate(ir3.c_str())) {
            usable = false;
            *why = "the sandbox denies creating files in the ir3 directory";
        } else if (usable && access(ir3.c_str(), W_OK | X_OK) != 0) {
            usable = false;
            *why = "the ir3 directory is not writable";
        }
        if (!usable && made)
            rmdir(ir3.c_str());
    }
    if (!usable) {
        setenv("MESA_SHADER_CACHE_DISABLE", "true", 0);
        return false;
    }
    setenv("MESA_SHADER_CACHE_DIR", ir3.c_str(), 0);
    *why = "<cache root>/ir3";
    return true;
}

}   // namespace piano_shader_cache
