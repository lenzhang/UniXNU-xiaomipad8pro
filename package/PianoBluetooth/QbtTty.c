/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* macOS front end of the transport: the serial device /dev/cu.BLTH.
 *
 * macOS bluetoothd reaches an H4 controller through a BSD serial device (its "POSIX" transport: open, TIOCEXCL, tcgetattr,
 * cfmakeraw, tcsetattr, IOSSIOSPEED, then select + read on one thread and write on another). iPadOS uses the UART.SK kernel
 * control and a Skywalk pipe instead (qbt_transport.c). Both front ends implement qbt_transport.h over the same two byte FIFOs;
 * the UART, its speed and the controller's bring-up stay with the board's worker, so the line settings a client sets here are
 * recorded and answered, not applied. */
#include "qbt_transport.h"
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/select.h>
#include <sys/signalvar.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <miscfs/devfs/devfs.h>
#include "BtUartRing.h"
#include "BtTtySession.h"

extern kern_return_t thread_terminate(thread_t);
extern uint64_t proc_uniqueid(proc_t);   /* the kernel's (bsd/kern/kern_proc.c), not in the KPI headers */
#define BT_TTY_NAME "cu.BLTH"
#define BT_LOG(fmt, ...) do { \
    if(qbt_bt_trace_enabled)printf(fmt " [uptime_ms=%llu]\n", ##__VA_ARGS__, qbt_bt_uptime_ms()); \
    else printf(fmt "\n", ##__VA_ARGS__); \
} while(0)
/* The ioctls of a 64-bit client (sys/ttycom.h, sys/filio.h, IOKit/serial/ioss.h). */
#define BT_TIOCGETA   0x40487413u
#define BT_TIOCSETA   0x80487414u
#define BT_TIOCSETAW  0x80487415u
#define BT_TIOCSETAF  0x80487416u
#define BT_TIOCEXCL   0x2000740du
#define BT_TIOCNXCL   0x2000740eu
#define BT_TIOCFLUSH  0x80047410u
#define BT_TIOCDRAIN  0x2000745eu
#define BT_TIOCOUTQ   0x40047473u
#define BT_TIOCMGET   0x4004746au
#define BT_TIOCMSET   0x8004746du
#define BT_TIOCMBIS   0x8004746cu
#define BT_TIOCMBIC   0x8004746bu
#define BT_TIOCSDTR   0x20007479u
#define BT_TIOCCDTR   0x20007478u
#define BT_FIONREAD   0x4004667fu
#define BT_FIONBIO    0x8004667eu
#define BT_FIOASYNC   0x8004667du
#define BT_IOSSIOSPEED 0x80085402u
struct bt_termios64 {
    uint64_t iflag,oflag,cflag,lflag;
    uint8_t cc[20];
    uint32_t pad;
    uint64_t ispeed,ospeed;
};
_Static_assert(sizeof(struct bt_termios64) == 72, "27.3 termios64 ABI");
static struct qbt_transport_ops bt_ops;
/* Kernel STARTUP records are not run for this kext. Initialize before any
 * sysctl or cdev can expose the transport, and retain the lock while its
 * worker and device callbacks exist (stop only unregisters the sysctls). */
static lck_grp_t *bt_tty_grp;
static lck_mtx_t bt_tty_lock;
static unsigned bt_tty_init_claimed;
static struct {
    int major;
    void *node;
    bool node_thread, writer;
    bool rsel_used,wsel_used;
    struct selinfo rsel,wsel;
    struct bt_termios64 termios;
    uint32_t speed;
    uint32_t rx_head,rx_len,tx_head,tx_len;
    bool tx_busy;  /* the worker owns a frame or a command sequence */
    uint8_t rx[BT_TTY_FIFO],tx[BT_TTY_FIFO];
    BtTtySession session;
    bool power_busy,power_pending;
    int power_result;
    /* Writes held while the controller is parked for a system sleep: armed at the sleep entry, the
     * 30 s deadline starts at the wake (a write issued before the sleep
     * completes may wait through the sleep), and the counters feed the
     * machdep.piano_bt_poll_state line. */
    unsigned hold_writes,hold_sleeps,hold_writes_total,hold_expires;
    uint64_t hold_since_ms,hold_deadline_ms;
    unsigned retired_sleeps;  /* sleeps that cut the power under an open file */
    /* Who opened the file, and when it has to have let go of a retired one (0: no such file). */
    int owner_pid;
    uint64_t owner_unique,leave_by_ms;
    unsigned ended;
    char firmware[64];
    uint64_t rx_dropped;
} bt_tty={.major=-1,.session={.boot=-1},.speed=115200};

/* Native stack activity: power requests, reserved, opens, speed requests. */
volatile uint32_t qbt_transport_activity[4];
static inline void bt_tty_count(unsigned index)
{
    (void)__atomic_add_fetch(&qbt_transport_activity[index],1u,__ATOMIC_RELAXED);
}
static void bt_kick(void)
{
    if(bt_ops.wake)bt_ops.wake(bt_ops.context);
}
static void bt_tty_termios_default(void)
{
    memset(&bt_tty.termios,0,sizeof(bt_tty.termios));
    /* The hardware line: 8N1, CREAD, RTS/CTS. */
    bt_tty.termios.cflag=0x300|0x800|0x8000|0x10000|0x20000;
    bt_tty.termios.ispeed=bt_tty.termios.ospeed=bt_tty.speed;
}
/* Called with the lock held. */
static void bt_tty_wake_readers(void)
{
    wakeup(&bt_tty.rx_len);
    if(bt_tty.rsel_used){bt_tty.rsel_used=false;selwakeup(&bt_tty.rsel);}
}
static void bt_tty_wake_writers(void)
{
    wakeup(&bt_tty.tx_len);
    if(bt_tty.wsel_used){bt_tty.wsel_used=false;selwakeup(&bt_tty.wsel);}
}

/* A retired file's owner gets this long from the end of the climb or teardown. bluetoothd never leaves by itself (27.3 on the tablet:
 * 55 minutes; 27.2.1 disassembled), so this is only for one that is on its way out: a write of its that takes 1 s is its own limit,
 * after which it aborts, and this is twice that. launchd starts a process that ran for 10 s or longer again at once. */
#define BT_TTY_LEAVE_MS 2000u
static void bt_tty_end_owner(void *context __unused)
{
    lck_mtx_lock(&bt_tty_lock);
    const bool due=bt_tty.leave_by_ms && qbt_bt_uptime_ms()>=bt_tty.leave_by_ms && bt_tty_session_overstays(&bt_tty.session);
    const int pid=bt_tty.owner_pid;
    const uint64_t unique=bt_tty.owner_unique;
    if(due)bt_tty.leave_by_ms=0;   /* once for each retirement */
    lck_mtx_unlock(&bt_tty_lock);
    if(!due)return;
    /* The pid may be another process's by now. The reference keeps it from being given away before the signal. */
    proc_t p=proc_find(pid);
    const bool same=p && proc_uniqueid(p)==unique;
    if(same) {
        lck_mtx_lock(&bt_tty_lock);
        ++bt_tty.ended;
        lck_mtx_unlock(&bt_tty_lock);
        proc_signal(pid,SIGKILL);
    }
    if(p)proc_rele(p);
    BT_LOG("[bluetooth tty] pid=%d kept the retired file for %u ms: %s",pid,BT_TTY_LEAVE_MS,
           same?"ended, launchd starts it again":"it is gone, another process has the file");
}
/* Called with the lock held, when a climb or a teardown ends. */
static void bt_tty_expect_leave(void)
{
    bsd_untimeout(bt_tty_end_owner,NULL);
    bt_tty.leave_by_ms=0;
    if(!bt_tty_session_overstays(&bt_tty.session))return;
    struct timespec limit={BT_TTY_LEAVE_MS/1000,0};
    bt_tty.leave_by_ms=qbt_bt_uptime_ms()+BT_TTY_LEAVE_MS;
    bsd_timeout(bt_tty_end_owner,NULL,&limit);
}

/* UART owner side. receive returns the bytes taken: all of them while nobody has the device open (discarded), else what
 * fits in the FIFO; the owner keeps the rest and offers it again. */
uint32_t qbt_transport_receive(const uint8_t *data,uint32_t n)
{
    if(!n) return 0;
    lck_mtx_lock(&bt_tty_lock);
    if(!bt_tty.session.attached || bt_tty.session.held) {
        bt_tty.rx_dropped+=n;lck_mtx_unlock(&bt_tty_lock);return n;
    }
    if(n>BT_TTY_FIFO-bt_tty.rx_len) n=BT_TTY_FIFO-bt_tty.rx_len;
    if(n) {
        bt_tty_fifo_put(bt_tty.rx,bt_tty.rx_head,&bt_tty.rx_len,data,n);
        bt_tty_wake_readers();
    }
    lck_mtx_unlock(&bt_tty_lock);
    return n;
}
uint32_t qbt_transport_tx_pending(void)
{
    lck_mtx_lock(&bt_tty_lock);
    uint32_t n=bt_tty.tx_len;
    lck_mtx_unlock(&bt_tty_lock);
    return n;
}
uint32_t qbt_transport_tx_take(uint8_t *data,uint32_t max)
{
    lck_mtx_lock(&bt_tty_lock);
    uint32_t n=bt_tty.tx_len<max?bt_tty.tx_len:max;
    if(!bt_tty.session.attached || bt_tty.session.held) n=0;
    if(n)bt_tty.tx_busy=true;
    bt_tty_fifo_get(bt_tty.tx,&bt_tty.tx_head,&bt_tty.tx_len,data,n);
    if(n) bt_tty_wake_writers();
    lck_mtx_unlock(&bt_tty_lock);
    return n;
}
void qbt_transport_tx_done(void)
{
    lck_mtx_lock(&bt_tty_lock);
    if(bt_tty.tx_busy) {
        bt_tty.tx_busy=false;
        bt_tty_wake_writers();
    }
    lck_mtx_unlock(&bt_tty_lock);
}
bool qbt_transport_request_on(bool restart)
{
    lck_mtx_lock(&bt_tty_lock);
    const bool accepted=bt_tty.power_pending && bt_tty_session_request_on(&bt_tty.session,restart);
    lck_mtx_unlock(&bt_tty_lock);
    return accepted;
}
bool qbt_transport_resume(bool *enabled)
{
    lck_mtx_lock(&bt_tty_lock);
    const bool resumed=bt_tty_session_resume(&bt_tty.session);
    *enabled=!bt_tty.session.user_off;
    if(resumed && bt_tty.session.held) {
        /* Held writes get 30 s from the wake, not from the sleep entry. */
        bt_tty.hold_deadline_ms=qbt_bt_uptime_ms()+30000;
    }
    lck_mtx_unlock(&bt_tty_lock);
    return resumed;
}

bool qbt_transport_attached(void)
{
    lck_mtx_lock(&bt_tty_lock);
    const bool attached=bt_tty.session.attached;
    lck_mtx_unlock(&bt_tty_lock);
    return attached;
}

/* Called with the tty lock held. */
static void bt_tty_ack_start(int error)
{
    if(!bt_tty.power_pending)return;
    bt_tty.power_pending=false;
    bt_tty.power_result=error;
    wakeup(&bt_tty.power_pending);
}

/* Asks the worker to start the controller and waits for its result (the worker keeps a running controller as it is).
 * Called without the lock; returns 0 or an errno. */
static int bt_tty_power_on(void)
{
    int error=0,result;
    struct timespec timeout={30,0};
    lck_mtx_lock(&bt_tty_lock);
    while((bt_tty.session.closing || bt_tty.power_busy) && !error)
        error=msleep(&bt_tty.power_busy,&bt_tty_lock,PZERO|PCATCH,"btpowerq",&timeout);
    if(error){lck_mtx_unlock(&bt_tty_lock);return error;}
    if(bt_tty.session.power!=kBtTtyRunning){lck_mtx_unlock(&bt_tty_lock);return ENETDOWN;}
    /* Keep the request slot until the caller has consumed its result. */
    bt_tty.power_busy=bt_tty.power_pending=true;
    bt_tty.power_result=EINPROGRESS;
    lck_mtx_unlock(&bt_tty_lock);
    error=bt_ops.power(bt_ops.context,true);
    lck_mtx_lock(&bt_tty_lock);
    if(error)bt_tty_ack_start(error);
    error=0;
    while(bt_tty.power_pending && !error)error=msleep(&bt_tty.power_pending,&bt_tty_lock,PZERO|PCATCH,"btpower",&timeout);
    result=bt_tty.power_result;
    bt_tty.power_pending=bt_tty.power_busy=false;
    wakeup(&bt_tty.power_busy);
    lck_mtx_unlock(&bt_tty_lock);
    return error?error:result;
}

/* The serial device. One client at a time, as the daemon asks with TIOCEXCL. */
static int bt_tty_open(dev_t dev __unused,int flags __unused,int devtype __unused,struct proc *p)
{
    if(qbt_bt_trace_enabled)BT_LOG("[bluetooth tty] open begin pid=%d",proc_pid(p));
    lck_mtx_lock(&bt_tty_lock);
    if(bt_tty.session.open){
        lck_mtx_unlock(&bt_tty_lock);
        if(qbt_bt_trace_enabled)BT_LOG("[bluetooth tty] open end error=%d",EBUSY);
        return EBUSY;
    }
    bt_tty.session.open=true;
    bt_tty.owner_pid=proc_pid(p);
    bt_tty.owner_unique=proc_uniqueid(p);
    bt_tty.tx_busy=false;
    bt_tty.rx_head=bt_tty.rx_len=bt_tty.tx_head=bt_tty.tx_len=0;
    bt_tty_termios_default();
    /* The worker's first bring-up may still be running: wait for its result before deciding. */
    struct timespec timeout={30,0};
    int error=0;
    while((bt_tty.session.closing || bt_tty.session.boot<0) && !error)
        error=msleep(&bt_tty.session.boot,&bt_tty_lock,PZERO|PCATCH,"btopen",&timeout);
    int boot=bt_tty.session.boot;
    /* A client on a stopped controller restarts it. */
    if(!error && boot>0) {
        lck_mtx_unlock(&bt_tty_lock);
        error=bt_tty_power_on();
        lck_mtx_lock(&bt_tty_lock);
    }
    if(!error)error=bt_tty_session_attach(&bt_tty.session);
    if(error)bt_tty_session_close(&bt_tty.session);
    lck_mtx_unlock(&bt_tty_lock);
    bt_tty_count(2);
    BT_LOG("[bluetooth tty] open pid=%d boot=%d error=%d",proc_pid(p),boot,error);
    if(error==EWOULDBLOCK)error=EIO;
    if(!error)bt_kick();
    if(qbt_bt_trace_enabled)BT_LOG("[bluetooth tty] open end error=%d",error);
    return error;
}
static int bt_tty_close(dev_t dev __unused,int flags __unused,int devtype __unused,struct proc *p __unused)
{
    lck_mtx_lock(&bt_tty_lock);
    const bool stop=bt_tty_session_close(&bt_tty.session);
    if(stop)bt_tty_ack_start(ENETDOWN);
    bt_tty_wake_readers();bt_tty_wake_writers();
    BT_LOG("[bluetooth tty] close rx_dropped=%llu",bt_tty.rx_dropped);
    bt_tty.tx_busy=false;
    bt_tty.rx_head=bt_tty.rx_len=bt_tty.tx_head=bt_tty.tx_len=0;
    lck_mtx_unlock(&bt_tty_lock);
    int error=0;
    if(stop) {
        /* The POSIX H4 transport powers off by closing its file. Acknowledge
         * after the UART owner has fenced hardware and discarded the stream. */
        error=bt_ops.power(bt_ops.context,false);
        lck_mtx_lock(&bt_tty_lock);
        bt_tty_session_closed(&bt_tty.session,error);
        wakeup(&bt_tty.power_busy);
        wakeup(&bt_tty.session.boot);
        lck_mtx_unlock(&bt_tty_lock);
        BT_LOG("[bluetooth tty] close power=0 error=%d",error);
    }
    bt_kick();
    return error;
}
static int bt_tty_read(dev_t dev __unused,struct uio *uio,int ioflag)
{
    if(!uio_resid(uio)) return 0;
    uint8_t chunk[512];
    lck_mtx_lock(&bt_tty_lock);
    const uint64_t generation=bt_tty.session.generation;
    /* A sleep or a flush can empty the FIFO after select reported data. The stock receive loop ends on anything but data, so a
     * read of a file without O_NONBLOCK waits, as on any other serial device. */
    int error;
    while((error=bt_tty_session_read_status(&bt_tty.session,generation,bt_tty.rx_len!=0))==EAGAIN && !(ioflag&IO_NDELAY)) {
        error=msleep(&bt_tty.rx_len,&bt_tty_lock,PZERO|PCATCH,"btread",NULL);
        if(error)break;
    }
    if(error){lck_mtx_unlock(&bt_tty_lock);return error;}
    bool taken=false;
    while(bt_tty.rx_len && uio_resid(uio)>0 && !bt_tty_session_status(&bt_tty.session,generation)) {
        uint32_t n=(uint32_t)MIN((user_ssize_t)MIN(bt_tty.rx_len,sizeof(chunk)),uio_resid(uio));
        bt_tty_fifo_get(bt_tty.rx,&bt_tty.rx_head,&bt_tty.rx_len,chunk,n);
        taken=true;
        lck_mtx_unlock(&bt_tty_lock);
        error=uiomove((const char *)chunk,(int)n,uio);
        lck_mtx_lock(&bt_tty_lock);
        if(error) break;
    }
    lck_mtx_unlock(&bt_tty_lock);
    /* Room in the FIFO: the owner offers what it held back. */
    if(taken) bt_kick();
    return error;
}
/* A write held across a system sleep waits for the controller's return on the writer channel (every accepted power result,
 * a close and an owner drain wake it); 30 s from the WAKE, then the file retires with EIO (the daemon's restart path stays the
 * fallback). A signal reports as today; IO_NDELAY keeps EAGAIN while held. */
static int bt_tty_hold_wait(int ioflag,uint64_t generation)
{
    BtTtySession *s=&bt_tty.session;
    bool counted=false;
    for(;;) {
        int error=bt_tty_session_status(s,generation);
        if(error!=EAGAIN) return error;
        if(!(ioflag&IO_NDELAY) && !counted){counted=true;++bt_tty.hold_writes;++bt_tty.hold_writes_total;}
        struct timespec *wait=NULL,timeout;
        if(bt_tty.hold_deadline_ms) {
            const uint64_t now=qbt_bt_uptime_ms();
            if(now>=bt_tty.hold_deadline_ms) {
                (void)bt_tty_session_hold_expire(s,EIO);
                ++bt_tty.hold_expires;
                BT_LOG("[bluetooth tty] wake: %u writes held %llu ms, expired; the file retires",
                       bt_tty.hold_writes,qbt_bt_uptime_ms()-bt_tty.hold_since_ms);
                bt_tty.hold_writes=0;
                bt_tty_wake_readers();bt_tty_wake_writers();
                return EIO;
            }
            const uint64_t left=bt_tty.hold_deadline_ms-now;
            timeout.tv_sec=(time_t)(left/1000);
            timeout.tv_nsec=(long)((left%1000)*1000000);
            wait=&timeout;
        }
        error=msleep(&bt_tty.tx_len,&bt_tty_lock,PZERO|PCATCH,"btwake",wait);
        if(error && error!=EWOULDBLOCK) return error;
    }
}
static int bt_tty_write(dev_t dev __unused,struct uio *uio,int ioflag)
{
    if(!uio_resid(uio)) return 0;
    uint8_t chunk[512];
    int error=0;
    lck_mtx_lock(&bt_tty_lock);
    const uint64_t generation=bt_tty.session.generation;
    for(;;) {
        error=bt_tty_session_status(&bt_tty.session,generation);
        if(error==EAGAIN && bt_tty.session.held)error=bt_tty_hold_wait(ioflag,generation);
        /* More than one writer can have waited for the same wake. */
        if(error || !bt_tty.writer)break;
        if(ioflag&IO_NDELAY){error=EAGAIN;break;}
        error=msleep(&bt_tty.tx_len,&bt_tty_lock,PZERO|PCATCH,"btwriter",NULL);
        if(error)break;
    }
    if(error){lck_mtx_unlock(&bt_tty_lock);return error;}
    bt_tty.writer=true;
    bool queued=false;
    while(uio_resid(uio)>0 && !error) {
        while(!(error=bt_tty_session_status(&bt_tty.session,generation)) && bt_tty.tx_len==BT_TTY_FIFO) {
            if(ioflag&IO_NDELAY){error=EAGAIN;break;}
            /* A full ACL can exceed the ring. Wake the owner before waiting
             * for space, without holding its tty lock across the callback. */
            if(queued) {
                lck_mtx_unlock(&bt_tty_lock);
                bt_kick();
                lck_mtx_lock(&bt_tty_lock);
                queued=false;
                continue;
            }
            error=msleep(&bt_tty.tx_len,&bt_tty_lock,PZERO|PCATCH,"btwrite",NULL);
            if(error) break;
        }
        if(error==EAGAIN && bt_tty.session.held)error=bt_tty_hold_wait(ioflag,generation);   /* held for a sleep */
        if(error) break;
        const uint32_t n=(uint32_t)MIN((user_ssize_t)MIN(BT_TTY_FIFO-bt_tty.tx_len,sizeof(chunk)),uio_resid(uio));
        lck_mtx_unlock(&bt_tty_lock);
        error=uiomove((char *)chunk,(int)n,uio);
        lck_mtx_lock(&bt_tty_lock);
        if(!error)error=bt_tty_session_status(&bt_tty.session,generation);
        if(error==EAGAIN && bt_tty.session.held)error=bt_tty_hold_wait(ioflag,generation);   /* the sleep won the race */
        if(!error) {
            bt_tty_fifo_put(bt_tty.tx,bt_tty.tx_head,&bt_tty.tx_len,chunk,n);
            queued=true;
        }
    }
    bt_tty.writer=false;
    bt_tty_wake_writers();
    lck_mtx_unlock(&bt_tty_lock);
    if(queued)bt_kick();
    return error;
}
static int bt_tty_select(dev_t dev __unused,int which,void *wql,struct proc *p)
{
    int ready=0;
    lck_mtx_lock(&bt_tty_lock);
    if(which==FREAD) {
        if(bt_tty_session_read_ready(&bt_tty.session,bt_tty.rx_len!=0)) ready=1;
        else {bt_tty.rsel_used=true;selrecord(p,&bt_tty.rsel,wql);}
    } else if(which==FWRITE) {
        const int status=bt_tty_session_status(&bt_tty.session,bt_tty.session.generation);
        /* Held for a sleep: not ready yet (the write would block, not fail). */
        if(status==EAGAIN){bt_tty.wsel_used=true;selrecord(p,&bt_tty.wsel,wql);}
        else if((!bt_tty.writer && bt_tty.tx_len<BT_TTY_FIFO) || status) ready=1;
        else {bt_tty.wsel_used=true;selrecord(p,&bt_tty.wsel,wql);}
    }
    lck_mtx_unlock(&bt_tty_lock);
    return ready;
}
static int bt_tty_ioctl(dev_t dev __unused,u_long cmd,caddr_t data,int fflag __unused,struct proc *p __unused)
{
    int error=0;
    lck_mtx_lock(&bt_tty_lock);
    switch((uint32_t)cmd) {
    case BT_TIOCGETA:
        memcpy(data,&bt_tty.termios,sizeof(bt_tty.termios));break;
    case BT_TIOCSETA: case BT_TIOCSETAW: case BT_TIOCSETAF:
        /* Recorded for the next TIOCGETA. The line is fixed at 8N1 with RTS/CTS at the speed of the bring-up. */
        memcpy(&bt_tty.termios,data,sizeof(bt_tty.termios));
        if((uint32_t)cmd==BT_TIOCSETAF)bt_tty.rx_head=bt_tty.rx_len=0;
        break;
    case BT_IOSSIOSPEED: {
        uint64_t speed;memcpy(&speed,data,sizeof(speed));
        bt_tty.termios.ispeed=bt_tty.termios.ospeed=speed;
        bt_tty_count(3);
        BT_LOG("[bluetooth tty] speed request %llu, line %u",speed,bt_tty.speed);
        break;
    }
    case BT_TIOCFLUSH: {
        int what;memcpy(&what,data,sizeof(what));
        if(!what || (what&FREAD)) bt_tty.rx_head=bt_tty.rx_len=0;
        break;
    }
    case BT_TIOCOUTQ: {int n=(int)bt_tty.tx_len;memcpy(data,&n,sizeof(n));break;}
    case BT_FIONREAD: {int n=(int)bt_tty.rx_len;memcpy(data,&n,sizeof(n));break;}
    case BT_TIOCMGET: {int lines=0x002|0x004|0x020|0x040|0x100;memcpy(data,&lines,sizeof(lines));break;}  /* DTR RTS CTS CAR DSR */
    case BT_TIOCDRAIN: {
        struct timespec timeout={1,0};
        const uint64_t generation=bt_tty.session.generation;
        while((bt_tty.tx_len || bt_tty.tx_busy) && !error) {
            error=bt_tty_session_status(&bt_tty.session,generation);
            if(error && !bt_tty.session.held)break;   /* parked for a sleep: what is queued goes out after the wake */
            error=msleep(&bt_tty.tx_len,&bt_tty_lock,PZERO|PCATCH,"btdrain",&timeout);
        }
        if(error==EWOULDBLOCK) error=0;   /* the rest goes out later; the stock transport gives up on an error here */
        break;
    }
    case BT_TIOCEXCL: case BT_TIOCNXCL: case BT_TIOCMSET: case BT_TIOCMBIS: case BT_TIOCMBIC: case BT_TIOCSDTR: case BT_TIOCCDTR:
    case BT_FIONBIO: case BT_FIOASYNC:
        break;
    default:
        error=ENOTTY;
    }
    lck_mtx_unlock(&bt_tty_lock);
    return error;
}
static const struct cdevsw bt_tty_cdevsw={
    .d_open=bt_tty_open,.d_close=bt_tty_close,.d_read=bt_tty_read,.d_write=bt_tty_write,.d_ioctl=bt_tty_ioctl,
    .d_stop=eno_stop,.d_reset=eno_reset,.d_ttys=NULL,.d_select=bt_tty_select,.d_mmap=eno_mmap,.d_strategy=eno_strat,
    .d_reserved_1=eno_getc,.d_reserved_2=eno_putc,.d_type=0,
};
/* devfs takes nodes once it is ready; the board's worker can start before that. */
static bool bt_tty_make_node(void)
{
    lck_mtx_lock(&bt_tty_lock);
    if(bt_tty.major<0) {
        bt_tty.major=cdevsw_add(-1,&bt_tty_cdevsw);
        if(bt_tty.major>=0)(void)cdevsw_setkqueueok(bt_tty.major,&bt_tty_cdevsw,0);
    }
    if(bt_tty.major>=0 && !bt_tty.node)
        bt_tty.node=devfs_make_node(makedev(bt_tty.major,0),DEVFS_CHAR,UID_ROOT,GID_WHEEL,0600,BT_TTY_NAME);
    bool made=bt_tty.node!=NULL;
    lck_mtx_unlock(&bt_tty_lock);
    return made;
}
static void bt_tty_node_thread(void *context __unused,wait_result_t result __unused)
{
    unsigned tries=0;
    while(!bt_tty_make_node() && ++tries<600) {
        struct timespec pause={0,100*1000*1000};
        (void)msleep(&bt_tty.node_thread,NULL,PZERO,"btnode",&pause);
    }
    BT_LOG("[bluetooth tty] /dev/" BT_TTY_NAME " %s after %u waits",bt_tty.node?"made":"not made",tries);
    thread_terminate(current_thread());
}

static int bt_tty_boot_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    int error=0,value;
    lck_mtx_lock(&bt_tty_lock);
    struct timespec timeout={30,0};
    while(bt_tty.session.boot<0 && !error)
        error=msleep(&bt_tty.session.boot,&bt_tty_lock,PZERO|PCATCH,"btboot",&timeout);
    value=bt_tty.session.boot;
    lck_mtx_unlock(&bt_tty_lock);
    return error?error:SYSCTL_OUT(req,&value,sizeof(value));
}

