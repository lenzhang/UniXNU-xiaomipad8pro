/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_BOOT_SESSION_H
#define PIANO_BOOT_SESSION_H
#include "BootHandoff.h"

/* The selector routes menu and fastboot through a one-shot macOS start.
 * Only a consumed macOS one-shot can carry this extension. A default
 * selection or a volume override invalidates it on the next installed boot. */
static inline int piano_special_request(const struct boot_guard_io *io, unsigned target)
{
    struct boot_guard_state st;
    boot_guard_load(io, &st);
    return boot_guard_commit(io, &st, &st.g, st.current, st.previous,
        target == STAGE0_ID_MENU || target == STAGE0_ID_FASTBOOT ? (boot_guard_u8)target : 0);
}

static inline int piano_boot_stage(const struct boot_guard_io *io, boot_guard_u8 stage)
{
    struct boot_guard_state st;
    boot_guard_load(io, &st);
    return boot_guard_commit(io, &st, &st.g, stage, st.previous, st.request);
}

/* Called once after storage discovery. There is no separate ESP launcher
 * in Piano's FD. A RAM session gets neither the IO callbacks nor the
 * retained handoff, even on reset with a matching old selector byte. */
struct piano_session {
    const struct boot_guard_io *io;
    struct boot_guard guard;
    struct stage0_record handoff;
    stage0_u32 installed;
    int has_prev, primary, recorded, temporary;
};

static inline int piano_session_begin(struct piano_session *s, int temporary,
    volatile void *page, const struct boot_guard_io *io, const struct boot_os_probe *probe)
{
    struct boot_guard_state st;
    struct boot_os_probe live = *probe;
    s->temporary = temporary;
    s->io = temporary ? 0 : io;
    s->recorded = 0;
    s->has_prev = !temporary && live.has_macos_prev;
    s->primary = temporary ? live.has_macos_ram : live.has_macos_bin;
    boot_guard_zero(&s->guard);
    stage0_record_zero(&s->handoff);
    if (!stage0_handoff_consume(page, &s->handoff) || temporary)
        stage0_record_zero(&s->handoff);
    live.have_android = (s->handoff.flags & STAGE0_HF_HAVE_ANDROID) != 0;
    if (temporary) {
        live.has_macos_bin = live.has_macos_prev = live.has_linux_part = 0;
    }
    s->installed = boot_compute_installed_os(&live);
    if (!s->io) return 0;

    boot_guard_load(io, &st);
    s->guard = st.g;
    unsigned special = st.request;
    struct boot_guard g = st.g;
    g.launcher = boot_guard_inc(g.launcher);
    if (boot_guard_commit(io, &st, &g, STAGE0_BOOT_STAGE_UEFI, st.current, 0) != 0)
        return -1;
    if ((special == STAGE0_ID_MENU || special == STAGE0_ID_FASTBOOT) &&
        s->handoff.target == STAGE0_ID_MACOS &&
        (s->handoff.flags & STAGE0_HF_REQ_CLEARED) &&
        !(s->handoff.flags & STAGE0_HF_REQ_CLEAR_ERR) && !s->handoff.keys)
        s->handoff.target = special;
    return 0;
}

static inline int piano_use_previous(const struct piano_session *s)
{
    return s->has_prev && (!s->primary ||
        boot_darwin_select_bundle(s->guard.boot_bin) == BOOT_DARWIN_USE_PREV);
}

/* Exactly one write per launch, including a launch whose loader returns.
 * macOS uses a matched entry (kernel, tree and initrd) on each attempt. */
static inline int piano_session_launch(struct piano_session *s, const char *id, int previous)
{
    s->recorded = 0;
    if (!s->io) return 0;
    struct boot_guard_state st;
    boot_guard_load(s->io, &st);
    struct boot_guard g = st.g;
    g.launcher = 0;
    boot_guard_u8 stage = st.current;
    if (bh_str_eq(id, "macos")) {
        stage = STAGE0_BOOT_STAGE_DARWINBOOT;
        if (!previous) g.boot_bin = boot_guard_inc(g.boot_bin);
        else if (g.boot_bin < BOOT_GUARD_MAX_ATTEMPTS) g.boot_bin = BOOT_GUARD_MAX_ATTEMPTS;
        g.macos = boot_guard_inc(g.macos);
    } else if (bh_str_eq(id, "linux")) {
        g.linux_os = boot_guard_inc(g.linux_os);
    }
    if (boot_guard_commit(s->io, &st, &g, stage, st.previous, st.request) != 0) return -1;
    s->guard = g;
    s->recorded = boot_entry_is_counted_os(id);
    return 0;
}

static inline enum boot_failure_action piano_session_returned(struct piano_session *s, const char *id,
    unsigned index, unsigned automatic, int was_paused)
{
    /* Never cold reset into the same failing default if there is no
     * durable record of this attempt. Continue in menu order instead. */
    return s->recorded ? boot_decide_after_failure(id, index, automatic, 0, was_paused)
                       : BOOT_FAIL_MENU_FALLBACK;
}
#endif
