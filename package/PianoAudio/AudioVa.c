/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The VA macro's DMIC path: see AudioVa.h. */
#include "AudioVa.h"

static uint32_t rd(const AudioVaIo *io, uint32_t off) {return io->read(io->ctx, off);}
static void wr(const AudioVaIo *io, uint32_t off, uint32_t v) {io->write(io->ctx, off, v);}
static void field(const AudioVaIo *io, uint32_t off, uint32_t mask, uint32_t value) {wr(io, off, (rd(io, off) & ~mask) | (value & mask));}

uint8_t audio_va_gain_register(unsigned gain)
{
    if (gain > AUDIO_VA_GAIN_MAX) gain = AUDIO_VA_GAIN_MAX;
    return (uint8_t)((int)gain - 84);
}

unsigned audio_va_gain_pick(unsigned boot_gain, unsigned request)
{
    if (request >= 1u && request <= AUDIO_VA_GAIN_MAX) return request;
    return boot_gain >= 1u && boot_gain <= AUDIO_VA_GAIN_MAX ? boot_gain : AUDIO_VA_GAIN_DEFAULT;
}

static void clock_off(const AudioVaIo *io)
{
    field(io, VA_MCLK_CONTROL, 1u, 0);
    field(io, VA_FS_CNT_CONTROL, 1u, 0);
    field(io, VA_TOP_CFG0, 1u << 1, 0);
}

static const uint32_t kPairCtl[] = {VA_DMIC01_CTL, VA_DMIC23_CTL, VA_DMIC45_CTL, VA_DMIC67_CTL};

unsigned audio_va_pair_mask(int route)
{
    return audio_mic_route_valid(route) ? (1u << 1) | (1u << (audio_mic_dec0(route) / 2)) : 0;
}

static void readback(const AudioVaIo *io, AudioVaReadback *rb)
{
    rb->mclk = rd(io, VA_MCLK_CONTROL);
    rb->fs_count = rd(io, VA_FS_CNT_CONTROL);
    rb->fs_broadcast = rd(io, VA_TOP_CFG0);
    rb->mux[0] = rd(io, VA_ADC_MUX0_CFG0);
    rb->mux[1] = rd(io, VA_ADC_MUX1_CFG0);
    rb->src[0] = rd(io, VA_ADC_MUX0_CFG1);
    rb->src[1] = rd(io, VA_ADC_MUX1_CFG1);
    for (unsigned d = 0; d < 2; ++d) {
        rb->tx[d] = rd(io, VA_TX_CTL(d));
        rb->cfg[d] = rd(io, VA_TX_CFG0(d));
    }
    for (unsigned p = 0; p < 4; ++p) rb->ctl[p] = rd(io, kPairCtl[p]);
}

enum {VaIdle, VaBegin, VaHpfRequest, VaHpfClear, VaUngate, VaFinish};

static int wait_until(const AudioVaIo *io, AudioVaTransition *t, unsigned phase, unsigned delay)
{
    t->phase = phase;
    /* Stamp after the last write in the phase and round up the sampled clock. */
    t->ready_us = io->clock_us(io->ctx) + 1u + delay;
    return AudioVaPending;
}

static void clear_hpf_request(const AudioVaIo *io, AudioVaTransition *t)
{
    for (unsigned d = 0; d < 2; ++d)
        if (t->hpf_mask >> d & 1u) field(io, VA_TX_GATE(d), 1u << 1, 0);
    t->hpf_mask = 0;
}

