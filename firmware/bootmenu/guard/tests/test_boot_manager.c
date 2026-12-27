// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../BootHandoff.h"
static void test_handoff_menu_policy(void)
{
    const char *triple_ids[] = { "macos", "linux", "android", "reset", "shutdown", "fastboot" };
    const char *single_ids[] = { "macos", "reset", "shutdown", "fastboot" };

    /* Absent handoff keeps unixnu.toml's default and countdown. */
    struct boot_menu_decision d = boot_apply_handoff_policy(triple_ids, 6, 0, 3, NULL);
    assert(d.default_index == 0 && d.menu_countdown_sec == 3 && d.notice == NULL);

    /* One-shot Linux selects index 1 and boots immediately without countdown. */
    struct stage0_record h;
    memset(&h, 0, sizeof(h));
    h.target = STAGE0_ID_LINUX;
    d = boot_apply_handoff_policy(triple_ids, 6, 0, 3, &h);
    assert(d.default_index == 1 && d.menu_countdown_sec == 0 && d.notice == NULL);

    /* One-shot Linux on a macOS-only layout pauses at the menu with an explanation. */
    d = boot_apply_handoff_policy(single_ids, 4, 0, 0, &h);
    assert(d.default_index == 0 && d.menu_countdown_sec == -1 && d.notice != NULL);

    /* Volume key held at boot forces the menu even on a single-OS (timeout=0) layout. */
    memset(&h, 0, sizeof(h));
    h.target = STAGE0_ID_NONE;
    h.keys   = STAGE0_KEY_VOL_DOWN;
    d = boot_apply_handoff_policy(single_ids, 4, 0, 0, &h);
    assert(d.default_index == 0 && d.menu_countdown_sec == -1 && d.notice == NULL);

    /* Explicit STAGE0_ID_MENU request forces the menu on Mac-style timeout=0 multi-OS. */
    memset(&h, 0, sizeof(h));
    h.target = STAGE0_ID_MENU;
    assert(!boot_handoff_wants_fastboot(&h));
    d = boot_apply_handoff_policy(triple_ids, 6, 2, 0, &h);
    assert(d.default_index == 2 && d.menu_countdown_sec == -1 && d.notice == NULL);

    /* Explicit STAGE0_ID_FASTBOOT request triggers UEFI ErhaiEnterFastboot unless suppressed by
     * REQ_CLEAR_ERR or a held volume key; if ErhaiEnterFastboot returns an error, policy holds menu. */
    memset(&h, 0, sizeof(h));
    h.target = STAGE0_ID_FASTBOOT;
    h.flags  = STAGE0_HF_REQ_CLEARED;
    assert(boot_handoff_wants_fastboot(&h));
    d = boot_apply_handoff_policy(triple_ids, 6, 0, 0, &h);
    assert(d.menu_countdown_sec == -1 && d.notice != NULL && strstr(d.notice, "Fastboot") != NULL);

    h.keys = STAGE0_KEY_VOL_DOWN;
    assert(!boot_handoff_wants_fastboot(&h));
    d = boot_apply_handoff_policy(triple_ids, 6, 0, 0, &h);
    assert(d.menu_countdown_sec == -1 && d.notice == NULL);

    memset(&h, 0, sizeof(h));
    h.target = STAGE0_ID_FASTBOOT;
    h.flags  = STAGE0_HF_REQ_CLEAR_ERR;
    assert(!boot_handoff_wants_fastboot(&h));
    d = boot_apply_handoff_policy(triple_ids, 6, 0, 0, &h);
    assert(d.menu_countdown_sec == -1 && d.notice != NULL && strstr(d.notice, "cleared") != NULL);

    /* A request that stage 0 could not clear pauses at the menu with an explanation
     * and never switches default_index to the uncleared request target. */
    memset(&h, 0, sizeof(h));
    h.flags  = STAGE0_HF_REQ_CLEAR_ERR;
    h.target = STAGE0_ID_LINUX;
    d = boot_apply_handoff_policy(triple_ids, 6, 0, 0, &h);
    assert(d.default_index == 0 && d.menu_countdown_sec == -1 && d.notice != NULL);

    /* Two consecutive unconfirmed boot attempts pause automatic boot for that OS,
     * while an unaffected OS can still boot normally. */
    struct boot_guard g = { 0U, 0U, 2U, 0U };
    memset(&h, 0, sizeof(h));
    h.target = STAGE0_ID_MACOS;
    d = boot_apply_handoff_policy_ex(triple_ids, 6, 0, 0, &h, &g, 0);
    assert(d.default_index == 0 && d.menu_countdown_sec == -1 && d.notice != NULL);
    assert(strstr(d.notice, "macOS") != NULL);

    /* The guard alone pauses: a temporary RAM boot has no handoff record. */
    d = boot_apply_handoff_policy_ex(triple_ids, 6, 0, 3, NULL, &g, 0);
    assert(d.default_index == 0 && d.menu_countdown_sec == -1 && d.notice != NULL);

    h.target = STAGE0_ID_LINUX;
    d = boot_apply_handoff_policy_ex(triple_ids, 6, 0, 3, &h, &g, 0);
    assert(d.default_index == 1 && d.menu_countdown_sec == 0 && d.notice == NULL);

    /* Android is not counted and never pauses at the menu. */
    memset(&h, 0, sizeof(h));
    g = (struct boot_guard){ 2U, 2U, 2U, 2U };
    d = boot_apply_handoff_policy_ex(triple_ids, 6, 2, 3, &h, &g, 0);
    assert(d.default_index == 2 && d.menu_countdown_sec == 3 && d.notice == NULL);

    /* All four wait (-1) cases resolve to bounded auto-targets; not-installed and
     * clear_err never target the requested OS. */
    struct boot_auto_target at;

    memset(&h, 0, sizeof(h));
    g = (struct boot_guard){ 0U, 0U, 0U, 2U };
    d = boot_apply_handoff_policy_ex(triple_ids, 6, 1, 3, &h, &g, 0);
    assert(d.menu_countdown_sec == -1);
    at = boot_select_auto_target(triple_ids, 6, d.default_index, 0ULL, &g, 0, STAGE0_OS_ALL_MASK);
    assert(at.kind == BOOT_AUTO_ENTRY && at.entry_index == 0U);

    memset(&h, 0, sizeof(h));
    h.target = STAGE0_ID_LINUX;
    d = boot_apply_handoff_policy(single_ids, 4, 0, 0, &h);
    assert(d.menu_countdown_sec == -1 && d.default_index == 0U);
    at = boot_select_auto_target(single_ids, 4, d.default_index, 0ULL, NULL, 0, STAGE0_OS_MACOS);
    assert(at.kind == BOOT_AUTO_ENTRY && at.entry_index == 0U);

    memset(&h, 0, sizeof(h));
    h.flags  = STAGE0_HF_REQ_CLEAR_ERR;
    h.target = STAGE0_ID_LINUX;
    d = boot_apply_handoff_policy(triple_ids, 6, 0, 3, &h);
    assert(d.menu_countdown_sec == -1 && d.default_index == 0U);
    at = boot_select_auto_target(triple_ids, 6, d.default_index, 0ULL, NULL, 0, STAGE0_OS_ALL_MASK);
    assert(at.kind == BOOT_AUTO_ENTRY && at.entry_index == 0U);

    memset(&h, 0, sizeof(h));
    h.target = STAGE0_ID_MENU;
    d = boot_apply_handoff_policy(triple_ids, 6, 0, 0, &h);
    assert(d.menu_countdown_sec == -1);
    at = boot_select_auto_target(triple_ids, 6, d.default_index, 0ULL, NULL, 0, STAGE0_OS_ALL_MASK);
    assert(at.kind == BOOT_AUTO_ENTRY && at.entry_index == 0U);
}