/* Reads report the current boot result. An integer write requests startup. */
static int bt_tty_power_on_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    lck_mtx_lock(&bt_tty_lock);
    const int boot=bt_tty.session.boot;
    lck_mtx_unlock(&bt_tty_lock);
    int error=SYSCTL_OUT(req,&boot,sizeof(boot));
    if(error || !req->newptr)return error;
    int requested;
    error=SYSCTL_IN(req,&requested,sizeof(requested));
    if(error)return error;
    bt_tty_count(0);
    if(qbt_bt_trace_enabled)BT_LOG("[bluetooth tty] BlueTool power request begin");
    error=bt_tty_power_on();
    if(qbt_bt_trace_enabled)BT_LOG("[bluetooth tty] BlueTool power request end error=%d",error);
    return error;
}
static int bt_uptime_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    if(req->newptr)return EPERM;
    uint64_t uptime=qbt_bt_uptime_ms();
    return SYSCTL_OUT(req,&uptime,sizeof(uptime));
}

static int bt_baseline_released;

void qbt_transport_wait_for_baseline(void)
{
    lck_mtx_lock(&bt_tty_lock);
    while (!bt_baseline_released)
        (void)msleep(&bt_baseline_released, &bt_tty_lock, PZERO, "btbaseline", NULL);
    lck_mtx_unlock(&bt_tty_lock);
}

