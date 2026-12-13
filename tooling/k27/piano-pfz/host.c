// SPDX-License-Identifier: MIT
// Run by test-piano-pfz-specres.py with functions extracted from the staged tree.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(test) do { checks++; if (!(test)) { \
    fprintf(stderr, "check failed at %d: %s\n", __LINE__, #test); exit(42); } } while (0)

#define CONFIG_ARM_PFZ 1
#define ARM64_BOARD_CONFIG_BCM2837 1
#define ARM_FEATURE_FLAG(name) int gARM_ ## name
#include "arm/arm_features.inc"
#undef ARM_FEATURE_FLAG
#define SECURITY_READ_ONLY_LATE(t) t
#define PAGE_SIZE 4096
typedef uint64_t addr64_t;
typedef uintptr_t vm_offset_t;
static size_t size_of_pfz;
static char code[PAGE_SIZE];
static uint32_t page[PAGE_SIZE / 4 + 1];
static const uint64_t commpage_text64_location = 0x12345000;
#define commpage_text_start code
#define commpage_text_end (code + 820)
#define commpage_text_preemptible_functions code[332]
#define _COMM_PAGE64_TEXT_START_ADDRESS page
#define panic(...) abort()
static unsigned flushed;
static void InvalidatePoU_IcacheRegion(vm_offset_t address, size_t size)
{
    CHECK(address == (uintptr_t)page && size == PAGE_SIZE);
    CHECK(page[PAGE_SIZE / 4 - 1] == 0xd4205340);
    flushed++;
}

static bool commPagePtr;
static uint64_t caps, _cpu_capabilities;
#define _COMM_PAGE_CPU_CAPABILITIES64 ((uintptr_t)&caps)
#define _COMM_PAGE_RW_OFFSET 0
#define ml_get_cpu_count() 8u
#define os_atomic_inc(p, o) __atomic_add_fetch(p, 1, __ATOMIC_ACQ_REL)
#define os_atomic_load(p, o) __atomic_load_n(p, __ATOMIC_SEQ_CST)
#define os_atomic_xchg(p, v, o) __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST)
#define os_atomic_andnot(p, v, o) __atomic_fetch_and(p, ~(v), __ATOMIC_SEQ_CST)
// Interleave a failed wake between the publisher's first veto check and its OR.
static bool veto_at_publish;
#define os_atomic_or(p, v, o) do { \
    if (veto_at_publish) piano_specres_failed = true; \
    __atomic_fetch_or(p, v, __ATOMIC_SEQ_CST); \
} while (0)

static int arg;
static bool PE_parse_boot_argn(const char *name, unsigned *value, size_t size)
{
    CHECK(!strcmp(name, "piano-specres") && size == sizeof(*value));
    if (arg < 0) return false;
    *value = arg;
    return true;
}

static uint64_t control, id, pending;
static unsigned reads, writes;
static bool denied, dirty;
static uint64_t read_reg(const char *reg)
{
    if (!strcmp(reg, "SCTLR_EL1")) return control;
    CHECK(!strcmp(reg, "ID_AA64ISAR1_EL1"));
    reads++;
    return id;
}
static void write_reg(const char *reg, uint64_t value)
{
    CHECK(!strcmp(reg, "SCTLR_EL1") && !dirty);
    writes++;
    dirty = true;
    pending = value;
}
static void sync_reg(void)
{
    if (dirty && !denied) control = pending;
    dirty = false;
}
#define __builtin_arm_rsr64 read_reg
#define __builtin_arm_wsr64 write_reg
#define __builtin_arm_isb(scope) sync_reg()
#include "staged.inc"

#define ENABLE (1ull << 10)
#define BIT (1ull << 44)
#define OTHER (1ull << 50 | 1ull << 31 | 1ull << 30 | 1ull << 27 | 1ull << 13 | 1ull)
#define ISAR1 0x10111101211052ull
static void reset(void)
{
    piano_specres_boot_capable = veto_at_publish = false;
    piano_specres_requested = 1;
    piano_specres_cpus = writes = reads = 0;
    piano_specres_failed = commPagePtr = denied = dirty = false;
    control = OTHER;
    id = ISAR1;
    arg = -1;
    caps = _cpu_capabilities = 1;
    gARM_FEAT_SPECRES = 0;
}