/* macos_nvram's two slots; `tear_write` (1-based) loses power halfway through that write. */
struct sim_nvram {
    boot_guard_u8 slot[BOOT_GUARD_SLOTS][BOOT_GUARD_SLOT_BYTES];
    unsigned      writes;
    unsigned      tear_write;
};

static int sim_nvram_read(void *ctx, unsigned slot, boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES])
{
    struct sim_nvram *n = (struct sim_nvram *)ctx;
    assert(slot < BOOT_GUARD_SLOTS);
    memcpy(record, n->slot[slot], BOOT_GUARD_RECORD_BYTES);
    return 0;
}

static int sim_nvram_write(void *ctx, unsigned slot, const boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES])
{
    struct sim_nvram *n = (struct sim_nvram *)ctx;
    assert(slot < BOOT_GUARD_SLOTS);
    if (++n->writes == n->tear_write) {
        memcpy(n->slot[slot], record, BOOT_GUARD_RECORD_BYTES / 2U);
        return -1;
    }
    memset(n->slot[slot], 0, BOOT_GUARD_SLOT_BYTES);
    memcpy(n->slot[slot], record, BOOT_GUARD_RECORD_BYTES);
    return 0;
}

static struct boot_guard_io sim_nvram_io(struct sim_nvram *n)
{
    memset(n, 0, sizeof(*n));
    struct boot_guard_io io = { sim_nvram_read, sim_nvram_write, n };
    return io;
}