static int bt_baseline_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
    lck_mtx_lock(&bt_tty_lock);
    const int released = bt_baseline_released;
    lck_mtx_unlock(&bt_tty_lock);
    int error = SYSCTL_OUT(req, &released, sizeof released);
    if (error || !req->newptr) return error;
    int requested = 0;
    error = SYSCTL_IN(req, &requested, sizeof requested);
    if (error) return error;
    if (requested != 1) return EINVAL;
    lck_mtx_lock(&bt_tty_lock);
    bt_baseline_released = 1;
    wakeup(&bt_baseline_released);
    lck_mtx_unlock(&bt_tty_lock);
    return 0;
}

/* piano-bt-scotypes at run time (HciH4.h H4ScoTypesPatcher): reads the current value; root writes 0 (the host's own packet types)
 * or a mask 1..0xffff for the next legacy Setup/Accept Synchronous Connection. */
static int bt_scotypes_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    int value = (int)qbt_bt_scotypes;
    int error = SYSCTL_OUT(req, &value, sizeof value);
    if (error || !req->newptr) return error;
    if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
    int requested = 0;
    error = SYSCTL_IN(req, &requested, sizeof requested);
    if (error) return error;
    if (requested < 0 || requested > 0xffff) return EINVAL;
    qbt_bt_scotypes = (uint32_t)requested;
    BT_LOG("PianoBluetooth: bt-scotypes1: machdep.piano_bt_scotypes=%#x", requested);
    return 0;
}