static void bringup(int missing, int refused, bool boot_first)
{
    reset();
    for (int cpu = 0; cpu < 8; cpu++) {
        control = OTHER;
        denied = cpu == refused;
        id = cpu == missing ? 0 : ISAR1;
        if (!cpu) piano_specres_bootstrap();
        else piano_specres_restore();
        CHECK(control == (OTHER | (denied || !id ? 0 : ENABLE)) && !dirty);
        if (cpu == 0 && boot_first) piano_specres_cpu_started();
        if (cpu == 0) {
            commPagePtr = true;
            commpage_init_arm_optional_features_isar1(&_cpu_capabilities, true);
            caps = _cpu_capabilities;
            initial_publication();
        }
        CHECK(!(caps & BIT) && !(_get_cpu_capabilities() & BIT));
        if (cpu || !boot_first) piano_specres_cpu_started();
        CHECK(!!(caps & BIT) == (cpu == 7 && missing < 0 && refused < 0));
        CHECK(_get_cpu_capabilities() == caps && (caps & 1));
        CHECK(!(_cpu_capabilities & BIT) && !gARM_FEAT_SPECRES);
    }
}

int main(void)
{
    CHECK(SCTLR_EnRCTX == ENABLE && kHasFeatSPECRES == BIT);
    CHECK(piano_specres_requested == 1);
    for (int i = 0; i < 8; ++i) {
        bringup(i, -1, false);
        bringup(-1, i, true);
    }
    reset();
    commPagePtr = true;
    piano_specres_cpus = 8;
    initial_publication();
    CHECK(!(caps & BIT));  // Boot decoder vetoes the otherwise complete first starts.
    caps = _cpu_capabilities = BIT | 1;
    veto_at_publish = true;
    initial_publication();
    CHECK(piano_specres_failed && !(caps & BIT));
    bringup(-1, -1, true);
    bringup(-1, -1, false);
    reads = writes = 0;
    piano_specres_restore();
    CHECK(!reads && !writes);
    control = OTHER;
    piano_specres_restore();
    CHECK(control == (OTHER | ENABLE) && writes == 1 && (caps & BIT));
    control = OTHER;
    denied = true;
    piano_specres_restore();
    CHECK(piano_specres_failed && !(caps & BIT) && _get_cpu_capabilities() == caps);
    denied = false;
    piano_specres_restore();
    piano_specres_publish();
    CHECK(!(caps & BIT) && control == (OTHER | ENABLE));

    reset();
    arg = 0;
    control |= ENABLE;
    piano_specres_bootstrap();
    piano_specres_restore();
    piano_specres_cpu_started();
    CHECK(control == OTHER && writes == 1 && !piano_specres_cpus && !dirty);
    for (unsigned level = 0; level <= 2; ++level) {
        for (unsigned on = 0; on <= 1; ++on) {
            reset();
            id = (uint64_t)level << 40;
            control = on ? ENABLE : 0;
            commpage_init_arm_optional_features_isar1(&caps, true);
            CHECK(!!(caps & BIT) == (level && on) && gARM_FEAT_SPECRES == (level && on));
            piano_specres_restore();
            CHECK(control == (level || on ? ENABLE : 0));
        }
    }
    const uint64_t ids[] = { ISAR1, ISAR1 | (1ull << 28), 5ull << 8, 1ull << 28 };
    for (size_t i = 0; i < sizeof(ids) / sizeof(*ids); i++) {
        for (int keys = 0; keys < 2; keys++) {
            reset();
            id = ids[i];
            control = keys ? OTHER : 0;
            commpage_init_arm_optional_features_isar1(&caps, true);
            CHECK(!(caps & (kHasFeatPAuth | kHasArmv8GPI)));
            CHECK(!gARM_FEAT_PAuth && !gARM_FEAT_PAuth2 && !gARM_FEAT_FPAC &&
                !gARM_FEAT_FPACCOMBINE && !gARM_FEAT_PACIMP);
        }
    }
    piano_report_pauth(ISAR1);
    piano_report_pauth(1ull << 28);
    for (unsigned i = 0; i < sizeof(code); ++i) code[i] = (char)i;
    page[PAGE_SIZE / 4] = 123;
    commpage_text_populate();
    CHECK(!memcmp(page, code, 820) && flushed == 1 && page[PAGE_SIZE / 4] == 123);
    for (unsigned i = 820 / 4; i < PAGE_SIZE / 4; i++) CHECK(page[i] == 0xd4205340);
    for (int i = -1; i <= PAGE_SIZE; i++)
        CHECK(commpage_is_in_pfz64(commpage_text64_location + i) == (i >= 0 && i < 332));
    printf("%u checks passed\n", checks);
}