static int begin_on(const AudioVaIo *io, AudioVaTransition *t)
{
    const uint32_t mux0 = (audio_mic_dec0(t->route) + 1u) << 4;
    /* MCLK, FS counter (enabled and cleared, then enabled), FS broadcast. */
    field(io, VA_MCLK_CONTROL, 1u, 1u);
    if (!(rd(io, VA_MCLK_CONTROL) & 1u)) {clock_off(io); return -1;}
    field(io, VA_FS_CNT_CONTROL, 3u, 3u);
    field(io, VA_FS_CNT_CONTROL, 3u, 1u);
    field(io, VA_TOP_CFG0, 1u << 1, 1u << 1);
    for (unsigned d = 0; d < 2; ++d) field(io, VA_TX_CTL(d), 0xfu, VA_RATE_48K);
    field(io, VA_ADC_MUX0_CFG1, 1u, 0);
    field(io, VA_ADC_MUX1_CFG1, 1u, 0);
    field(io, VA_ADC_MUX0_CFG0, 0xf0u, mux0);
    field(io, VA_ADC_MUX1_CFG0, 0xf0u, 0x30);
    for (unsigned d = 0; d < 2; ++d) {
        field(io, VA_TX_CFG0(d), 1u << 7, 1u << 7);
        wr(io, VA_TX_VOL(d), t->gain);
        field(io, VA_TX_CFG0(d), 3u << 1, 0);
    }
    for (unsigned d = 0; d < 2; ++d) {
        field(io, VA_TX_CTL(d), 1u << 5, 1u << 5);
        field(io, VA_TX_GATE(d), 1u, 0);
    }
    return wait_until(io, t, VaHpfRequest, 1000);
}

static int finish_on(const AudioVaIo *io, AudioVaTransition *t, AudioVaReadback *rb)
{
    const unsigned pairs = audio_va_pair_mask(t->route);
    const uint32_t mux0 = (audio_mic_dec0(t->route) + 1u) << 4;
    for (unsigned d = 0; d < 2; ++d) wr(io, VA_TX_VOL(d), t->gain);
    field(io, VA_DMIC_CFG, 1u << 7, 0);
    const uint32_t ctl = VA_DMIC_DIV4 << 1 | 1u;
    for (unsigned p = 0; p < 4; ++p)
        if (pairs & (1u << p)) field(io, kPairCtl[p], 0xfu, ctl);
    for (unsigned d = 0; d < 2; ++d) field(io, VA_TX_CTL(d), 1u << 4, 0);

    readback(io, rb);
    int ok = (rb->mux[0] & 0xf0u) == mux0 && (rb->mux[1] & 0xf0u) == 0x30;
    for (unsigned d = 0; d < 2; ++d)
        ok &= !(rb->src[d] & 1u) && (rb->tx[d] & 0x3fu) == (0x20 | VA_RATE_48K) &&
              (rb->cfg[d] & 0x80u);
    for (unsigned p = 0; p < 4; ++p)
        if (pairs & (1u << p)) ok &= (rb->ctl[p] & 0xfu) == ctl;
    t->phase = VaIdle;
    t->ready_us = 0;
    if (ok) return 0;
    AudioVaReadback stopped;
    return audio_va_off(io, t, &stopped) ? -3 : -2;
}

int audio_va_on(const AudioVaIo *io, AudioVaTransition *t, unsigned gain, int route, AudioVaReadback *rb)
{
    if (t->phase == VaIdle) {
        /* No register yet: the caller maps the pages and claims the pins in
         * this call, and that is a step of its own on the owner thread. */
        if (!audio_va_pair_mask(route)) return -1;
        *t = (AudioVaTransition){.route = route, .gain = audio_va_gain_register(gain)};
        t->phase = VaBegin;
        t->ready_us = io->clock_us(io->ctx);
        return AudioVaPending;
    }
    if (io->clock_us(io->ctx) < t->ready_us) return AudioVaPending;
    switch (t->phase) {
    case VaBegin: {
        const int r = begin_on(io, t);
        if (r < 0) t->phase = VaIdle;
        return r;
    }
    case VaHpfRequest:
        for (unsigned d = 0; d < 2; ++d) {
            if ((rd(io, VA_TX_CFG0(d)) >> 5 & 3u) == VA_HPF_150HZ) continue;
            field(io, VA_TX_CFG0(d), 3u << 5, VA_HPF_150HZ << 5);
            field(io, VA_TX_GATE(d), 1u << 1, 1u << 1);
            t->hpf_mask |= 1u << d;
        }
        return wait_until(io, t, t->hpf_mask ? VaHpfClear : VaUngate, 1000);
    case VaHpfClear:
        clear_hpf_request(io, t);
        return wait_until(io, t, VaUngate, 1000);
    case VaUngate:
        for (unsigned d = 0; d < 2; ++d) field(io, VA_TX_GATE(d), 1u, 1u);
        return wait_until(io, t, VaFinish, 6000);
    case VaFinish:
        return finish_on(io, t, rb);
    default:
        return -1;
    }
}