static void test_launcher_and_darwin_fallback_guard(void)
{
    const char *triple_ids[] = { "macos", "linux", "android", "reset", "shutdown", "fastboot" };
    struct sim_nvram nv;
    struct boot_guard_io io = sim_nvram_io(&nv);
    struct boot_guard g;

    /* 1. UniXNULaunchDxe plan:
     *    - 1st failure (prior=0 -> after=1): 30 s cold reset (BOOT_LAUNCHER_COLD_RESET);
     *    - 2nd consecutive failure (prior=1 -> after=2): 30 s wait then terminal state;
     *    - After 2 hangs of UniXNU.efi (prior=2): skip UniXNU.efi, try UniXNU.prev.efi;
     *    - After 2 hangs of UniXNU.prev.efi too (prior=4): skip both, enter terminal state. */
    struct boot_launcher_plan p0 = boot_launcher_plan_for(0U);
    assert(p0.try_primary == 1 && p0.try_prev == 1 && p0.on_timeout == BOOT_LAUNCHER_COLD_RESET);

    struct boot_launcher_plan p1 = boot_launcher_plan_for(1U);
    assert(p1.try_primary == 1 && p1.try_prev == 1 && p1.on_timeout == BOOT_LAUNCHER_TERMINAL);

    struct boot_launcher_plan p2 = boot_launcher_plan_for(2U);
    assert(p2.try_primary == 0 && p2.try_prev == 1 && p2.on_timeout == BOOT_LAUNCHER_TERMINAL);

    struct boot_launcher_plan p4 = boot_launcher_plan_for(4U);
    assert(p4.try_primary == 0 && p4.try_prev == 0 && p4.on_timeout == BOOT_LAUNCHER_TERMINAL);

    /* 2. BOOT.BIN -> BOOT.PREV.BIN fallback lifecycle across simulated warm resets. */
    /* Boot 1: primary BOOT.BIN selected and recorded (boot_bin=1, macos=1). */
    assert(boot_guard_note_launcher(&io) == 1U);
    boot_guard_read(&io, &g);
    assert(g.launcher == 1U && g.boot_bin == 0U);
    assert(boot_darwin_select_bundle(0U) == BOOT_DARWIN_TRY_PRIMARY);
    assert(boot_darwin_record_attempt(&io, 0) == 0);
    boot_guard_read(&io, &g);
    assert(g.launcher == 0U && g.boot_bin == 1U && g.macos == 1U);

    /* Boot 2 (after the 1st XNU hang): primary BOOT.BIN tried a 2nd time (boot_bin=2, macos=2). */
    struct boot_menu_decision d = boot_apply_handoff_policy_ex(triple_ids, 6, 0, 0, NULL, &g, 1);
    assert(d.default_index == 0 && d.menu_countdown_sec == 0 && d.notice == NULL);
    assert(boot_darwin_select_bundle(g.boot_bin) == BOOT_DARWIN_TRY_PRIMARY);
    assert(boot_darwin_record_attempt(&io, 0) == 0);

    /* Boot 3 (after the 2nd XNU hang): without BOOT.PREV.BIN the menu pauses; with it the
     * menu boots with a notice and DarwinLoader selects BOOT.PREV.BIN. */
    boot_guard_read(&io, &g);
    assert(g.boot_bin == 2U && g.macos == 2U);
    d = boot_apply_handoff_policy_ex(triple_ids, 6, 0, 0, NULL, &g, 0);
    assert(d.menu_countdown_sec == -1 && d.notice != NULL);
    d = boot_apply_handoff_policy_ex(triple_ids, 6, 0, 0, NULL, &g, 1);
    assert(d.default_index == 0 && d.menu_countdown_sec == 0);
    assert(d.notice != NULL && strstr(d.notice, "previous BOOT.BIN") != NULL);
    assert(boot_darwin_select_bundle(g.boot_bin) == BOOT_DARWIN_USE_PREV);
    assert(boot_darwin_record_attempt(&io, 1) == 0);

    /* Boot 4: BOOT.PREV.BIN hangs too (macos=3 -> 4). */
    boot_guard_read(&io, &g);
    d = boot_apply_handoff_policy_ex(triple_ids, 6, 0, 0, NULL, &g, 1);
    assert(d.menu_countdown_sec == 0);
    assert(boot_darwin_select_bundle(g.boot_bin) == BOOT_DARWIN_USE_PREV);
    assert(boot_darwin_record_attempt(&io, 1) == 0);

    /* Boot 5: both BOOT.BIN and BOOT.PREV.BIN failed twice: the menu pauses automatic boot. */
    boot_guard_read(&io, &g);
    assert(g.macos == 4U);
    d = boot_apply_handoff_policy_ex(triple_ids, 6, 0, 0, NULL, &g, 1);
    assert(d.menu_countdown_sec == -1 && d.notice != NULL && strstr(d.notice, "macOS failed twice") != NULL);

    /* A confirmed boot clears everything. */
    assert(boot_guard_note_linux(&io) == 1U);
    assert(boot_guard_clear(&io) == 0);
    boot_guard_read(&io, &g);
    assert(g.launcher == 0U && g.boot_bin == 0U && g.macos == 0U && g.linux_os == 0U);
    d = boot_apply_handoff_policy_ex(triple_ids, 6, 0, 0, NULL, &g, 1);
    assert(d.menu_countdown_sec == 0 && d.notice == NULL);
}

