/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* run-tty-host.py: the stock receive loop's calls against a FIFO that a sleep, a fault or a flush empties, and the end of a retired file's
 * owner. */
#include "BtTtySession.h"
#include "BtUartRing.h"
#include "qbt_transport.h"
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/param.h>
#include <sys/types.h>
#include <time.h>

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
struct proc {
    int pid;
    uint64_t unique;
};
typedef struct proc *proc_t;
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
static bool writes;
static int uiomove(const char *kernel, int n, struct uio *uio)
{
    assert((size_t)n <= uio->left);
    if (writes) memcpy((char *)(uintptr_t)kernel, uio->to, (size_t)n);
    else memcpy(uio->to, kernel, (size_t)n);
    uio->to += n;
    uio->left -= (size_t)n;
    return 0;
}
static bool bt_tty_lock;
static void lck_mtx_lock(bool *lock) { assert(!*lock); *lock = true; }
static void lck_mtx_unlock(bool *lock) { assert(*lock); *lock = false; }
static struct {
    bool rsel_used, wsel_used, tx_busy, writer, power_busy;
    int rsel, wsel;
    struct bt_termios64 termios;
    uint32_t speed, rx_head, rx_len, tx_head, tx_len;
    uint8_t rx[BT_TTY_FIFO], tx[BT_TTY_FIFO];
    BtTtySession session;
    uint64_t rx_dropped;
    unsigned hold_writes, hold_sleeps, hold_writes_total, hold_expires, retired_sleeps, ended;
    uint64_t hold_since_ms, hold_deadline_ms, owner_unique, leave_by_ms;
    int owner_pid;
    char firmware[64];
} bt_tty;
static struct qbt_transport_ops bt_ops;
static uint64_t now_ms;
uint64_t qbt_bt_uptime_ms(void) { return now_ms; }
bool qbt_bt_trace_enabled;
static void bt_tty_termios_default(void) {}
static bool bt_tty_make_node(void) { return true; }
static void bt_tty_ack_start(int error) { (void)error; }
static int bt_tty_power_on(void) { return ENETDOWN; }
static void selrecord(struct proc *p, int *sel, void *wql) { (void)p; (void)sel; (void)wql; }

