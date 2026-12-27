/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../PianoSession.h"
#include <assert.h>
#include <string.h>
#include <stdio.h>
static unsigned char slots[2][4096];
static unsigned writes;
static int failed;
static int load(void *ctx, unsigned slot, unsigned char *out)
{
    (void)ctx;
    memcpy(out, slots[slot], 64);
    return 0;
}
static int save(void *ctx, unsigned slot, const unsigned char *in)
{
    (void)ctx;
    if (failed) return -1;
    memcpy(slots[slot], in, 64);
    ++writes;
    return 0;
}
int main(void)
{
    struct boot_guard_io io = {load, save, NULL};
    struct boot_os_probe p = {1,0,1,1,1,0,0,0,0};
    struct piano_session s;
    struct boot_guard_state st;
    struct stage0_record h = {0};
    stage0_u64 page[512] = {0};
    const char *ids[] = {"macos", "linux", "installer"};
    h.flags = STAGE0_HF_HAVE_ANDROID | STAGE0_HF_REQ_CLEARED;
    h.target = STAGE0_ID_MACOS;
    assert(!piano_special_request(&io, STAGE0_ID_FASTBOOT));
    stage0_handoff_write(page, &h);
    assert(!piano_session_begin(&s, 0, page, &io, &p));
    assert(boot_handoff_wants_fastboot(&s.handoff));
    assert(s.installed == (STAGE0_OS_MACOS | STAGE0_OS_ANDROID));
    for (unsigned i = 0; i <= 4; i++) {
        assert(!piano_session_begin(&s, 0, page, &io, &p));
        assert(!boot_handoff_wants_fastboot(&s.handoff));
        assert(s.installed == STAGE0_OS_MACOS);
        assert(piano_use_previous(&s) == (i >= 2));
        struct boot_menu_decision d = boot_apply_handoff_policy_ex(ids, 3, 0, 5, &s.handoff, &s.guard, s.has_prev);
        assert(d.default_index == (i == 4 ? 2u : 0u));
        if (i == 4) break;
        assert(!piano_session_launch(&s, "macos", piano_use_previous(&s)));
        assert(piano_session_returned(&s, "macos", 0, 0, 0) == BOOT_FAIL_COLD_RESET);
        assert(s.guard.macos == i+1);
    }
    assert(!piano_boot_stage(&io, STAGE0_BOOT_STAGE_XNU));
    assert(!boot_guard_clear(&io));
    unsigned before = writes;
    p.has_macos_ram = 1;
    stage0_handoff_write(page, &h);
    assert(!piano_session_begin(&s, 1, page, &io, &p));
    assert(!s.handoff.target && s.installed == STAGE0_OS_MACOS && !s.has_prev);
    assert(!piano_session_launch(&s, "macos", 0));
    assert(before == writes);
    p.has_macos_ram = 0;
    assert(!piano_session_begin(&s, 0, page, &io, &p));
    boot_guard_load(&io, &st);
    assert(st.current == STAGE0_BOOT_STAGE_UEFI && st.previous == STAGE0_BOOT_STAGE_XNU);
    assert(!st.g.macos && !s.handoff.target);
    failed = 1;
    assert(piano_session_launch(&s, "linux", 0));
    assert(piano_session_returned(&s, "linux", 1, 1, 0) == BOOT_FAIL_MENU_FALLBACK);
    puts("session: ok");
}