static void test_macos_loop_reaches_threshold(void)
{
    const char *triple_ids[] = { "macos", "linux", "android", "reset", "shutdown", "fastboot" };

    for (int has_prev = 0; has_prev < 2; ++has_prev) {
        for (unsigned tear = 0U; tear <= 12U; ++tear) {
            struct sim_nvram nv;
            struct boot_guard_io io = sim_nvram_io(&nv);
            nv.tear_write = tear;
            struct boot_menu_decision d;
            struct boot_guard g;
            unsigned paused_at = 0U;

            for (unsigned boot = 1U; boot <= 12U && !paused_at; ++boot) {
                /* UniXNULaunchDxe */
                boot_guard_read(&io, &g);
                assert(boot_launcher_plan_for(g.launcher).try_primary);
                (void)boot_guard_note_launcher(&io);
                /* UniXNU menu (ErhaiApplyStage0Handoff): the menu waits, the loop is over. */
                boot_guard_read(&io, &g);
                d = boot_apply_handoff_policy_ex(triple_ids, 6, 0, 3, NULL, &g, has_prev);
                if (d.menu_countdown_sec < 0) {
                    paused_at = boot;
                    break;
                }
                (void)boot_guard_clear_launcher(&io);
                /* DarwinLoader, right before ExitBootServices; XNU then hangs and the watchdog resets. */
                boot_guard_read(&io, &g);
                int used_prev = boot_darwin_select_bundle(g.boot_bin) == BOOT_DARWIN_USE_PREV;
                assert(!used_prev || has_prev);
                (void)boot_darwin_record_attempt(&io, used_prev);
            }
            const unsigned expected = has_prev ? 5U : 3U;
            assert(paused_at == expected || (tear && paused_at == expected + 1U));
            assert(d.notice != NULL && strstr(d.notice, "macOS failed twice") != NULL);
        }
    }

}

