// SPDX-License-Identifier: BSD-2-Clause-Patent
// The helper's request handling, independent of how requests arrive: the tablet binary feeds it from the PianoAne
// control service, the host tests from a fake transport.
#ifndef PIANO_ANECORE_H
#define PIANO_ANECORE_H
#include <stdint.h>
#include <stdio.h>

#include "anestore.h"

typedef struct {
    uint64_t request_id, client_id;
    int32_t pid;
    char process[32];
    uint32_t path, selector;          // kAnePath*, the caller's selector
    uint32_t scalar_in_count;
    uint64_t scalar_in[4];
    uint32_t struct_in, struct_out;   // inline input bytes (at inl), the caller's struct output size
    const uint8_t *inl;
} AHRequest;

typedef struct {
    void *base;                       // mapped at base, length bytes
    uint64_t length, token;
    uint64_t base_offset;             // where the surface's data starts in the mapping
} AHSurface;

// The transport's primitives. Every function returns 0 or a non-zero status; the transport enforces its own bounds.
typedef struct {
    void *ctx;
    int (*complete)(void *ctx, uint64_t request, uint32_t status, const void *struct_out, uint32_t struct_len);
    int (*copy_in)(void *ctx, uint64_t request, uint64_t address, void *buf, uint32_t len);
    int (*copy_out)(void *ctx, uint64_t request, uint64_t address, const void *buf, uint32_t len);
    int (*map_surface)(void *ctx, uint64_t request, uint32_t surface_id, int writable, AHSurface *out);
    int (*unmap)(void *ctx, uint64_t token);
    // A request the caller does not wait for: let the call return (status 0, no output), then send the completion
    // message (result 0, final) to the caller's function and refcon. May be NULL (then such requests are refused).
    int (*complete_async)(void *ctx, uint64_t request, uint64_t callback, uint64_t refcon, const uint64_t *args, uint32_t nargs);
} AHTransport;

typedef struct AHCore AHCore;

AHCore *ah_create(const AHTransport *transport, const ASConfig *store, FILE *log);
void ah_destroy(AHCore *core);

// Handle one caller request; completes it exactly once through the transport.
void ah_handle(AHCore *core, const AHRequest *request);
void ah_client_closed(AHCore *core, uint64_t client_id);

// Keep the raw bytes of the first max_calls calls in dir (one file per blob: the inline input, a create's argument
// block, the reply sent), for working out a layout from a live system. Caller data: the folder stays on the device.
void ah_set_trace(AHCore *core, const char *dir, unsigned max_calls);

// One line per program seen: how it is served (input graph / refused), why, and counters. This is the coverage table.
void ah_write_routes(const AHCore *core, FILE *out);

#endif
