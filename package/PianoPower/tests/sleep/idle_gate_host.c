// SPDX-License-Identifier: GPL-2.0-or-later
// Compile the applied PM functions with a deterministic topology and clock.
// The only firmware call and timer write are local stubs.
#include <assert.h>
#include <errno.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#include "piano_cpuidle_gate_policy.h"
#include "piano_cpuidle_prime_policy.h"
#include "piano_cpuidle_wake_policy.h"
#include "piano_pm_policy.h"
#include "piano_s2idle_policy.h"
#include "piano_guard_policy.h"
#include "piano_guard_dump.h"
#include "piano_prime_idle.h"

#define MAX_CPUS 8
#define PROCESSOR_IDLE 4
#define InitState 1
#define StartedState 2
#define SIGPdisabled 4
#define PROCESSOR_NULL NULL
#define CLUSTER_TYPE_P 1
#define os_atomic_load(p, order) (*(p))
#define os_atomic_store(p, v, order) (*(p) = (v))
#define os_atomic_or_orig(p, v, order) __atomic_fetch_or(p, v, __ATOMIC_ACQ_REL)
#define os_atomic_andnot(p, v, order) (*(p) &= ~(v))
#define simple_lock(p, g) do { assert(!locked); locked = true; } while (0)
#define simple_unlock(p) do { assert(locked); locked = false; } while (0)
#define __improbable(x) (x)
#define __builtin_arm_rsr64(x) 19200000
#define __builtin_arm_dmb(x) ((void)0)
#define NSEC_PER_USEC 1000
#define NSEC_PER_MSEC 1000000
#define nanoseconds_to_absolutetime(ns, p) (*(p) = (ns) / 1000)
#define clock_interval_to_deadline(ms, scale, p) (*(p) = tick + (ms))
#define thread_call_enter_delayed(call, d) (due = (d))
#define thread_call_allocate_with_options(fn, a, b, c) (allocations++, fail_alloc ? NULL : (fn))
#define ml_static_vtop(addr) 0
#define PE_parse_boot_argn(name, p, len) ((void)0)
#define PIANO_CONDUIT_SMC 2
#define PSCI_SET_SUSPEND_MODE 1
#define ml_psci_conduit PIANO_CONDUIT_SMC
#define piano_pm_probe() ((void)0)
#define piano_llcc_live_init() ((void)0)
#define piano_llcc_island_ok() true
#define PIANO_IDLE_LEVELS PIANO_PM_LEVELS
typedef void *thread_call_param_t;
typedef void (*thread_call_t)(void *, void *);
typedef struct { int cpu_id, cluster_id; uint32_t phys_id; } core_t;
typedef struct { unsigned num_cpus; core_t cpus[MAX_CPUS]; } ml_topology_info_t;
typedef struct {
    int cpu_number, cpu_cluster_type, cpu_cluster_id;
    uint32_t cpu_phys_id, cpu_flags, cpu_signal;
    uint64_t rtcPop, cpu_idle_pop;
} cpu_data_t;
typedef struct host_processor { int state; } *processor_t;
static struct host_processor processors[MAX_CPUS];
static cpu_data_t data[MAX_CPUS];
static ml_topology_info_t topology;
#define ml_get_topology_info() (&topology)
#define cpu_datap(id) (&data[id])
#define cpu_to_processor(id) (&processors[id])
static uint64_t tick, due, arm, mono, piano_quick_ticks, piano_resume_pa;
static uint32_t piano_all_mask, piano_idle_mask, piano_latency_us = UINT32_MAX;
static uint64_t piano_idle_until[MAX_CPUS];
static int64_t piano_psci_suspend_features = 3, piano_psci_set_mode;
static int piano_cpuidle_arg, piano_cpuidle_max, piano_cpuidle_cur, piano_idle_wanted;
static int piano_osi_result, mode_calls, allocations, result, entered;
static bool piano_osi, piano_osi_wanted, piano_idle_ready, piano_cpuidle_by_sysctl;
static bool piano_cpuidle_on, piano_cpuidle_pd, piano_llcc_island, piano_llcc_live, piano_llcc_override;
static bool locked, fail_alloc, no_reply, relapse;
static unsigned piano_cpuidle_period;
static struct piano_idle_gate piano_idle_gate;
static thread_call_t piano_idle_gate_call, piano_cpuidle_call;
static jmp_buf no_return;
static uint64_t piano_idle_gate_now_ms(void) { return tick; }
static uint64_t piano_counter(void) { return mono; }
#define mach_absolute_time piano_counter
static void piano_cpuidle_tick(void *a, void *b) { (void)a; (void)b; assert(false); }
static bool piano_llcc_island_cb(void *ctx) { (void)ctx; return false; }
static int piano_iw_gate_now(cpu_data_t *cpu) { return cpu->cpu_signal ? PIANO_IW_SIGNAL : PIANO_IW_CLEAR; }
static bool piano_iw_work_waiting(cpu_data_t *cpu) { (void)cpu; return true; }
static void ml_set_decrementer(uint32_t interval) { arm = interval; }
static int piano_pm_call(int fn, int mode, int a, int b)
{
    assert(fn == PSCI_SET_SUSPEND_MODE && mode == 1 && a == 0 && b == 0);
    assert(!locked && !piano_idle_ready && !piano_cpuidle_cur);
    ++mode_calls;
    if (no_reply) longjmp(no_return, 1);
    if (relapse) data[3].cpu_signal = SIGPdisabled;
    return result;
}
#include "structures.inc"
static void piano_iw_set_ceiling(uint32_t ms) { piano_iw_ceiling_abs = ms * 1000; }
static void piano_idle_do(cpu_data_t *cpu, struct piano_idle_cpu *pc, int level,
                          uint32_t param, uint64_t start, bool idle, bool armed)
{
    assert(idle && pc == &piano_idle[cpu->cpu_number] && mono == start);
    assert(level == 0 ? !armed : level == 1 && param == 4 && armed && arm);
    piano_idle_mask = 0;
    entered = level;
    mono += arm ? arm : 1000;
}
#include "gate.inc"

