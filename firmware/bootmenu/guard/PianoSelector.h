/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_SELECTOR_RECORD_H
#define PIANO_SELECTOR_RECORD_H
#include "stage0_handoff.h"

/* Included by selector.c after bootflag.h. The combined image embeds stock
 * Android. The pre-existing six words remain available to older pickers. */
static inline void piano_selector_publish(volatile void *page, const struct piano_sel_in *in,
                                          const struct piano_sel_out *out, int wrote)
{
    struct stage0_record h;
    stage0_record_zero(&h);
    unsigned once = 0, def = 0;
    h.flags = STAGE0_HF_HAVE_ANDROID;
    h.keys = (in->key_up ? STAGE0_KEY_VOL_UP : 0) | (in->key_down ? STAGE0_KEY_VOL_DOWN : 0);
    if (in->flag_ok && !piano_bootflag_decode(in->flag, &once, &def)) {
        h.request_target = once;
        if (out->write_flag)
            h.flags |= wrote ? STAGE0_HF_REQ_CLEARED : STAGE0_HF_REQ_CLEAR_ERR;
        if (once || def == PIANO_DEF_F_UBUNTU || h.keys)
            h.target = out->target == PIANO_TARGET_UBUNTU ? STAGE0_ID_LINUX : STAGE0_ID_MACOS;
        else if (out->target == PIANO_TARGET_ANDROID_MENU)
            h.target = STAGE0_ID_ANDROID;   /* a preference (no request): PianoChoose keeps the countdown */
    }
    stage0_handoff_write(page, &h);
}
#endif
