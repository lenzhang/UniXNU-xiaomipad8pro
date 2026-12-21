/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "BtTtySession.h"
#include "qbt_transport.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

struct sysctl_req {
    void *oldptr;
    size_t oldlen, oldidx;
    const void *newptr;
    size_t newlen;
};

static int sysctl_out(struct sysctl_req *req, const void *value, size_t len)
{
    req->oldidx += len;
    if (!req->oldptr) return 0;
    if (req->oldlen < len) return ENOMEM;
    memcpy(req->oldptr, value, len);
    return 0;
}

static int __attribute__((unused)) sysctl_in(struct sysctl_req *req, void *value, size_t len)
{
    if (req->newlen < len) return EINVAL;
    memcpy(value, req->newptr, len);
    return 0;
}

#define SYSCTL_HANDLER_ARGS (int oidp __attribute__((unused)), void *arg1 __attribute__((unused)), \
                              int arg2 __attribute__((unused)), struct sysctl_req *req)
#define SYSCTL_IN sysctl_in
#define SYSCTL_OUT sysctl_out
#define BT_LOG(...) ((void)0)
#define PZERO 0
#define PCATCH 0

static bool bt_tty_lock;
static void lck_mtx_lock(bool *lock) { assert(!*lock); *lock = true; }
static void lck_mtx_unlock(bool *lock) { assert(*lock); *lock = false; }
static unsigned sleeps, wakeups;
#define msleep(channel, lock, flags, name, timeout) ((void)(timeout), ++sleeps, EWOULDBLOCK)
#define wakeup(channel) ((void)(channel), ++wakeups)

static struct {
    BtTtySession session;
    bool power_busy, power_pending;
    int power_result;
} bt_tty;
static struct qbt_transport_ops bt_ops;
volatile uint32_t qbt_transport_activity[4];
bool qbt_bt_trace_enabled;

#include "tty.inc"

static bool radio_powered;
static unsigned requests;
static int worker_error;

static int worker_power(void *context, bool on)
{
    (void)context;
    assert(on && !bt_tty_lock);
    ++requests;
    if (worker_error) return worker_error;
    assert(qbt_transport_request_on(!radio_powered));
    lck_mtx_lock(&bt_tty_lock);
    radio_powered = true;
    assert(bt_tty_session_result(&bt_tty.session, 0));
    bt_tty_ack_start(0);
    lck_mtx_unlock(&bt_tty_lock);
    return 0;
}

static int sysctlbyname(const char *name, void *oldptr, size_t *oldlen, void *newptr, size_t newlen)
{
    assert(!strcmp(name, "machdep.piano_bt_power_on"));
    assert(!oldptr && !oldlen && newptr && newlen == sizeof(int));
    struct sysctl_req req = {.newptr = newptr, .newlen = newlen};
    int error = bt_tty_power_on_sysctl(0, NULL, 0, &req);
    if (!error) return 0;
    errno = error;
    return -1;
}

#include "blue-tool.inc"

static void check_read(const char *label, BtTtySession session, bool powered, bool pending)
{
    bt_tty.session = session;
    bt_tty.power_busy = bt_tty.power_pending = pending;
    bt_tty.power_result = pending ? EINPROGRESS : session.boot;
    radio_powered = powered;
    unsigned char before[sizeof(bt_tty)];
    memcpy(before, &bt_tty, sizeof(before));
    const unsigned old_sleeps = sleeps, old_wakeups = wakeups, old_requests = requests;
    const unsigned power_activity = qbt_transport_activity[0], boot_activity = qbt_transport_activity[1];

    printf("read: %s\n", label);
    fflush(stdout);
    struct sysctl_req size = {0};
    assert(!bt_tty_power_on_sysctl(0, NULL, 0, &size) && size.oldidx == sizeof(int));
    for (unsigned i = 0; i < 2; ++i) {
        int value = 123;
        struct sysctl_req read = {.oldptr = &value, .oldlen = sizeof(value)};
        assert(!bt_tty_power_on_sysctl(0, NULL, 0, &read));
        assert(radio_powered == powered && requests == old_requests);
        assert(value == session.boot);
        if (session.boot >= 0) {
            read.oldidx = 0;
            value = 123;
            assert(!bt_tty_boot_sysctl(0, NULL, 0, &read));
            assert(read.oldidx == sizeof(value) && value == session.boot);
        }
        assert(!memcmp(before, &bt_tty, sizeof(before)));
        assert(sleeps == old_sleeps && wakeups == old_wakeups);
        assert(qbt_transport_activity[0] == power_activity && qbt_transport_activity[1] == boot_activity);
        assert(!bt_tty_lock);
    }
}

int main(void)
{
    bt_ops.power = worker_power;
    const BtTtySession on = {.open = true, .attached = true};
    BtTtySession closing = on;
    assert(bt_tty_session_close(&closing));
    BtTtySession off = closing;
    bt_tty_session_closed(&off, 0);
    BtTtySession shutdown = on;
    assert(bt_tty_session_off(&shutdown, ENETDOWN, kBtTtyShuttingDown));
    BtTtySession held = on;
    assert(bt_tty_session_off(&held, ENETDOWN, kBtTtySuspended));
    BtTtySession waking = held;
    assert(bt_tty_session_resume(&waking));

    check_read("user off", off, false, false);
    check_read("on", on, true, false);
    check_read("shutting down", shutdown, false, false);
    check_read("sleep hold", held, false, false);
    check_read("closing", closing, true, false);
    check_read("wake pending", waking, false, true);

    bt_tty.session = off;
    bt_tty.power_busy = bt_tty.power_pending = false;
    int value = 1, old = 123;
    struct sysctl_req write = {.oldptr = &old, .oldlen = sizeof(old), .newptr = &value, .newlen = 1};
    assert(bt_tty_power_on_sysctl(0, NULL, 0, &write) == EINVAL);
    assert(!radio_powered && !requests && bt_tty.session.user_off);
    write.newlen = sizeof(value);
    write.oldlen = 1;
    assert(bt_tty_power_on_sysctl(0, NULL, 0, &write) == ENOMEM);
    assert(!radio_powered && !requests && bt_tty.session.user_off);
    write.oldlen = sizeof(old);
    assert(!bt_tty_power_on_sysctl(0, NULL, 0, &write));
    assert(old == ENETDOWN && requests == 1 && radio_powered && bt_tty.session.boot == 0);

    bt_tty.session = off;
    radio_powered = false;
    worker_error = EIO;
    assert(power_on() == EIO && requests == 2 && !radio_powered && bt_tty.session.user_off);
    worker_error = 0;
    assert(!power_on() && requests == 3 && radio_powered && !bt_tty.session.user_off);
    assert(bt_tty.session.boot == 0 && !bt_tty.power_busy && !bt_tty.power_pending);
    puts("PASS Bluetooth sysctl: 6 read states and 5 write cases");
}