/* piano-bt-wbs at run time (HciH4.h H4Wbs): reads the current value; root writes 0 (the detection off) or 1 (mSBC links and
 * H2-framed SCO rx counted for the piano-bt-h4-wbs property) for the next packets. No byte of either direction changes. */
static int bt_wbs_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    int value = (int)qbt_bt_wbs;
    int error = SYSCTL_OUT(req, &value, sizeof value);
    if (error || !req->newptr) return error;
    if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
    int requested = 0;
    error = SYSCTL_IN(req, &requested, sizeof requested);
    if (error) return error;
    if (requested != 0 && requested != 1) return EINVAL;
    qbt_bt_wbs = (uint32_t)requested;
    BT_LOG("PianoBluetooth: bt-wbs1: machdep.piano_bt_wbs=%d", requested);
    return 0;
}

/* piano-bt-nvm-bid at run time: reads the current value; root writes 0 (the generic .bin) or a board id 1..0xfffe. Used by the next
 * climb of the ladder (a wake from sleep, or bluetoothd closing and reopening the serial device); the running controller keeps its NVM. */
static int bt_nvm_bid_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    int value = (int)qbt_bt_nvm_bid;
    int error = SYSCTL_OUT(req, &value, sizeof value);
    if (error || !req->newptr) return error;
    if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
    int requested = 0;
    error = SYSCTL_IN(req, &requested, sizeof requested);
    if (error) return error;
    if (requested < 0 || requested >= 0xffff) return EINVAL;
    qbt_bt_nvm_bid = (uint32_t)requested;
    BT_LOG("PianoBluetooth: bt-nvm1: machdep.piano_bt_nvm_bid=%#x (applies at the next climb)", requested);
    return 0;
}

