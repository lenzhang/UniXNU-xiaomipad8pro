/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_POGO_SM8750_BACKEND_H
#define PIANO_POGO_SM8750_BACKEND_H

#include "pogo_uefi_kb.h"

struct pogo_sm8750_platform {
    /* Ordered 32-bit device accesses. Supply a monotonic microsecond timer. */
    uint32_t (*read32)(void *context, uintptr_t address);
    void (*write32)(void *context, uintptr_t address, uint32_t value);
    uint64_t (*now_us)(void *context);
    bool (*stall_us)(void *context, unsigned us);

    /* Claim exclusive SE6/TLMM ownership with both MCU rails initially off.
     * Hold the QUP1 wrapper/SE6 clocks, with the supplied rate at SE CLK_SEL 0.
     * A failed claim leaves no ownership or changed votes/references. */
    bool (*claim)(void *context);
    /* Vote L11B/vddio (1.8 V), then L14B/dvdd (3296 mV).
     * Restore votes in reverse order, even after partial enable failure. */
    bool (*enable_rails)(void *context);
    bool (*restore_rails)(void *context);
    /* Drop only this claim's clock references and release ownership. */
    bool (*release)(void *context);
};

enum pogo_sm8750_state {
    POGO_SM8750_OFF, POGO_SM8750_PREPARING, POGO_SM8750_READY,
    POGO_SM8750_UNAVAILABLE, POGO_SM8750_STOPPED, POGO_SM8750_STOP_FAILED
};

/* What a stop could not verify, one bit per term. Soft terms only say the
 * SE6 engine or gpio97 latch state was unprovable. A hard term says that a
 * containment step did not read back: a rail, a clock or a pin setting can
 * be left as the menu had it. Neither stops a start: every OS resets the
 * MCU, votes the rails and sets the pins itself. The stop ends STOPPED
 * (degraded); after a hard term the session is not prepared again.
 * STOP_FAILED (sticky, holds the start) is left for one case, all three of:
 * SE6 still runs a command, its clocks stayed on and the pads stayed on
 * SE6 (POGO_STOP_HARD_PINS). Then it really drives SDA/SCL. */
enum pogo_sm8750_stop_terms {
    POGO_STOP_SOFT_BROKEN = 1u << 0,    /* runtime transfer error latched */
    POGO_STOP_SOFT_M_ACTIVE = 1u << 1,  /* M/S sequencer active at release */
    POGO_STOP_SOFT_RX_WORDS = 1u << 2,  /* RX FIFO residue at release */
    POGO_STOP_SOFT_TX_WORDS = 1u << 3,  /* TX FIFO residue at release */
    POGO_STOP_SOFT_IOS_LOW = 1u << 4,   /* SDA/SCL not high at release */
    POGO_STOP_SOFT_CMD_OWNED = 1u << 5, /* a command was still owned */
    POGO_STOP_SOFT_BUS_HELD = 1u << 6,  /* recovery could not release the bus */
    POGO_STOP_SOFT_M_IRQ = 1u << 7,     /* M_IRQ status after W1C */
    POGO_STOP_SOFT_SE_RESTORE = 1u << 8,   /* SE config read-back mismatch */
    POGO_STOP_SOFT_IRQ_LATCH = 1u << 9,    /* gpio97 latch set after W1C */
    POGO_STOP_HARD_IRQ_CFG = 1u << 16,  /* gpio97 INTR_CFG write-back */
    POGO_STOP_HARD_SLEEP = 1u << 17,    /* SLEEP output read-back */
    POGO_STOP_HARD_RESET = 1u << 18,    /* RESET output read-back */
    POGO_STOP_HARD_SETTLE = 1u << 19,   /* reset settle stall */
    POGO_STOP_HARD_RAILS = 1u << 20,    /* RPMh votes or handle */
    POGO_STOP_HARD_PINS = 1u << 21,     /* shared pin CTL restore */
    POGO_STOP_HARD_CLOCKS = 1u << 22,   /* clock references or ownership */
    POGO_STOP_HARD_SEALED = 1u << 23,   /* sealed after ExitBootServices */
    POGO_STOP_HARD = 0xffu << 16
};

struct pogo_sm8750_backend {
    struct pogo_uefi_kb keyboard;
    const struct pogo_sm8750_platform *platform;
    void *context;
    const uint8_t *image;
    enum pogo_sm8750_state state;
    uint64_t phase_since, poll_since;
    unsigned phase, delay_us, tx_depth, rx_depth;
    uint32_t source_hz, code_bytes, code_sum, code_offset;
    uint32_t se_saved[19], pin_saved[6], irq_saved;
    uint32_t stop_terms;
    unsigned se_count, pins_changed;
    bool claimed, rails_attempted, irq_changed, irq_armed;
    bool poll_budget, command_owned, bus_held, broken, sealed;
    bool degraded;
    enum pogo_sm8750_state prepared; /* How far the preparation got: PREPARING, READY or UNAVAILABLE. A stop keeps it. */
    uint64_t prepared_us;            /* When it was READY or UNAVAILABLE. */
    uint64_t cover_us;               /* When a cover had first reported itself attached, 0 if none did. A stop keeps it. */
};

/* Zero-init each session. Passing a platform is the explicit board opt-in.
 * Validate the caller's pinned stock RAM image before touching hardware.
 * Keep the platform, context and image live through preparation and stop.
 * Serialize all calls at TPL_APPLICATION. No callback may reenter. */
bool pogo_sm8750_begin(struct pogo_sm8750_backend *b, const struct pogo_sm8750_platform *platform,
                       void *context, uint32_t source_hz, const uint8_t *image, size_t image_bytes);
/* Advance one operation. Waits between ROM operations are deadlines with no
 * upper limit, so the picker takes a step in each pass of its loop and the
 * preparation costs no time before the menu. On UNAVAILABLE call stop before
 * handing off, even after partial preparation. */
enum pogo_sm8750_state pogo_sm8750_step(struct pogo_sm8750_backend *b);
/* Microseconds until the next step can do something, at most limit_us. */
unsigned pogo_sm8750_delay(struct pogo_sm8750_backend *b, unsigned limit_us);

/* Hall is active-low lid on GPIO80. Attachment comes from WN8030 vendor
 * reports and is available in keyboard.attached once the core is running. */
bool pogo_sm8750_lid_closed(struct pogo_sm8750_backend *b, bool *closed);
struct pogo_uefi_kb *pogo_sm8750_keyboard(struct pogo_sm8750_backend *b);

/* Retire any stage before invoking a loader. A stop that missed
 * verification or containment terms ends STOPPED with degraded set (terms in
 * stop_terms). STOP_FAILED is sticky and means that SE6 still drives the bus
 * (enum pogo_sm8750_stop_terms). EBS only seals and checks the result. It never calls the platform. */
bool pogo_sm8750_stop(struct pogo_sm8750_backend *b);
bool pogo_sm8750_exit_boot_services(struct pogo_sm8750_backend *b);

#endif
