/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* run-tty-host.py: the read and ioctl calls of the stock receive loop against a FIFO that a sleep, a fault or a flush empties. */
#include "BtTtySession.h"
#include "BtUartRing.h"
#include <assert.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/param.h>
#include <sys/types.h>
#include <time.h>
#ifndef __unused   // macOS: sys/cdefs.h
#define __unused __attribute__((unused))
#endif

#define BT_LOG(...) ((void)0)
#ifndef IO_NDELAY
#define IO_NDELAY 0x10
#endif
#ifndef __APPLE__   /* a BSD kernel's names, with its values */
typedef int64_t user_ssize_t;
#define __unused __attribute__((unused))
#define FREAD 1
#define FWRITE 2
#define PZERO 22
#define PCATCH 0x100
#endif
struct proc;
struct bt_termios64 {
    uint64_t iflag, oflag, cflag, lflag;
    uint8_t cc[20];
    uint32_t pad;
    uint64_t ispeed, ospeed;
};
struct uio {
    uint8_t *to;
    size_t left;
};
#if !defined(__APPLE__) || (defined(_POSIX_C_SOURCE) && !defined(_DARWIN_C_SOURCE))
typedef int64_t user_ssize_t;
typedef unsigned long u_long;
typedef char *caddr_t;
#endif
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#ifndef FREAD
#define FREAD 0x00000001
#endif
#ifndef FWRITE
#define FWRITE 0x00000002
#endif
static user_ssize_t uio_resid(struct uio *uio) { return (user_ssize_t)uio->left; }
static int uiomove(const char *from, int n, struct uio *uio)
{
    assert((size_t)n <= uio->left);
    memcpy(uio->to, from, (size_t)n);
    uio->to += n;
    uio->left -= (size_t)n;
    return 0;
}
static bool bt_tty_lock;
static void lck_mtx_lock(bool *lock) { assert(!*lock); *lock = true; }
static void lck_mtx_unlock(bool *lock) { assert(*lock); *lock = false; }
static struct {
    bool rsel_used, wsel_used, tx_busy;
    int rsel, wsel;
    struct bt_termios64 termios;
    uint32_t speed, rx_head, rx_len, tx_head, tx_len;
    uint8_t rx[BT_TTY_FIFO], tx[BT_TTY_FIFO];
    BtTtySession session;
    uint64_t rx_dropped;
} bt_tty;
static void selwakeup(int *sel) { (void)sel; }
static void bt_kick(void) {}
static void bt_tty_count(unsigned index) { (void)index; }

/* What happens while the caller sleeps. The lock is free then, and the sleep ends only by a wake-up of its own channel. */
static int (*asleep)(void);
static const void *woken;
static unsigned sleeps;
static void wakeup(const void *channel) { if (channel == woken) woken = NULL; }
static int msleep(const void *channel, bool *lock, int priority, const char *name, struct timespec *timeout)
{
    (void)priority;
    (void)name;
    assert(asleep);
    ++sleeps;
    woken = channel;
    lck_mtx_unlock(lock);
    const int error = asleep();
    lck_mtx_lock(lock);
    assert(error || !woken);
    assert(error != EWOULDBLOCK || timeout);
    return error;
}

#include "tty.inc"

static const uint8_t complete[] = {4, 0x0e, 4, 1, 3, 12, 0};
static uint8_t got[64];
static int get(size_t size, int flags, size_t *n)
{
    struct uio uio = {got, size};
    const int error = bt_tty_read(0, &uio, flags);
    *n = size - uio.left;
    return error;
}
static void start(void)
{
    memset(&bt_tty, 0, sizeof bt_tty);
    memset(got, 0, sizeof got);
    bt_tty.session.open = true;
    assert(!bt_tty_session_attach(&bt_tty.session));
    sleeps = 0;
    asleep = NULL;
}
static void result(void)
{
    lck_mtx_lock(&bt_tty_lock);
    bt_tty_wake_readers();
    lck_mtx_unlock(&bt_tty_lock);
}
static int data(void)
{
    assert(qbt_transport_receive(complete, sizeof complete) == sizeof complete);
    return 0;
}
static int sleep_then_data(void)
{
    if (sleeps == 1) {
        assert(bt_tty_session_resume(&bt_tty.session) && bt_tty_session_result(&bt_tty.session, 0));
        result();
        return 0;
    }
    return data();
}
static int teardown(void)
{
    assert(bt_tty_session_fault_finished(&bt_tty.session));
    result();
    return 0;
}
static int closed(void)
{
    bt_tty_session_close(&bt_tty.session);
    result();
    return 0;
}
static int interrupted(void) { return EINTR; }
static int timed_out(void) { return EWOULDBLOCK; }

