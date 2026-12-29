// SPDX-License-Identifier: BSD-2-Clause-Patent
// Find the compiler input graph that belongs to a neural-engine program, from the daemon's folder naming, and keep a
// copy in the helper's own store on the device (model content never leaves the device and is never packaged).
#ifndef PIANO_ANESTORE_H
#define PIANO_ANESTORE_H
#include <stddef.h>

enum { kASMaxRoots = 4 };
typedef struct {
    // The neural-engine daemons' cache folders (system daemon, per-user daemon). Under each root R the programs are
    // in R/<system build>/ModelAssetsCache and the compiler's input in R/tmp.
    const char *daemon_root[kASMaxRoots];
    int n_roots;
    const char *store_root;   // the helper's store, e.g. /private/var/piano/ane-store
} ASConfig;

// cache_id is "<H1>_<H2>" (two 64-digit upper-case hex numbers). On success graph_dir names a folder with net.plist
// (and the weight file the compiler wrote, when there is one) and source (if not NULL) receives the model path.
// Returns 0, or -1 with the reason in why: the caller refuses the program and records the reason.
int as_resolve(const ASConfig *cfg, const char *cache_id, char *graph_dir, size_t graph_len, char *source, size_t source_len,
               char *why, size_t why_len);

// The helper's rule for a weight file a graph names (used as the graph loader's opener; ctx is unused):
//  1. the file of that base name in the store entry (the compiler's own output, or an earlier copy);
//  2. else an absolute path, opened with the rights of an unprivileged user ("nobody") when the helper is root, so
//     that a graph can never make the helper read a file its requester could not have read. A file on a read-only
//     volume is used in place; any other is first cloned (copy-on-write) or copied into the store entry, because a
//     file that can still be truncated must not stay mapped in the helper.
int as_open_weights(void *ctx, const char *graph_dir, const char *named);

// Scan bytes for the first "<64 hex>_<64 hex>" string (the identifier inside a create request). Returns 1 when found.
int as_find_cache_id(const unsigned char *bytes, size_t len, char out[130]);

// Upper-case hex sha256 of a string (the naming rule's hash).
void as_sha256_hex(const char *s, char out[65]);

#endif
