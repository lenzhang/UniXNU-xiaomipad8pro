/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_BT_TTY_SESSION_H
#define PIANO_BT_TTY_SESSION_H

#include <stdbool.h>
#include "BtH4Boundary.h"
#include <stdint.h>
#if KERNEL
#include <sys/errno.h>
#else
#include <errno.h>
#endif

typedef enum {
    kBtTtyWakeNone,
    kBtTtyWakePending,
    kBtTtyWakeFinished,
} BtTtyWake;

typedef enum {
    kBtTtyRunning,
    kBtTtySuspended,
    kBtTtyShuttingDown,
} BtTtyPower;

/* Access is serialized by the tty lock. The generation identifies an open
 * file, while attached says whether its HCI session still exists. */
typedef struct {
    uint64_t generation;
    int boot;  /* -1 pending, 0 ready, else errno */
    bool open, attached, closing;
    bool user_off;  /* Keep the controller off across PM transitions until startup is requested. */
    /* Down for a plain system sleep: the open file is KEPT (attached and its
     * generation unchanged) and I/O blocks until the wake climb reports. The
     * controller resets underneath the same file, and bluetoothd re-initialises
     * it right after kIOMessageSystemWillPowerOn, which only works if its
     * first write succeeds on the very file it already holds. */
    bool held;
    /* Links the controller has, and devices it waits for (its accept list, a
     * connection being made), for this file. A power cut ends them without an
     * event and bluetoothd sets none of them up again while its file lives. */
    uint32_t links, awaited;
    BtTtyWake wake;
    BtTtyPower power;
    BtH4Boundary tx,rx;
} BtTtySession;

static inline int bt_tty_session_status(const BtTtySession *s, uint64_t generation)
{
    if (!s->open) return ENXIO;
    /* Held for a sleep: a caller that cannot wait sees EAGAIN, one that can
     * waits for the wake climb's result. Never an error while held. */
    if (s->held) return EAGAIN;
    return s->attached && s->generation == generation ? 0 : EIO;
}

/* Park the old receive loop until wake setup or fault teardown finishes.
 * ESTALE signals that a new HCI session is required. */
static inline int bt_tty_session_read_status(const BtTtySession *s, uint64_t generation, bool has_data)
{
    if (s->open && s->generation == generation) {
        if (s->held || s->wake == kBtTtyWakePending) return EAGAIN;
        if (s->wake == kBtTtyWakeFinished) return ESTALE;
    }
    const int status = bt_tty_session_status(s, generation);
    return !status && !has_data ? EAGAIN : status;
}

static inline bool bt_tty_session_read_ready(const BtTtySession *s, bool has_data)
{
    return bt_tty_session_read_status(s, s->generation, has_data) != EAGAIN;
}

static inline int bt_tty_session_attach(BtTtySession *s)
{
    if (s->boot) return s->boot < 0 ? EAGAIN : s->boot;
    s->tx.have = s->rx.have = 0;
    s->tx.left = s->rx.left = 0;
    s->links = s->awaited = 0;
    s->attached = true;
    return 0;
}

/* From the UART owner. A session that is fenced for a power cut keeps what it
 * had at that moment. */
static inline void bt_tty_session_devices(BtTtySession *s, uint32_t links, uint32_t awaited)
{
    if (!s->attached || s->held || s->power != kBtTtyRunning) return;
    s->links = links;
    s->awaited = awaited;
}

static inline bool bt_tty_session_close(BtTtySession *s)
{
    /* The final close requests Off even while PM holds the attached file. */
    const bool stop = s->attached && s->power != kBtTtyShuttingDown;
    if (stop) {
        s->user_off = s->closing = true;
        if (s->power == kBtTtyRunning) s->boot = -1;
    }
    ++s->generation;
    s->open = s->attached = s->held = false;
    s->wake = kBtTtyWakeNone;
    return stop;
}