static void test_terminal_and_launcher_outcomes(void)
{
    assert(boot_terminal_action_for(BOOT_VBUS_PRESENT) == BOOT_TERMINAL_FASTBOOT);
    assert(boot_terminal_action_for(BOOT_VBUS_UNKNOWN) == BOOT_TERMINAL_FASTBOOT);
    assert(boot_terminal_action_for(BOOT_VBUS_ABSENT) == BOOT_TERMINAL_SHUTDOWN);

    /* 1st launcher failure always cold-resets after 30 s regardless of VBUS. */
    assert(boot_launcher_timeout_outcome(0U, BOOT_VBUS_PRESENT) == BOOT_OUTCOME_COLD_RESET);
    assert(boot_launcher_timeout_outcome(0U, BOOT_VBUS_ABSENT) == BOOT_OUTCOME_COLD_RESET);
    assert(boot_launcher_timeout_outcome(0U, BOOT_VBUS_UNKNOWN) == BOOT_OUTCOME_COLD_RESET);

    /* From the 2nd consecutive failure onward, timeout enters Fastboot or shuts down. */
    for (stage0_u32 prior = 1U; prior <= 4U; ++prior) {
        assert(boot_launcher_timeout_outcome(prior, BOOT_VBUS_PRESENT) == BOOT_OUTCOME_FASTBOOT);
        assert(boot_launcher_timeout_outcome(prior, BOOT_VBUS_UNKNOWN) == BOOT_OUTCOME_FASTBOOT);
        assert(boot_launcher_timeout_outcome(prior, BOOT_VBUS_ABSENT) == BOOT_OUTCOME_SHUTDOWN);
    }
}