/* piano-bt-poll-backoff at run time (PianoPollBackoff.h): reads the current value; root writes 0 (the fixed 1 ms poll) or the longest
 * idle interval in ms (1..1000). Read by the worker at its next turn. */
static int bt_poll_backoff_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    int value = (int)qbt_bt_poll_backoff;
    int error = SYSCTL_OUT(req, &value, sizeof value);
    if (error || !req->newptr) return error;
    if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
    int requested = 0;
    error = SYSCTL_IN(req, &requested, sizeof requested);
    if (error) return error;
    if (requested < 0 || requested > 1000) return EINVAL;
    qbt_bt_poll_backoff = (uint32_t)requested;
    BT_LOG("PianoBluetooth: bt-poll1: machdep.piano_bt_poll_backoff=%d ms (0 = fixed 1 ms)", requested);
    return 0;
}

/* The poll counters the worker published (qbt_transport_set_poll_state), read-only. */
static char bt_poll_line[208];
void qbt_transport_set_poll_state(const char *line)
{
    lck_mtx_lock(&bt_tty_lock);
    strlcpy(bt_poll_line, line ? line : "", sizeof bt_poll_line);
    lck_mtx_unlock(&bt_tty_lock);
}
static int bt_poll_state_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    char copy[sizeof bt_poll_line];
    unsigned holds,held,expires,retired,ended;
    lck_mtx_lock(&bt_tty_lock);
    strlcpy(copy, bt_poll_line, sizeof copy);
    holds=bt_tty.hold_sleeps;held=bt_tty.hold_writes_total;expires=bt_tty.hold_expires;
    retired=bt_tty.retired_sleeps;ended=bt_tty.ended;
    lck_mtx_unlock(&bt_tty_lock);
    if (req->newptr) return EPERM;
    /* The worker's poll counters, plus this front end's sleep-hold counters. */
    char line[sizeof copy + 160];
    snprintf(line,sizeof line,"%s%sholds=%u held-writes=%u hold-expires=%u retired=%u ended=%u",
             copy,copy[0]?" ":"",holds,held,expires,retired,ended);
    return SYSCTL_OUT(req, line, strlen(line) + 1);
}

