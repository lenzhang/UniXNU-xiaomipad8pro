/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_BT_TTY_SESSION_H
#define PIANO_BT_TTY_SESSION_H

#include <stdbool.h>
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
    /* Parked for a system sleep (W-639): the controller sleeps with its power
     * on, so the file, its queues, its links and its configuration all go on.
     * I/O blocks until the UART is back. */
    bool held;
    BtTtyWake wake;
    BtTtyPower power;
} BtTtySession;

static inline int bt_tty_session_status(const BtTtySession *s, uint64_t generation)
{
    if (!s->open) return ENXIO;
    /* Held for a sleep: a caller that cannot wait sees EAGAIN, one that can
     * waits for the wake climb's result. Never an error while held. */
    if (s->held) return EAGAIN;
    return s->attached && s->generation == generation ? 0 : EIO;
}

/* Stop the old receive loop until wake setup or fault teardown finishes.
 * ESTALE says that a new HCI session is required. bluetoothd does not act on
 * it: any failed read only ends its receive thread, and a failed write is
 * tried again without end. So its process is ended (bt_tty_session_overstays). */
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

/* The file is retired, its controller's climb or teardown is over, and it is
 * still open: its owner has to go, or Bluetooth stays dead. */
static inline bool bt_tty_session_overstays(const BtTtySession *s)
{
    return s->open && s->wake == kBtTtyWakeFinished;
}

static inline int bt_tty_session_attach(BtTtySession *s)
{
    if (s->boot) return s->boot < 0 ? EAGAIN : s->boot;
    s->attached = true;
    return 0;
}

static inline bool bt_tty_session_close(BtTtySession *s)
{
    /* The final close requests Off even while PM holds the attached file. */
    const bool stop = s->attached && s->power != kBtTtyShuttingDown;
    if (stop) {
        s->user_off = s->closing = true;
        if (s->power == kBtTtyRunning) s->boot = -1;
        else s->boot = ENETDOWN;  /* parked: the UART owner cuts its power now */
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
            /* The controller is not back: EIO on write, ESTALE on read, and
             * the daemon starts again. */
            s->attached = false;
            s->wake = kBtTtyWakeFinished;
        }
    } else {
        if (boot > 0) s->attached = false;
        if (s->wake == kBtTtyWakePending) s->wake = kBtTtyWakeFinished;
    }
    s->boot = boot;
    return true;
}

/* The wake deadline passed with no result: the file retires as after a power
 * cut (wake Pending until a late result, then Finished). */
static inline bool bt_tty_session_hold_expire(BtTtySession *s, int error)
{
    if (!s->held) return false;
    s->held = false;
    s->attached = false;
    s->wake = kBtTtyWakePending;
    s->boot = error;
    return true;
}

/* The controller sleeps with its power on. Only a file with a running
 * controller underneath can wait for it. */
static inline bool bt_tty_session_park(BtTtySession *s)
{
    if (s->power != kBtTtyRunning || !s->open || !s->attached || s->held || s->boot) return false;
    s->held = true;
    s->power = kBtTtySuspended;
    return true;
}

/* The controller loses its power: links, accept list and configuration are
 * gone without an event, and bluetoothd sets none of them up again while its
 * file lives (W-630). So the file retires, and the daemon starts again. */
static inline bool bt_tty_session_off(BtTtySession *s, int error, BtTtyPower power)
{
    if (s->power == kBtTtyShuttingDown ||
        (power == kBtTtyRunning && (s->power != kBtTtyRunning || s->user_off))) return false;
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
    /* The reader parks until the teardown is done, at every fault: its owner
     * is ended then, and launchd paces the new one. */
    const bool retired = s->attached || s->wake != kBtTtyWakeNone;   /* a hold that expired, too */
    if (!bt_tty_session_off(s, error, kBtTtyRunning)) return false;
    if (retired) s->wake = kBtTtyWakePending;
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