static void test_installed_os_inventory_and_filtering(void)
{
    /* 1. Probe combinations -> installed-os bitmap. */
    struct boot_os_probe p;
    memset(&p, 0, sizeof(p));
    assert(boot_compute_installed_os(NULL) == 0U);
    assert(boot_compute_installed_os(&p) == 0U);

    /* Android depends solely on Stage 0 have_android flag. */
    p.have_android = 1;
    assert(boot_compute_installed_os(&p) == STAGE0_OS_ANDROID);

    /* macOS counts if any of RAM bundle, BOOT.BIN, or BOOT.PREV.BIN is present. */
    memset(&p, 0, sizeof(p));
    p.has_macos_bin = 1;
    assert(boot_compute_installed_os(&p) == STAGE0_OS_MACOS);
    memset(&p, 0, sizeof(p));
    p.has_macos_prev = 1;
    assert(boot_compute_installed_os(&p) == STAGE0_OS_MACOS);
    memset(&p, 0, sizeof(p));
    p.has_macos_ram = 1;
    assert(boot_compute_installed_os(&p) == STAGE0_OS_MACOS);

    /* Linux requires partition + all 4 files (vmlinuz, initrd, dtb, cmdline); missing any one drops it. */
    memset(&p, 0, sizeof(p));
    p.has_linux_part = p.has_linux_kernel = p.has_linux_initrd = p.has_linux_dtb = p.has_linux_cmdline = 1;
    assert(boot_compute_installed_os(&p) == STAGE0_OS_LINUX);
    for (int drop = 0; drop < 5; ++drop) {
        struct boot_os_probe q = p;
        if (drop == 0) q.has_linux_part = 0;
        if (drop == 1) q.has_linux_kernel = 0;
        if (drop == 2) q.has_linux_initrd = 0;
        if (drop == 3) q.has_linux_dtb = 0;
        if (drop == 4) q.has_linux_cmdline = 0;
        assert(boot_compute_installed_os(&q) == 0U);
    }

    /* All three present. */
    p.have_android = 1;
    p.has_macos_bin = 1;
    assert(boot_compute_installed_os(&p) == STAGE0_OS_ALL_MASK);

    /* 2. Menu filtering and default index adjustment. */
    const char *triple_ids[] = { "macos", "linux", "android", "reset", "shutdown", "fastboot" };
    unsigned keep[6];
    unsigned def = 2U; /* android */
    unsigned n = boot_filter_installed_indices(triple_ids, 6, STAGE0_OS_MACOS | STAGE0_OS_ANDROID, &def, keep);
    assert(n == 5U && def == 1U);
    assert(strcmp(triple_ids[keep[0]], "macos") == 0);
    assert(strcmp(triple_ids[keep[1]], "android") == 0);
    assert(strcmp(triple_ids[keep[2]], "reset") == 0);

    /* Dropped default resets to 0. */
    def = 1U; /* linux */
    n = boot_filter_installed_indices(triple_ids, 6, STAGE0_OS_MACOS | STAGE0_OS_ANDROID, &def, keep);
    assert(n == 5U && def == 0U);

    /* No OS installed leaves only utility actions; auto-target enters terminal. */
    def = 0U;
    n = boot_filter_installed_indices(triple_ids, 6, 0U, &def, keep);
    assert(n == 3U && def == 0U);
    const char *filtered_none[3] = { triple_ids[keep[0]], triple_ids[keep[1]], triple_ids[keep[2]] };
    struct boot_auto_target at = boot_select_auto_target(filtered_none, n, def, 0ULL, NULL, 0, 0U);
    assert(at.kind == BOOT_AUTO_TERMINAL);

    /* Auto-target never selects an OS missing from installed_os even if still listed. */
    at = boot_select_auto_target(triple_ids, 6, 1U, 0ULL, NULL, 0, STAGE0_OS_ANDROID);
    assert(at.kind == BOOT_AUTO_ENTRY && at.entry_index == 2U);

    /* 3. 03:43 incident replay: linux_rootfs partition exists but /boot/erhai is empty.
     *    Linux is absent from the inventory and filtered out of the menu; a one-shot
     *    STAGE0_ID_LINUX request is treated as "not installed" and bounded auto-target
     *    resumes to default macOS. */
    memset(&p, 0, sizeof(p));
    p.have_android   = 1;
    p.has_macos_bin  = 1;
    p.has_linux_part = 1; /* partition present, all 4 files missing */
    stage0_u32 inv = boot_compute_installed_os(&p);
    assert(inv == (STAGE0_OS_MACOS | STAGE0_OS_ANDROID));
    assert(!stage0_os_installed(inv, STAGE0_ID_LINUX));

    def = 0U;
    n = boot_filter_installed_indices(triple_ids, 6, inv, &def, keep);
    assert(n == 5U && def == 0U);
    const char *filtered_ids[6];
    for (unsigned i = 0U; i < n; ++i) {
        filtered_ids[i] = triple_ids[keep[i]];
        assert(strcmp(filtered_ids[i], "linux") != 0);
    }

    struct stage0_record h;
    memset(&h, 0, sizeof(h));
    h.flags  = STAGE0_HF_HAVE_ANDROID | STAGE0_HF_REQ_CLEARED;
    h.target = STAGE0_ID_LINUX;
    struct boot_menu_decision d = boot_apply_handoff_policy_ex(filtered_ids, n, def, 3, &h, NULL, 0);
    assert(d.default_index == 0U && d.menu_countdown_sec == -1 && d.notice != NULL);
    assert(strstr(d.notice, "not installed") != NULL);

    at = boot_select_auto_target(filtered_ids, n, d.default_index, 0ULL, NULL, 0, inv);
    assert(at.kind == BOOT_AUTO_ENTRY && at.entry_index == 0U);
    assert(strcmp(filtered_ids[at.entry_index], "macos") == 0);
}