static inline void bt_tty_session_closed(BtTtySession *s, int error)
{
    s->closing = false;
    if (s->power == kBtTtyRunning) s->boot = error ? error : ENETDOWN;
}

static inline bool bt_tty_session_request_on(BtTtySession *s, bool restart)
{
    if (s->power != kBtTtyRunning || s->closing) return false;
    s->user_off = false;
    if (restart) s->boot = -1;
    return true;
}

static inline bool bt_tty_session_result(BtTtySession *s, int boot)
{
    /* A startup result can race the last close of the serial endpoint. */
    if (s->power != kBtTtyRunning || s->user_off) return false;
    if (s->held) {
        s->held = false;
        if (boot > 0) {
            /* The wake climb failed: retire the held file exactly as a sleep
             * retire did (EIO on write, ESTALE on read once this result is
             * seen), so the daemon's restart path stays the fallback. */
            s->attached = false;
            s->wake = kBtTtyWakeFinished;
        }
        /* boot == 0: the controller is back underneath the SAME open file —
         * no retire, no ESTALE, no reopen; the held write proceeds. */
    } else {
        if (boot > 0) s->attached = false;
        if (s->wake == kBtTtyWakePending) s->wake = kBtTtyWakeFinished;
    }
    s->boot = boot;
    return true;
}

/* The wake deadline passed with no climb result: retire the held file exactly
 * as a failed climb would. A late result lands as today's wake retire
 * (wake Pending until that result, then Finished with its reopen line). */
static inline bool bt_tty_session_hold_expire(BtTtySession *s, int error)
{
    if (!s->held) return false;
    s->held = false;
    s->attached = false;
    s->wake = kBtTtyWakePending;
    s->boot = error;
    return true;
}

static inline bool bt_tty_session_off(BtTtySession *s, int error, BtTtyPower power)
{
    if (s->power == kBtTtyShuttingDown ||
        (power == kBtTtyRunning && (s->power != kBtTtyRunning || s->user_off))) return false;
    /* The cold climb drops both rings and worker staging. A partial H4
     * packet at the file boundary would splice a payload into a fresh stream.
     * Retire just that file through the existing wake-reopen path. The same
     * for a session with devices: bluetoothd would go on with links that are
     * gone and wait for devices the controller no longer looks for. */
    const bool split = s->tx.have || s->tx.left || s->rx.have || s->rx.left;
    const bool devices = s->links || s->awaited;
    if (power == kBtTtySuspended && s->open && s->attached && !split && !devices) {
        /* A plain system sleep does NOT retire the open file: the wake climb
         * brings the controller back underneath the same generation. Shutdown,
         * restart, faults and files nobody attached still retire as before. */
        s->held = true;
        s->boot = error;
        s->power = power;
        return true;
    }
    const bool retire_reader = s->attached || s->wake != kBtTtyWakeNone;
    s->attached = s->held = false;
    s->wake = kBtTtyWakeNone;
    if (retire_reader && power == kBtTtySuspended) s->wake = kBtTtyWakePending;
    s->boot = error;
    s->power = power;
    return true;
}

static inline bool bt_tty_session_fault(BtTtySession *s, int error)
{
    /* The reader parks until the teardown is done, at every fault: the daemon
     * then reopens, and launchd paces one that restarts. */
    const bool attached = s->attached;
    if (!bt_tty_session_off(s, error, kBtTtyRunning)) return false;
    if (attached) s->wake = kBtTtyWakePending;
    return true;
}

static inline bool bt_tty_session_fault_finished(BtTtySession *s)
{
    if (s->power != kBtTtyRunning || s->boot <= 0 || s->wake != kBtTtyWakePending) return false;
    s->wake = kBtTtyWakeFinished;
    return true;
}

static inline bool bt_tty_session_resume(BtTtySession *s)
{
    if (s->power != kBtTtySuspended) return false;
    s->power = kBtTtyRunning;
    s->boot = s->user_off ? ENETDOWN : -1;
    return true;
}

#endif