int main(void)
{
    size_t n;
    /* Data already there: no wait. */
    start();
    data();
    assert(!get(3, 0, &n) && n == 3 && !get(sizeof got, 0, &n) && n == 4 && !sleeps && !memcmp(got, complete + 3, 4));
    /* None: O_NONBLOCK answers at once, any other file waits for it. */
    assert(get(sizeof got, IO_NDELAY, &n) == EAGAIN && !n && !sleeps);
    asleep = data;
    assert(!get(sizeof got, 0, &n) && n == sizeof complete && sleeps == 1 && !memcmp(got, complete, n));
    asleep = interrupted;
    assert(get(sizeof got, 0, &n) == EINTR && !n);

    /* A system sleep between select and read. */
    start();
    assert(bt_tty_session_off(&bt_tty.session, ENETDOWN, kBtTtySuspended) && bt_tty.session.held);
    asleep = sleep_then_data;
    assert(!get(sizeof got, 0, &n) && n == sizeof complete && sleeps == 2);

    /* A fault: the reader leaves with ESTALE after the teardown, each time. */
    for (unsigned i = 0; i < 3; ++i) {
        start();
        assert(bt_tty_session_fault(&bt_tty.session, EIO));
        asleep = teardown;
        assert(get(sizeof got, 0, &n) == ESTALE && sleeps == 1);
    }
    start();
    asleep = closed;
    assert(get(sizeof got, 0, &n) == ENXIO);

    /* Every flush of the input, at every position, keeps count of the packets; TCSANOW and TCSADRAIN keep the input. */
    const struct { u_long command; int what; bool flushes; } calls[] = {
        {BT_TIOCFLUSH, 0, true}, {BT_TIOCFLUSH, FREAD, true}, {BT_TIOCFLUSH, FWRITE, false},
        {BT_TIOCSETAF, 0, true}, {BT_TIOCSETA, 0, false}, {BT_TIOCSETAW, 0, false},
    };
    for (unsigned c = 0; c < sizeof calls / sizeof calls[0]; ++c)
        for (unsigned read = 0; read <= sizeof complete; ++read)
            for (unsigned come = read; come <= sizeof complete; ++come) {
                start();
                bt_tty.rx_head = BT_TTY_FIFO - 3;
                qbt_transport_receive(complete, come);
                if (read) assert(!get(read, 0, &n) && n == read);
                struct bt_termios64 termios = {.cflag = 5};
                assert(!bt_tty_ioctl(0, calls[c].command, calls[c].command == BT_TIOCFLUSH ? (caddr_t)&calls[c].what : (caddr_t)&termios, 0, NULL));
                assert(bt_tty.rx_len == (calls[c].flushes ? 0 : come - read));
                const unsigned at = calls[c].flushes ? come : read;
                const bool split = at && at < sizeof complete;
                assert(bt_tty_session_off(&bt_tty.session, ENETDOWN, kBtTtySuspended) && bt_tty.session.held != split);
            }

    /* A drain that takes longer than its second is no error. */
    start();
    bt_tty.tx_len = 1;
    asleep = timed_out;
    assert(!bt_tty_ioctl(0, BT_TIOCDRAIN, NULL, 0, NULL) && sleeps == 1 && !bt_tty_lock);
    puts("PASS Bluetooth tty: waiting reads, sleep, faults, flushes at every packet position, drain");
}
