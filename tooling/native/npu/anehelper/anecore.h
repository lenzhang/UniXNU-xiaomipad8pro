// SPDX-License-Identifier: BSD-2-Clause-Patent
// The helper's request handling, independent of how requests arrive: the tablet binary feeds it from the PianoAne
// control service, the host tests from a fake transport.
#ifndef PIANO_ANECORE_H
#define PIANO_ANECORE_H
#include <stdint.h>
#include <stdio.h>

#include "anestore.h"
#include "aneworker.h"

typedef struct {
    uint64_t request_id, client_id;
    int32_t pid;
    char process[32];
    uint32_t path, selector;          // kAnePath*, the caller's selector
    uint32_t scalar_in_count;
    uint64_t scalar_in[4];
    uint32_t struct_in, struct_out;   // inline input bytes (at inl), the caller's struct output size
    const uint8_t *inl;
    int answered;                     // the kext already answered the call (a no-wait request with shared events): its
                                      // outcome, an error too, goes only by the completion message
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
    // message (result, final) to the caller's function and refcon. May be NULL (then such requests are refused).
    int (*complete_async)(void *ctx, uint64_t request, uint32_t result, uint64_t callback, uint64_t refcon, const uint64_t *args, uint32_t nargs);
    // The caller of a pending request goes on waiting for up to ms more. May be NULL.
    int (*extend)(void *ctx, uint64_t request, uint32_t ms);
    // A call the kext answered: the message (result, words) the kext sends to the caller's function and refcon if the call
    // ends without the helper's own message (its abort completion). May be NULL (then nothing is set).
    int (*set_abort)(void *ctx, uint64_t request, uint32_t result, uint64_t callback, uint64_t refcon, const uint64_t *args, uint32_t nargs);
} AHTransport;

typedef struct AHCore AHCore;

// Where programs are computed: the system's CPU runtime in piano-ane-cpu, and the DSP through piano-ane-dsp for the programs
// our translation covers. 0 / NULL = the default (the host tests use other values).
typedef struct {
    const char *cpu;                  // path of piano-ane-cpu
    const char *dsp;                  // path of piano-ane-dsp; NULL: no DSP
    double dsp_limit_s;               // for one run: 3. A translation, with its first run and the check of it, gets three times that
    double cpu_limit_s;               // for one run, on top of 20 times what the first one took: 10
    double proof_limit_s;             // for building one procedure, with its first run: 60
    const char *const *env;           // the children's environment: a fixed one, nothing of the helper's
    void (*tune)(AWConfig *config);   // last word on each child's configuration
} AHChildren;

AHCore *ah_create(const AHTransport *transport, const ASConfig *store, const AHChildren *children, FILE *log);   // starts the DSP's child
void ah_destroy(AHCore *core);

// The service loop: ah_poll whenever one of ah_fds is readable and after ah_wake seconds at the latest; it never waits.
// Completes the calls whose work is done. 1: something happened.
enum { kAHMaxFds = 4 };
int ah_poll(AHCore *core);
int ah_fds(const AHCore *core, int fds[kAHMaxFds]);
double ah_wake(const AHCore *core);
int ah_pending(const AHCore *core);           // calls whose callers wait
int ah_dsp_outlook(const AHCore *core);       // 1 = the session is up, 0 = being opened, 2 = a request may open it (idle, or down past its retry time), -1 = down until its retry time, -2 = there never will be one

// Handle one caller request; completes it exactly once through the transport, now or from a later ah_poll. The request's
// memory is not needed after the return.
void ah_handle(AHCore *core, const AHRequest *request);
void ah_cancelled(AHCore *core, uint64_t request_id);      // the transport ended the call: its caller is gone
// The kext answered this call (request->answered) and announces it before the call itself comes: set its failure message.
void ah_announced(AHCore *core, const AHRequest *request);
void ah_client_closed(AHCore *core, uint64_t client_id);

// Keep the raw bytes of the first max_calls calls in dir (one file per blob: the inline input, a create's argument
// block, the reply sent), for working out a layout from a live system. Caller data: the folder stays on the device.
void ah_set_trace(AHCore *core, const char *dir, unsigned max_calls);

// The children's and the readers' states, then one line per program seen: how it is served (input graph / model.mil / refused), why, and
// counters, with where its requests ran (dsp= / cpu= requests/seconds of computing). This is the coverage table.
void ah_write_routes(const AHCore *core, FILE *out);
// Why the program with this identifier was refused the last time; empty when it was not.
void ah_reason(const AHCore *core, const char *cache_id, char *out, size_t len);

#endif