static void boot(void)
{
    allocations = mode_calls = result = 0;
    no_reply = relapse = fail_alloc = piano_osi = piano_osi_wanted = false;
    piano_idle_gate_call = NULL;
    piano_idle_ready = piano_cpuidle_by_sysctl = piano_cpuidle_on = false;
    tick = due = 0;
    topology.num_cpus = MAX_CPUS;
    for (int i = 0; i < MAX_CPUS; ++i) {
        uint32_t affinity = i < 6 ? i << 8 : 0x10000 + ((i - 6) << 8);
        topology.cpus[i] = (core_t){i, i >= 6, affinity};
        data[i] = (cpu_data_t){i, CLUSTER_TYPE_P, i >= 6, affinity, InitState | StartedState, 0, UINT64_MAX, 0};
        processors[i].state = PROCESSOR_IDLE;
    }
    piano_cpuidle_init();
    assert(piano_cpuidle_on && !piano_cpuidle_pd && !piano_cpuidle_arg && piano_cpuidle_max == 1);
    assert(piano_osi_wanted && !piano_idle_gate_call && !piano_cpuidle_cur);
    piano_pm_domains_setup(3); // system sleep shares the request
    assert(!mode_calls);
}

static void step(void)
{
    assert(due == tick + 1000);
    tick = due;
    due = 0;
    piano_idle_gate_call(NULL, NULL);
    assert(!locked);
}

static void idle(int i, int want)
{
    arm = 0;
    entered = -1;
    piano_cpuidle_enter(&data[i]);
    assert(entered == want && !!arm == !!want);
}