/* Where a headset's sound got lost (qbt_transport_set_audio_link), read-only. now-ms: the clock of its times. */
static char bt_audio_link_line[QBT_AUDIO_LINK_LINE];
void qbt_transport_set_audio_link(const char *line)
{
    lck_mtx_lock(&bt_tty_lock);
    strlcpy(bt_audio_link_line, line ? line : "", sizeof bt_audio_link_line);
    lck_mtx_unlock(&bt_tty_lock);
}
static int bt_audio_link_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    char line[sizeof bt_audio_link_line + 32];
    if (req->newptr) return EPERM;
    int n = snprintf(line, sizeof line, "now-ms=%llu ", (unsigned long long)qbt_bt_uptime_ms());
    lck_mtx_lock(&bt_tty_lock);
    strlcpy(line + n, bt_audio_link_line[0] ? bt_audio_link_line : "stream=0 streams=0", sizeof line - (size_t)n);
    lck_mtx_unlock(&bt_tty_lock);
    return SYSCTL_OUT(req, line, strlen(line) + 1);
}

/* How often each LE link may talk and what changed it (qbt_transport_set_links), read-only. now-ms: the clock of its times. */
static char bt_links_line[QBT_LINKS_LINE];
void qbt_transport_set_links(const char *line)
{
    lck_mtx_lock(&bt_tty_lock);
    strlcpy(bt_links_line, line ? line : "", sizeof bt_links_line);
    lck_mtx_unlock(&bt_tty_lock);
}
static int bt_links_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    char line[sizeof bt_links_line + 32];
    if (req->newptr) return EPERM;
    int n = snprintf(line, sizeof line, "now-ms=%llu ", (unsigned long long)qbt_bt_uptime_ms());
    lck_mtx_lock(&bt_tty_lock);
    strlcpy(line + n, bt_links_line[0] ? bt_links_line : "le=0 voice=0", sizeof line - (size_t)n);
    lck_mtx_unlock(&bt_tty_lock);
    return SYSCTL_OUT(req, line, strlen(line) + 1);
}

/* The last park of the controller. Root writes 1: one more, without a system sleep. 2: the power is cut instead, as after a sleep without
 * an answer. Only with a running controller and an open file, so
 * that no request waits for a later one. */
static char bt_park_line[QBT_PARK_LINE];
static unsigned bt_park_due;
void qbt_transport_set_park(const char *line)
{
    lck_mtx_lock(&bt_tty_lock);
    strlcpy(bt_park_line, line ? line : "", sizeof bt_park_line);
    lck_mtx_unlock(&bt_tty_lock);
}
unsigned qbt_transport_take_park_test(void)
{
    lck_mtx_lock(&bt_tty_lock);
    const unsigned due = bt_park_due;
    bt_park_due = 0;
    lck_mtx_unlock(&bt_tty_lock);
    return due;
}
static int bt_park_test_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    char copy[sizeof bt_park_line], asked[2] = {0};
    lck_mtx_lock(&bt_tty_lock);
    strlcpy(copy, bt_park_due ? "running" : bt_park_line[0] ? bt_park_line : "none yet", sizeof copy);
    lck_mtx_unlock(&bt_tty_lock);
    int error = SYSCTL_OUT(req, copy, strlen(copy) + 1);
    if (error || !req->newptr) return error;
    if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
    if (!req->newlen || req->newlen > sizeof asked) return EINVAL;
    error = SYSCTL_IN(req, asked, req->newlen);
    if (error) return error;
    if ((asked[0] != '1' && asked[0] != '2') || asked[1]) return EINVAL;
    lck_mtx_lock(&bt_tty_lock);
    if (bt_tty.session.boot || !bt_tty.session.attached || bt_tty.session.held) error = ENXIO;
    else if (bt_park_due) error = EBUSY;
    else bt_park_due = (unsigned)(asked[0] - '0');
    lck_mtx_unlock(&bt_tty_lock);
    if (!error) bt_kick();
    return error;
}

