/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Leo Zhang. */
/* gf_message.h as a library, for run_gfpia.py to call: the very functions fp-gfpia uses. */
#include "../gf_message.h"

struct gf_request frame(uint8_t *m, uint32_t target, uint32_t command, uint32_t length, uint32_t count, uint64_t ms)
{
    return gf_frame(m, target, command, length, count, ms);
}
void detect(uint8_t *m, unsigned left) { gf_detect(m, left); }
struct gf_config config(const uint8_t *m) { return gf_config(m); }
void init(uint8_t *m, bool level) { gf_init(m, level); }
void model_part(uint8_t *m, int kind, const uint8_t *data, unsigned part) { gf_model_part(m, kind, data, part); }
void update_config(uint8_t *m, uint8_t update) { gf_update_config(m, update); }
void irq(uint8_t *m) { gf_irq(m); }
struct gf_irq_answer irq_answer(const uint8_t *m) { return gf_irq_answer(m); }
size_t room(size_t length) { return GF_ROOM(length); }
