// SPDX-License-Identifier: GPL-2.0-or-later
#include "LogCursor.h"
#include "UsbIdle.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <string>

using namespace pianousb;

// The XNU timer and wait queue use a virtual clock. The policy under test is compiled from the kernel patch and the driver.
using thread_call_param_t = void *;
using event_t = uintptr_t;
using wait_result_t = int;
struct thread_call {
  void (*signal)(thread_call_param_t, thread_call_param_t);
};
constexpr int THREAD_CALL_PRIORITY_KERNEL = 1, THREAD_CALL_OPTIONS_SIGNAL = 2;
constexpr int THREAD_CALL_DELAY_SYS_CRITICAL = 1, THREAD_CALL_DELAY_LEEWAY = 2;
constexpr int THREAD_UNINT = 0, THREAD_AWAKENED = 1, THREAD_TIMED_OUT = 2;
constexpr int TIMEOUT_URGENCY_SYS_NORMAL = 1, TIMEOUT_URGENCY_LEEWAY = 2;
constexpr uint32_t NSEC_PER_MSEC = 1000000;
constexpr auto THREAD_CONTINUE_NULL = nullptr;
constexpr bool FALSE = false;

static uint64_t nowUs, timerAt, waitAt;
static unsigned timers, signals;
static thread_call *timer;
static bool waiting, awakened, inDebugger, inPanic;
static void (*beforeAssert)(), (*afterAssert)(), (*onWake)();

static void advanceTo(uint64_t time)
{
  assert(time >= nowUs);
  while (timerAt && timerAt <= time) {
    nowUs = timerAt;
    timerAt = 0;
    timer->signal(nullptr, nullptr);
  }
  nowUs = time;
}

static void thread_call_setup_with_options(thread_call *call, decltype(thread_call::signal) signal, void *,
                                           int priority, int options)
{
  assert(priority == THREAD_CALL_PRIORITY_KERNEL && options == THREAD_CALL_OPTIONS_SIGNAL);
  call->signal = signal;
}
static void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline)
{
  assert(scale == NSEC_PER_MSEC);
  *deadline = nowUs + interval * 1000;
}
static void thread_call_enter_delayed_with_leeway(thread_call *call, void *, uint64_t deadline, uint64_t leeway, int flags)
{
  assert(leeway == 0 && flags == (THREAD_CALL_DELAY_SYS_CRITICAL | THREAD_CALL_DELAY_LEEWAY));
  assert(!timerAt && deadline > nowUs);
  timer = call;
  timerAt = deadline;
  ++timers;
}
static bool debug_mode_active() { return inDebugger; }
static bool panic_active() { return inPanic; }
static void thread_wakeup_prim(event_t, bool, wait_result_t)
{
  awakened = waiting;
  if (onWake) onWake();
}
static void thread_wakeup(event_t event)
{
  ++signals;
  thread_wakeup_prim(event, FALSE, THREAD_AWAKENED);
}
static void assert_wait(event_t, int) { waiting = true; }
static void assert_wait_timeout_with_leeway(event_t event, int interruptible, int, uint32_t ms, uint32_t, uint32_t scale)
{
  if (beforeAssert) beforeAssert();
  assert_wait(event, interruptible);
  clock_interval_to_deadline(ms, scale, &waitAt);
  if (afterAssert) afterAssert();
}
static auto current_thread() { return nullptr; }
static void clear_wait(decltype(nullptr), wait_result_t) { waiting = awakened = false; }
static wait_result_t thread_block(decltype(nullptr))
{
  while (!awakened && nowUs < waitAt) advanceTo(timerAt ? std::min(timerAt, waitAt) : waitAt);
  const bool woke = awakened;
  waiting = awakened = false;
  return woke ? THREAD_AWAKENED : THREAD_TIMED_OUT;
}

#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define OS_ORDER_relaxed __ATOMIC_RELAXED
#define OS_ORDER_release __ATOMIC_RELEASE
#define OS_ORDER_acquire __ATOMIC_ACQUIRE
#define OS_ORDER_acq_rel __ATOMIC_ACQ_REL
#define OS_ORDER_seq_cst __ATOMIC_SEQ_CST
#define os_atomic_load(p, order) __atomic_load_n(p, OS_ORDER_##order)
#define os_atomic_store(p, value, order) __atomic_store_n(p, value, OS_ORDER_##order)
#define os_atomic_xchg(p, value, order) __atomic_exchange_n(p, value, OS_ORDER_##order)
#define os_atomic_inc(p, order) __atomic_add_fetch(p, 1, OS_ORDER_##order)
#define os_atomic_thread_fence(order) __atomic_thread_fence(OS_ORDER_##order)
#define STARTUP(phase, rank, fn)

#include "producer.inc"
#include "waiter.inc"

static struct FakeLog {
  static constexpr uint32_t cap = 4096;
  bool ok = true, msgbuf = false;
  LogCursor cur;
  uint64_t lostShown = 0;
  char ring[cap] = {};
  uint32_t pos = 0;
  char at(uint32_t index) const { return ring[index]; }
} gLog;
static uint16_t gLines[] = {1};
static bool gLive = true;
static int gRewindRequest;
static std::string sent;
static struct {
  uint32_t space() const { return 32768; }
} gTx[1];
static void *gLock;
static void IOLockLock(void *) {}
static void IOLockUnlock(void *) {}
static void cnotice(const char *, ...) { assert(false); }
static void consoleWrite(const char *buf, size_t bytes, bool) { sent.append(buf, bytes); }
static void logSync() { gLog.cur.sync(gLog.pos, nowUs); }

#include "pump.inc"