static void test_paused_macos_selects_installer(void)
{
    const char *ids[]    = { "macos", "linux", "installer", "reset", "shutdown", "fastboot" };
    const char *no_ids[] = { "macos", "linux", "reset", "shutdown", "fastboot" };
    struct boot_guard g;
    boot_guard_zero(&g);
    stage0_u32 both = STAGE0_OS_MACOS | STAGE0_OS_LINUX;

    struct boot_menu_decision d = boot_apply_handoff_policy_ex(ids, 6, 0, 3, NULL, &g, 0);
    assert(d.default_index == 0 && d.menu_countdown_sec == 3 && d.notice == NULL);

    g.macos = BOOT_GUARD_PAUSE_ATTEMPTS;
    d = boot_apply_handoff_policy_ex(ids, 6, 0, 3, NULL, &g, 0);
    assert(d.default_index == 2 && d.menu_countdown_sec == -1);
    assert(strcmp(d.notice, "macOS failed twice in a row; Install and update selected") == 0);
    struct boot_auto_target t = boot_select_auto_target(ids, 6, d.default_index, 0, &g, 0, both);
    assert(t.kind == BOOT_AUTO_ENTRY && t.entry_index == 2);
    /* The installer failed to start this boot: the next bootable system, then terminal recovery. */
    t = boot_select_auto_target(ids, 6, d.default_index, 1ULL << 2, &g, 0, both);
    assert(t.kind == BOOT_AUTO_ENTRY && t.entry_index == 1);
    g.linux_os = BOOT_GUARD_PAUSE_ATTEMPTS;
    t = boot_select_auto_target(ids, 6, d.default_index, 1ULL << 2, &g, 0, both);
    assert(t.kind == BOOT_AUTO_TERMINAL);

    d = boot_apply_handoff_policy_ex(no_ids, 5, 0, 3, NULL, &g, 0);
    assert(d.default_index == 0 && d.menu_countdown_sec == -1);
    assert(strcmp(d.notice, "macOS failed twice in a row; automatic boot paused") == 0);

    boot_guard_zero(&g);
    g.linux_os = BOOT_GUARD_PAUSE_ATTEMPTS;
    d = boot_apply_handoff_policy_ex(ids, 6, 1, 3, NULL, &g, 0);
    assert(d.default_index == 1 && d.menu_countdown_sec == -1);

    /* Never an installed system: kept by the filter, never counted or paused, no cold reset on failure. */
    unsigned def = 0, keep[6];
    assert(boot_filter_installed_indices(ids, 6, STAGE0_OS_MACOS, &def, keep) == 5 && keep[1] == 2);
    assert(boot_decide_after_failure(BOOT_INSTALLER_ENTRY, 2, 2, 0, 0) == BOOT_FAIL_MENU_FALLBACK);
}

int main(void)
{
    test_handoff_menu_policy();
    test_paused_macos_selects_installer();
    test_launcher_and_darwin_fallback_guard();
    test_macos_loop_reaches_threshold();
    test_terminal_and_launcher_outcomes();
    test_installed_os_inventory_and_filtering();
    return 0;
}