static void timers(void)
{
    // With only timer interrupts in this trace, a stopped stream is quiet.
    // An unrelated interrupt can advance irq_ex without proving a timer fired.
    for (int stopped = -1; stopped < MAX_CPUS; ++stopped) {
        uint32_t last[MAX_CPUS] = {0};
        uint8_t quiet[MAX_CPUS] = {0};
        for (int pass = 0; pass <= 2; ++pass) {
            for (int i = 0; i < MAX_CPUS; ++i) {
                struct piano_hb_cpu_view v = {.cpu = i, .up = true,
                    .armcpu_timer = UINT32_MAX - 1u + (i == stopped ? 0u : (unsigned)pass)};
                char line[PIANO_HB_CPU_LINE], expected[32];
                assert(piano_hb_format_cpu(line, sizeof(line), &v) < sizeof(line));
                snprintf(expected, sizeof(expected), "timer %u", v.armcpu_timer);
                assert(strstr(line, expected));
                assert(piano_guard_cpu_quiet(v.armcpu_timer, &last[i], &quiet[i], pass > 0, true)
                       == (pass == 2 && stopped == i));
            }
        }
    }
}

int main(void)
{
    boot();
    fail_alloc = true;
    piano_idle_launchd();
    assert(!piano_idle_gate_call && !due);
    idle(7, 0);
    boot();
    piano_idle_launchd();
    piano_idle_launchd();
    assert(allocations == 1);
    processors[3].state = 2;
    assert(piano_cpuidle_set_level(1) == 0);
    for (int i = 1; i <= 34; ++i) {
        processors[3].state = i == 29 || i == 31 || i >= 33 ? PROCESSOR_IDLE : 2;
        step();
        if (i < 34) assert(!piano_cpuidle_cur && !mode_calls && !piano_idle_ready);
    }
    assert(!due && piano_cpuidle_level() == 1 && piano_osi && mode_calls == 1);
    piano_idle_gate_call(NULL, NULL);
    assert(mode_calls == 1 && !due);
    for (int i = 0; i < MAX_CPUS; ++i) {
        idle(i, i >= 6);
        data[i].cpu_signal = SIGPdisabled;
        assert(!piano_cpuidle_level());
        idle(7, 0);
        data[i].cpu_signal = 0;
    }
    assert(piano_iw[6].rescued_full == 1 && piano_iw[7].rescued_full == 1);
    data[6].rtcPop = mono + 1000;
    idle(6, 1);
    assert(arm == 1000 && piano_iw[6].ceiling_inside == 1 && piano_iw[6].rescued_full == 1);
    piano_latency_us = 44;
    idle(7, 0);
    piano_latency_us = UINT32_MAX;
    data[7].cpu_signal = 1;
    idle(7, 0);
    data[7].cpu_signal = 0;
    assert(piano_cpuidle_set_level(0) == 0);
    idle(7, 0);
    boot();
    piano_idle_launchd();
    data[3].cpu_flags = InitState;
    for (int i = 0; i < 65; ++i) step();
    assert(!piano_idle_ready && !piano_cpuidle_cur && !mode_calls && due == 66000);
    boot();
    piano_idle_launchd();
    relapse = true;
    step();
    step();
    assert(!piano_idle_ready && !piano_cpuidle_cur && mode_calls == 1);
    data[3].cpu_signal = 0;
    step();
    assert(!piano_idle_ready);
    step();
    assert(piano_idle_ready && mode_calls == 1);
    boot();
    piano_idle_launchd();
    result = -1;
    assert(!piano_cpuidle_set_level(0));
    step();
    step();
    assert(mode_calls == 1 && !piano_osi && piano_idle_ready && !piano_cpuidle_cur);
    boot();
    piano_idle_launchd();
    no_reply = true;
    step();
    if (!setjmp(no_return)) {
        step();
        assert(false);
    }
    assert(!piano_idle_ready && !piano_cpuidle_cur && !locked && mode_calls == 1);
    uint32_t param = 0;
    assert(!piano_idle_pick(&piano_idle[7], 7, 3, 0, UINT64_MAX, &param));
    idle(7, 0);
    timers();
    puts("idle gate: late/dead CPU3, 8 timers, relapse, single OSI, no reply, wake and latency OK");
}