/* One process table entry, and the kernel's timer. */
static struct proc *alive;
static unsigned references, kills;
static int proc_pid(proc_t p) { return p->pid; }
static uint64_t proc_uniqueid(proc_t p) { return p->unique; }
static proc_t proc_find(int pid)
{
    assert(!bt_tty_lock);
    if (!alive || alive->pid != pid) return NULL;
    ++references;
    return alive;
}
static void proc_rele(proc_t p) { assert(p == alive && references--); }
static void proc_signal(int pid, int signal)
{
    assert(!bt_tty_lock && references && alive->pid == pid && signal == SIGKILL);
    ++kills;
}
static void (*timer)(void *);
static uint64_t timer_ms;
static void bsd_untimeout(void (*f)(void *), void *context) { (void)context; assert(!timer || timer == f); timer = NULL; }
static void bsd_timeout(void (*f)(void *), void *context, struct timespec *after)
{
    (void)context;
    assert(!timer && !after->tv_nsec);
    timer = f;
    timer_ms = now_ms + (uint64_t)after->tv_sec * 1000;
}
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
static void pass(uint64_t ms)
{
    for (const uint64_t end = now_ms + ms; now_ms < end; ++now_ms)
        if (timer && now_ms >= timer_ms) {
            void (*f)(void *) = timer;
            timer = NULL;
            f(NULL);
        }
}
static int put(const void *data, size_t size, int flags)
{
    struct uio uio = {(uint8_t *)(uintptr_t)data, size};
    writes = true;
    const int error = bt_tty_write(0, &uio, flags);
    writes = false;
    return error;
}
static struct proc daemon_ = {165, 1000}, next = {900, 2000}, other = {165, 3000};
static void opened(struct proc *p)
{
    alive = p;
    assert(!bt_tty_open(0, 0, 0, p) && bt_tty.session.attached);
}
static void began(void)
{
    memset(&bt_tty, 0, sizeof bt_tty);
    sleeps = kills = 0;
    timer = NULL;
    asleep = NULL;
    opened(&daemon_);
}
/* What bluetoothd sees of a retired file, as often as it asks. Its receive thread ends at the first failed read, its writes go on. */
static void useless(void)
{
    size_t n;
    for (unsigned i = 0; i < 3; ++i)
        assert(bt_tty_select(0, FREAD, NULL, &daemon_) && bt_tty_select(0, FWRITE, NULL, &daemon_) && get(1, 0, &n) == ESTALE &&
               put(complete, sizeof complete, 0) == EIO);
}
/* Ended once, and the next one's file works. */
static void ends(void)
{
    assert(bt_tty_session_overstays(&bt_tty.session) && !kills);
    useless();
    pass(BT_TTY_LEAVE_MS);
    assert(!kills);
    pass(1);
    assert(kills == 1 && bt_tty.ended == 1 && !references);
    pass(60000);
    bt_tty_end_owner(NULL);   /* a second timer that was already running */
    assert(kills == 1);
    if (bt_tty.session.boot) {   /* the next open starts the controller (bt_tty_power_on) */
        bt_tty_close(0, 0, 0, &daemon_);
        bt_tty.session.boot = 0;
    } else {
        bt_tty_close(0, 0, 0, &daemon_);
    }
    opened(&next);
    size_t n;
    assert(!put(complete, sizeof complete, 0) && bt_tty.tx_len == sizeof complete);
    data();
    assert(!get(sizeof got, 0, &n) && n == sizeof complete);
    pass(60000);
    assert(kills == 1 && !timer);
}
static void cut(void)
{
    qbt_transport_suspend(true, 0);
    size_t n;
    /* The radio is off: a writer hears it at once, a reader waits for the end of the climb. */
    assert(put(complete, sizeof complete, 0) == EIO && !bt_tty_select(0, FREAD, NULL, &daemon_) && get(1, IO_NDELAY, &n) == EAGAIN);
    pass(3600000);
    assert(!kills);
}
static void wake(int error)
{
    assert(bt_tty_session_resume(&bt_tty.session) && qbt_transport_boot_result(error, "", 0));
}
static void faulted(void)
{
    assert(qbt_transport_fault(EIO, 0));
    pass(5000);   /* a slow teardown */
    assert(!kills);
    qbt_transport_fault_finished();
}
static void retired(void)
{
    /* Measured on a tablet on 2027-01-02: a sleep that cut the power, and bluetoothd kept its file. Also with a climb that failed. */
    for (unsigned i = 0; i < 2; ++i) {
        began();
        cut();
        wake(i ? EIO : 0);
        ends();
    }
    /* A fault while the tablet is awake. */
    began();
    faulted();
    ends();
    /* Parked over a sleep, and no answer after it. */
    began();
    assert(qbt_transport_park() && bt_tty_session_resume(&bt_tty.session));
    faulted();
    ends();
    /* Measured on a tablet on 2027-01-03: the resume was good, the stream went on, and 1 ms later its framing was lost. */
    began();
    assert(qbt_transport_park());
    pass(350000);
    wake(0);
    assert(!put(complete, sizeof complete, 0) && bt_tty.session.wake == kBtTtyWakeNone);
    pass(1);
    faulted();
    ends();
    /* The same after the writes' 30 s were over, with both results. */
    for (unsigned i = 0; i < 2; ++i) {
        began();
        assert(qbt_transport_park() && bt_tty_session_resume(&bt_tty.session));
        bt_tty.hold_deadline_ms = now_ms;
        assert(put(complete, sizeof complete, 0) == EIO && bt_tty.hold_expires == 1);
        if (i) faulted();
        else assert(qbt_transport_boot_result(0, "", 0));
        ends();
    }
    /* Asleep again before it was ended: nothing in the sleep, and once after it. */
    began();
    cut();
    wake(0);
    pass(BT_TTY_LEAVE_MS / 2);
    void (*running)(void *) = timer;   /* too late to be cancelled */
    cut();
    wake(0);
    running(NULL);
    pass(1);
    qbt_transport_suspend(true, 0);   /* and once more, for a moment */
    wake(0);
    ends();

    /* Nobody is ended: it left by itself; another process has its pid; a sleep that kept the file; a shutdown. */
    began();
    faulted();
    pass(BT_TTY_LEAVE_MS / 2);
    bt_tty_close(0, 0, 0, &daemon_);
    bt_tty.session.boot = 0;
    opened(&next);
    pass(60000);
    assert(!kills);
    began();
    faulted();
    alive = &other;
    pass(60000);
    assert(!kills && !bt_tty.ended && !references);
    alive = NULL;
    began();
    assert(qbt_transport_park());
    wake(0);
    assert(!timer);
    pass(60000);
    assert(!kills && !timer);
    began();
    qbt_transport_suspend(false, 0);
    pass(60000);
    assert(!kills && !timer);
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
    assert(bt_tty_session_park(&bt_tty.session));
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

    /* Every flush of the input, at every position; TCSANOW and TCSADRAIN keep the input. */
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
            }

    /* A drain that takes longer than its second is no error. */
    start();
    bt_tty.tx_len = 1;
    asleep = timed_out;
    assert(!bt_tty_ioctl(0, BT_TIOCDRAIN, NULL, 0, NULL) && sleeps == 1 && !bt_tty_lock);
    /* Nor is a system sleep in the middle of it: the bytes go out after the wake. */
    start();
    bt_tty.tx_len = 1;
    assert(bt_tty_session_park(&bt_tty.session));
    asleep = timed_out;
    assert(!bt_tty_ioctl(0, BT_TIOCDRAIN, NULL, 0, NULL) && sleeps == 1 && !bt_tty_lock);
    retired();
    puts("PASS Bluetooth tty: waiting reads, sleep, faults, flushes at every position, drain, the end of a retired file's owner");
}