static void reset(bool msgbuf = false)
{
  piano_usb_log_source = PIANO_USB_LOG_OFF;
  piano_usb_log_pending = piano_usb_wake_generation = 0;
  piano_usb_log_next_signal = 0;
  piano_usb_log_startup();
  nowUs = 10000;
  timerAt = waitAt = timers = signals = 0;
  waiting = awakened = inDebugger = inPanic = false;
  beforeAssert = afterAssert = onWake = nullptr;
  gLog = FakeLog{};
  gLog.msgbuf = msgbuf;
  gLog.cur.init(gLog.cap, 0, 0, nowUs);
  gLive = true;
  sent.clear();
}
static void publish(char byte)
{
  gLog.ring[gLog.pos] = byte;
  gLog.pos = (gLog.pos + 1) % gLog.cap;
  if (gLog.msgbuf) piano_usb_msgbuf_written();
  else piano_usb_log_written(PIANO_USB_LOG_PSTORE);
}
static void waitForLog(uint32_t seen)
{
  assert(waitFor(&piano_usb_wake_generation, seen, usbPeriodMs(UsbTier::open, true)));
}
static void drainAfterSettle()
{
  const uint32_t seen = generation(&piano_usb_wake_generation);
  const LogPumpResult first = logPump();
  assert(first.needsSettleWait());
  assert(!waitFor(&piano_usb_wake_generation, seen, LogCursor::kSettleUs / 1000));
  assert(logPump().moved);
}
static void fireTimer() { advanceTo(timerAt); }

static void idlePublication(bool msgbuf)
{
  reset(msgbuf);
  assert(!logPump().moved && !timerAt);
  advanceTo(nowUs + 20000);
  const uint64_t loggedAt = nowUs;
  const uint32_t seen = generation(&piano_usb_wake_generation);
  publish('a');
  waitForLog(seen);
  drainAfterSettle();
  assert(sent == "a" && nowUs - loggedAt <= 16000);
}

static void sleepRace(int stage)
{
  reset();
  const uint32_t seen = generation(&piano_usb_wake_generation);
  assert(!logPump().moved);
  publish('b');   // just after the pump's empty scan, before it blocks
  if (stage == 0) fireTimer();             // before the waiter's first generation check
  if (stage == 1) beforeAssert = fireTimer; // between the first check and queueing the wait
  if (stage == 2) afterAssert = fireTimer;  // queued, before the second check
  waitForLog(seen);                         // stage 3 delivers after both checks in thread_block
  beforeAssert = afterAssert = nullptr;
  drainAfterSettle();
  assert(sent == "b" && signals == 1);
}

static void storm()
{
  reset();
  assert(!logPump().moved);
  const uint32_t initial = generation(&piano_usb_wake_generation);
  publish('x');
  waitForLog(initial);
  const uint64_t start = nowUs;
  drainAfterSettle();
  for (unsigned batch = 0; batch < 64; ++batch) {
    const uint32_t seen = generation(&piano_usb_wake_generation);
    const uint64_t firstWrite = nowUs;
    publish('x');
    const uint64_t firstDeadline = timerAt;
    for (unsigned byte = 1; byte < 256; ++byte) {
      advanceTo(firstWrite + byte * 50);
      publish('x');
    }
    assert(timers == batch + 2 && timerAt == firstDeadline);
    waitForLog(seen);
    drainAfterSettle();
  }
  assert(signals == 65 && nowUs - start >= (signals - 1) * 16000);
  assert(sent.size() == 1 + 64 * 256 && sent.find_first_not_of('x') == std::string::npos);
}

static void streamingTailWait()
{
  reset();
  assert(!logPump().moved);
  const uint32_t seen = generation(&piano_usb_wake_generation);
  publish('a');
  waitForLog(seen);
  assert(logPump().needsSettleWait());
  publish('b');
  assert(!waitFor(&piano_usb_wake_generation, generation(&piano_usb_wake_generation), LogCursor::kSettleUs / 1000));
  const auto streaming = logPump();
  assert(streaming.moved && streaming.settling && !streaming.needsSettleWait());
  const uint32_t next = generation(&piano_usb_wake_generation);
  assert(!waitFor(&piano_usb_wake_generation, next, usbPeriodMs(UsbTier::busy, true)));
  assert(logPump().moved && sent == "ab");
}

static void publicationDuringSignal()
{
  reset();
  assert(!logPump().moved);
  const uint32_t seen = generation(&piano_usb_wake_generation);
  publish('a');
  onWake = [] { publish('b'); };
  waitForLog(seen);
  onWake = nullptr;
  assert(timers == 2 && timerAt > nowUs);
  drainAfterSettle();
  fireTimer();
  assert(sent == "ab" && signals == 2);
}

static void sourceSelection()
{
  reset(true);
  piano_usb_msgbuf_written();
  assert(!timerAt);
  assert(!logPump().moved);
  piano_usb_log_written(PIANO_USB_LOG_PSTORE);
  inDebugger = true;
  piano_usb_msgbuf_written();
  inDebugger = false;
  inPanic = true;
  piano_usb_msgbuf_written();
  inPanic = false;
  assert(!timerAt);
  publish('a');
  gLive = false;
  assert(!logPump().moved);
  fireTimer();
  assert(!signals);
}

static void usbKickBeatsLogTimer()
{
  reset();
  assert(!logPump().moved);
  const uint32_t seen = generation(&piano_usb_wake_generation);
  publish('a');
  afterAssert = [] { kick(&piano_usb_wake_generation); };
  waitForLog(seen);
  assert(nowUs < timerAt && !signals);
}

int main()
{
  idlePublication(false);
  idlePublication(true);
  for (int stage = 0; stage < 4; ++stage) sleepRace(stage);
  storm();
  streamingTailWait();
  publicationDuringSignal();
  sourceSelection();
  usbKickBeatsLogTimer();
  std::puts("log_wake_host: 11 scenarios passed");
}