/* The NVM the last climb loaded (qbt_transport_set_nvm), read-only. */
static char bt_nvm_line[128];
void qbt_transport_set_nvm(const char *line)
{
    lck_mtx_lock(&bt_tty_lock);
    strlcpy(bt_nvm_line, line ? line : "", sizeof bt_nvm_line);
    lck_mtx_unlock(&bt_tty_lock);
}
static int bt_nvm_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    char copy[sizeof bt_nvm_line];
    lck_mtx_lock(&bt_tty_lock);
    strlcpy(copy, bt_nvm_line, sizeof copy);
    lck_mtx_unlock(&bt_tty_lock);
    if (req->newptr) return EPERM;
    return SYSCTL_OUT(req, copy, strlen(copy) + 1);
}

/* XNU's node macros make permanent OIDs for kernel startup. Kexts register
 * non-permanent, versioned OIDs at run time and unregister them on stop. */
SYSCTL_DECL(_machdep);
static struct sysctl_oid bt_boot_oid,bt_firmware_oid,bt_power_on_oid,bt_uptime_oid,bt_baseline_oid;
static struct sysctl_oid bt_nvm_bid_oid,bt_nvm_oid,bt_scotypes_oid,bt_wbs_oid,bt_poll_backoff_oid,bt_poll_state_oid,bt_audio_link_oid,bt_links_oid,bt_park_test_oid;
static bool bt_sysctls_registered;
static void bt_tty_register_oid(struct sysctl_oid *oid,const char *name,unsigned type,
                               sysctl_handler_t handler,const char *format,const char *description)
{
    bzero(oid,sizeof(*oid));
    oid->oid_parent=&sysctl__machdep_children;
    oid->oid_number=OID_AUTO;
    oid->oid_kind=(int)(type | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    oid->oid_name=name;
    oid->oid_handler=handler;
    oid->oid_fmt=format;
    oid->oid_descr=description;
    oid->oid_version=SYSCTL_OID_VERSION;
    if(type==CTLTYPE_STRING && handler==sysctl_handle_string) {
        oid->oid_arg1=bt_tty.firmware;
        oid->oid_arg2=sizeof(bt_tty.firmware);
    }
    sysctl_register_oid(oid);
}
void qbt_transport_unregister_sysctls(void)
{
    if(!bt_sysctls_registered)return;
    /* Unregistration waits for active handlers; do not hold bt_tty_lock. */
    sysctl_unregister_oid(&bt_park_test_oid);
    sysctl_unregister_oid(&bt_links_oid);
    sysctl_unregister_oid(&bt_audio_link_oid);
    sysctl_unregister_oid(&bt_poll_state_oid);
    sysctl_unregister_oid(&bt_poll_backoff_oid);
    sysctl_unregister_oid(&bt_wbs_oid);
    sysctl_unregister_oid(&bt_scotypes_oid);
    sysctl_unregister_oid(&bt_nvm_oid);
    sysctl_unregister_oid(&bt_nvm_bid_oid);
    sysctl_unregister_oid(&bt_power_on_oid);
    sysctl_unregister_oid(&bt_firmware_oid);
    sysctl_unregister_oid(&bt_boot_oid);
    if(qbt_bt_trace_enabled)sysctl_unregister_oid(&bt_uptime_oid);
    if(qbt_bt_wait_baseline)sysctl_unregister_oid(&bt_baseline_oid);
    bt_sysctls_registered=false;
}

int qbt_transport_init(const struct qbt_transport_ops *ops)
{
    if(!ops || !ops->wake || !ops->power)return EINVAL;
    /* Claim before taking the lock: a second start must not initialize an
     * already live mutex, even while the first start is still publishing. */
    if(__atomic_exchange_n(&bt_tty_init_claimed,1u,__ATOMIC_ACQUIRE))return EALREADY;
    bt_tty_grp=lck_grp_alloc_init("unixnu.bt.tty",LCK_GRP_ATTR_NULL);
    if(!bt_tty_grp) {
        __atomic_store_n(&bt_tty_init_claimed,0u,__ATOMIC_RELEASE);
        return ENOMEM;
    }
    lck_mtx_init(&bt_tty_lock,bt_tty_grp,LCK_ATTR_NULL);
    BT_LOG("PianoBluetooth: bt-mutexfix1: transport lock initialized before publication");
    lck_mtx_lock(&bt_tty_lock);
    bt_ops=*ops;
    bool start=!bt_tty.node_thread;bt_tty.node_thread=true;
    lck_mtx_unlock(&bt_tty_lock);
    bt_tty_register_oid(&bt_boot_oid,"piano_bt_boot",CTLTYPE_INT,bt_tty_boot_sysctl,"I","WCN7860 kernel bring-up result");
    bt_tty_register_oid(&bt_firmware_oid,"piano_bt_firmware",CTLTYPE_STRING,sysctl_handle_string,"A","WCN7860 firmware build label");
    bt_tty_register_oid(&bt_power_on_oid,"piano_bt_power_on",CTLTYPE_INT|CTLFLAG_WR,bt_tty_power_on_sysctl,"I",
                        "WCN7860 boot result (write an integer to request startup)");
    bt_tty_register_oid(&bt_nvm_bid_oid, "piano_bt_nvm_bid", CTLTYPE_INT|CTLFLAG_WR, bt_nvm_bid_sysctl, "I",
                        "Board NVM when the controller reports board id 0 (0 the generic .bin); applies at the next climb");
    bt_tty_register_oid(&bt_scotypes_oid, "piano_bt_scotypes", CTLTYPE_INT|CTLFLAG_WR, bt_scotypes_sysctl, "I",
                        "Packet types for the host's legacy Setup/Accept Synchronous Connection (0 = the host's own)");
    bt_tty_register_oid(&bt_wbs_oid, "piano_bt_wbs", CTLTYPE_INT|CTLFLAG_WR, bt_wbs_sysctl, "I",
                        "Count the wideband lane's mSBC links and H2-framed SCO rx (0 off, 1 on; no byte changes)");
    bt_tty_register_oid(&bt_nvm_oid, "piano_bt_nvm", CTLTYPE_STRING, bt_nvm_sysctl, "A",
                        "WCN7860 NVM the last climb loaded (name, bytes, FNV-1a 32, board id, override)");
    bt_tty_register_oid(&bt_poll_backoff_oid, "piano_bt_poll_backoff", CTLTYPE_INT|CTLFLAG_WR, bt_poll_backoff_sysctl, "I",
                        "Longest idle poll interval of the BT worker in ms (0 = fixed 1 ms; root writes, read at its next turn)");
    bt_tty_register_oid(&bt_poll_state_oid, "piano_bt_poll_state", CTLTYPE_STRING, bt_poll_state_sysctl, "A",
                        "BT worker poll counters: max, current interval, wake-ups/s, backoff and reset transitions, kicks, links");
    bt_tty_register_oid(&bt_audio_link_oid, "piano_bt_audio_link", CTLTYPE_STRING, bt_audio_link_sysctl, "A",
                        "A headset's stream: packets lost in the air and the longest gaps on the way there, in ms (no address)");
    bt_tty_register_oid(&bt_links_oid, "piano_bt_links", CTLTYPE_STRING, bt_links_sysctl, "A",
                        "The LE links: interval, latency and timeout in ms, the last changes, the vendor commands refused (no address)");
    bt_tty_register_oid(&bt_park_test_oid, "piano_bt_park_test", CTLTYPE_STRING|CTLFLAG_WR, bt_park_test_sysctl, "A",
                        "The controller's last sleep; root writes 1 to park and resume it without a system sleep, 2 to cut its power");
    if(qbt_bt_trace_enabled)
        bt_tty_register_oid(&bt_uptime_oid,"piano_bt_uptime_ms",CTLTYPE_QUAD,bt_uptime_sysctl,"Q","BT observation monotonic milliseconds");
    if(qbt_bt_wait_baseline)
        bt_tty_register_oid(&bt_baseline_oid, "piano_bt_reset_baseline", CTLTYPE_INT|CTLFLAG_WR, bt_baseline_sysctl, "I",
                            "Release the BT diagnostic startup gate after the host saves its baseline");
    bt_sysctls_registered=true;
    BT_LOG("PianoBluetooth: bt-path2: runtime sysctls registered");
    if(start && !bt_tty_make_node()) {
        thread_t thread=THREAD_NULL;
        if(kernel_thread_start(bt_tty_node_thread,NULL,&thread)==KERN_SUCCESS)thread_deallocate(thread);
    }
    return 0;
}

/* Called by the UART owner after each power transition: 0 after a complete bring-up (with the UART speed it configured),
 * else errno. */
static bool bt_tty_power_result(bool enabled,BtTtyPower power,int boot,const char *firmware,uint32_t speed)
{
    if(enabled) (void)bt_tty_make_node();
    lck_mtx_lock(&bt_tty_lock);
    const bool wake_result=enabled && bt_tty.session.wake==kBtTtyWakePending;
    const bool held_result=enabled && bt_tty.session.held;
    const bool sleeps=!enabled && power==kBtTtySuspended && bt_tty.session.attached;
    bool accepted;
    if(enabled) accepted=bt_tty_session_result(&bt_tty.session,boot);
    else if(power==kBtTtyRunning) accepted=bt_tty_session_fault(&bt_tty.session,boot);
    else accepted=bt_tty_session_off(&bt_tty.session,boot,power);
    if(!accepted) {
        lck_mtx_unlock(&bt_tty_lock);
        return false;
    }
    if(sleeps) {
        ++bt_tty.retired_sleeps;
        BT_LOG("[bluetooth tty] sleep: the controller loses its power; file retired");
    }
    if(firmware) strlcpy(bt_tty.firmware,firmware,sizeof(bt_tty.firmware));
    if(!boot){bt_tty.speed=speed;if(!bt_tty.session.open)bt_tty_termios_default();}
    if(boot)bt_tty.tx_busy=false;
    if(boot)bt_tty.rx_head=bt_tty.rx_len=bt_tty.tx_head=bt_tty.tx_len=0;
    bt_tty_ack_start(boot);
    BT_LOG("[bluetooth tty] power=%u error=%d firmware=%s speed=%u",enabled,boot,firmware?firmware:"",speed);
    if(held_result && !boot) {
        BT_LOG("[bluetooth tty] wake: %u writes held %llu ms, released",
               bt_tty.hold_writes,qbt_bt_uptime_ms()-bt_tty.hold_since_ms);
        bt_tty.hold_writes=0;
    } else if(held_result || wake_result) {
        bt_tty.hold_writes=0;
        BT_LOG("[bluetooth tty] wake result=%d; retired reader must reopen",boot);
    }
    wakeup(&bt_tty.session.boot);
    if(held_result || wake_result)bt_tty_expect_leave();
    /* Blocked clients observe the new state on their next pass. */
    bt_tty_wake_readers();bt_tty_wake_writers();
    lck_mtx_unlock(&bt_tty_lock);
    bt_kick();
    return true;
}
bool qbt_transport_park(void)
{
    lck_mtx_lock(&bt_tty_lock);
    const bool parked=bt_tty_session_park(&bt_tty.session);
    if(parked) {
        bt_tty.hold_since_ms=qbt_bt_uptime_ms();
        bt_tty.hold_deadline_ms=0;
        ++bt_tty.hold_sleeps;
        BT_LOG("[bluetooth tty] sleep: file kept (generation %llu), writes held",(unsigned long long)bt_tty.session.generation);
    }
    lck_mtx_unlock(&bt_tty_lock);
    return parked;
}
bool qbt_transport_boot_result(int error,const char *firmware,uint32_t speed)
{
    return bt_tty_power_result(true,kBtTtyRunning,error,firmware,speed);
}
bool qbt_transport_fault(int error,uint32_t speed)
{
    return bt_tty_power_result(false,kBtTtyRunning,error,NULL,speed);
}
void qbt_transport_fault_finished(void)
{
    lck_mtx_lock(&bt_tty_lock);
    if(bt_tty_session_fault_finished(&bt_tty.session)) {
        bt_tty_expect_leave();
        bt_tty_wake_readers();
    }
    lck_mtx_unlock(&bt_tty_lock);
}
void qbt_transport_suspend(bool sleeping,uint32_t speed)
{
    bt_tty_power_result(false,sleeping?kBtTtySuspended:kBtTtyShuttingDown,ENETDOWN,NULL,speed);
}