int audio_va_off(const AudioVaIo *io, AudioVaTransition *t, AudioVaReadback *rb)
{
    const unsigned pairs = audio_va_pair_mask(t->route);
    if (!pairs) return -1;
    if (t->phase == VaBegin) {   /* stopped before the first register */
        t->phase = VaIdle;
        *rb = (AudioVaReadback){0};
        return 0;
    }
    /* A stop during the change pulse still owes the minimum pulse width. */
    if (t->hpf_mask && io->clock_us(io->ctx) < t->ready_us) return AudioVaPending;
    clear_hpf_request(io, t);
    t->phase = VaIdle;
    t->ready_us = 0;
    for (unsigned d = 0; d < 2; ++d) field(io, VA_TX_CTL(d), 1u << 4, 1u << 4);
    for (unsigned p = 0; p < 4; ++p) {
        if (!(pairs & (1u << p))) continue;
        field(io, kPairCtl[p], 1u, 0);
        field(io, kPairCtl[p], 0xeu, 0);
    }
    for (unsigned d = 0; d < 2; ++d) field(io, VA_TX_CTL(d), 1u << 5, 0);
    field(io, VA_ADC_MUX0_CFG0, 0xf0u, 0);
    field(io, VA_ADC_MUX1_CFG0, 0xf0u, 0);
    readback(io, rb);
    int ok = !((rb->mux[0] | rb->mux[1]) & 0xf0u);
    for (unsigned d = 0; d < 2; ++d) ok &= (rb->tx[d] & 0x30u) == 0x10u;
    for (unsigned p = 0; p < 4; ++p)
        if (pairs & (1u << p)) ok &= !(rb->ctl[p] & 0xfu);
    clock_off(io);
    return ok ? 0 : -1;
}

unsigned audio_va_pins(int route, AudioVaPin pins[AUDIO_VA_PINS])
{
    static const unsigned clock_gpio[] = {6, 8, 12, 17};
    const unsigned mask = audio_va_pair_mask(route);
    unsigned count = 0;
    for (unsigned p = 0; p < 4; ++p) {
        if (!(mask & (1u << p))) continue;
        /* Function 1, 4 mA, no pull, with output enable on the clock. */
        pins[count++] = (AudioVaPin){clock_gpio[p], 0x244, 1};
        pins[count++] = (AudioVaPin){clock_gpio[p] + 1, 0x044, 0};
    }
    return count;
}

unsigned audio_va_pin_apply(const AudioVaPinIo *io, const AudioVaPin *pins, AudioVaPinState *state, unsigned count)
{
    unsigned errors = 0;
    for (unsigned i = 0; i < count; ++i) {
        state[i].old_cfg = io->read(io->ctx, i, 0);
        state[i].old_value = io->read(io->ctx, i, 4);
        if (pins[i].drive) io->write(io->ctx, i, 4, 2);
        io->write(io->ctx, i, 0, pins[i].cfg);
        state[i].cfg = io->read(io->ctx, i, 0);
        state[i].value = io->read(io->ctx, i, 4);
        errors += (state[i].cfg & 0x3ffu) != pins[i].cfg || (pins[i].drive && !(state[i].value & 2u));
    }
    return errors;
}

unsigned audio_va_pin_restore(const AudioVaPinIo *io, AudioVaPinState *state, unsigned count)
{
    unsigned errors = 0;
    for (unsigned i = 0; i < count; ++i) {
        io->write(io->ctx, i, 4, state[i].old_value & 2u);
        io->write(io->ctx, i, 0, state[i].old_cfg);
        state[i].cfg = io->read(io->ctx, i, 0);
        state[i].value = io->read(io->ctx, i, 4);
        errors += state[i].cfg != state[i].old_cfg || ((state[i].value ^ state[i].old_value) & 2u) != 0;
    }
    return errors;
}
