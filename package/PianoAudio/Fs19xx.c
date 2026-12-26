/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "Fs19xx.h"

#define FSM_HEADER 28u
#define FSM_SIZE_AT 22u
#define FSM_CRC_AT 24u
#define FSM_COUNT_AT 26u
#define FSM_BLOCK_HEAD 40u
#define FSM_BLOCK_VERSION_AT 0u
#define FSM_BLOCK_LISTS_AT 26u
#define FSM_BLOCK_ADDRESS_AT 30u
#define FSM_BLOCK_TYPE_AT 32u
#define FSM_DESC_BLOCK 0u
#define FSM_LIST_SPEAKER 1u
#define FSM_LIST_COMMON 2u
#define FSM_LIST_SCENES 3u
#define UNIT_SPECIAL 0xfu
#define UNIT_DELAY 1u
#define UNIT_WAIT 2u
#define DELAY_CAP_MS 100u
#define WAIT_TRIES 35u
#define PROBE_POLLS 20u                /* DEVID, then REVID: a poll every 5 ms while it fails, this many at most (100 ms) */
#define PROBE_POLL_US 5000u
#define BUS_RETRIES 3u                 /* a preset read or write that fails on the bus: its first try, then this many more, 10 ms apart */
#define BUS_RETRY_US 10000u

static uint16_t le16(const uint8_t *p) {return (uint16_t)(p[0] | p[1] << 8);}

unsigned fs19xx_gain_clamp(unsigned requested) {return requested > FS19XX_GAIN_HARD_LIMIT ? FS19XX_GAIN_HARD_LIMIT : requested;}
int fs19xx_gain_db10(unsigned gain) {return gain > 255 ? 0 : -((int)(255 - gain) * 375 + 50) / 100;}

const char *fs19xx_status_bit(unsigned bit)
{
    static const char *const names[16] = {"BOVDS", "PLLS", "OTPDS", "OVDS", "UVDS", "OCDS", "CLKS", 0, "OTWDS", "BOPS", "BOLDS", "INDS",
                                          0, 0, "VDDPS", 0};
    return bit < 16 ? names[bit] : 0;
}

void fs19xx_init_amp(Fs19xx *a, const Fs19xxBus *bus, uint8_t address)
{
    for (unsigned i = 0; i < sizeof *a; ++i) ((uint8_t *)a)[i] = 0;
    a->bus = bus; a->address = address; a->state = Fs19xxAbsent; a->muted = 1;
}

static void sleep_us(Fs19xx *a, uint32_t us) {if (a->bus->sleep_us) a->bus->sleep_us(a->bus->context, us);}

int fs19xx_read(Fs19xx *a, uint8_t reg, uint16_t *value)
{
    uint8_t in[2] = {0, 0};
    a->reads++;
    if (a->bus->transfer(a->bus->context, a->address, &reg, 1, in, 2)) {a->bus_errors++; a->last_error = Fs19xxErrBus; return Fs19xxErrBus;}
    *value = (uint16_t)(in[0] << 8 | in[1]);
    return Fs19xxOk;
}

static int send_write(Fs19xx *a, uint8_t reg, uint16_t value)
{
    const uint8_t out[3] = {reg, (uint8_t)(value >> 8), (uint8_t)value};
    a->writes++;
    const int r = a->bus->transfer(a->bus->context, a->address, out, 3, 0, 0);
    if (r) {a->bus_errors++; a->last_error = Fs19xxErrBus;}
    return r;
}

int fs19xx_write(Fs19xx *a, uint8_t reg, uint16_t value)
{
    return send_write(a, reg, value) ? Fs19xxErrBus : Fs19xxOk;
}

/* Check the programmed fields. OTPACC is a key port, I2CR self-clears,
 * and unknown preset commands have no documented read-back contract. */
static uint16_t verify_mask(uint8_t reg)
{
    switch (reg) {
    case FS19XX_REG_PWRCTRL: return FS19XX_PWRCTRL_PWDN;
    case FS19XX_REG_TSCTRL: return FS19XX_TSCTRL_TSEN;
    case FS19XX_REG_SYSCTRL:
    case FS19XX_REG_DACCTRL:
    case FS19XX_REG_VOLCTRL:
    case FS19XX_REG_I2SCTRL:
    case FS19XX_REG_SPKCOEF:
    case FS19XX_REG_PLLCTRL1:
    case FS19XX_REG_PLLCTRL2:
    case FS19XX_REG_PLLCTRL3:
    case 0x19: case 0x1a: case 0x1c: case 0xbd: case 0xbe: /* preset and TDM routing */
        return 0xffffu;
    default: return 0;
    }
}

static int compare_write(Fs19xx *a, uint16_t got, uint16_t value, uint16_t mask)
{
    if (!((got ^ value) & mask)) return Fs19xxOk;
    ++a->mismatches;
    return a->last_error = Fs19xxErrBus;
}

int fs19xx_write_step(Fs19xx *a, uint8_t reg, uint16_t value)
{
    if (!a->verifying) {
        const int r = fs19xx_write(a, reg, value);
        if (r || !verify_mask(reg)) return r;
        a->verifying = reg;
        return Fs19xxVerify;
    }
    uint16_t got;
    if (fs19xx_read(a, reg, &got)) return Fs19xxErrBus;   /* retry only the read */
    a->verifying = 0;
    return compare_write(a, got, value, verify_mask(reg));   /* mismatch retries the write */
}

/* The boot path's bounded retry. An amplifier's I2C interface flaps while it comes out of reset and while its preset moves it: a
 * transfer gets no acknowledge (or finds the line held low) and the next one, a few milliseconds later, is answered. Level 5 took the
 * first such error as final on its REVID read and on every read and write of the preset (pad2, 7 of 19 boots 2026-12-08..10: one
 * REVID read judged an amplifier that had answered DEVID absent, six preset writes "configuring an amplifier failed"), while DEVID's
 * poll and level 6's status read already took one. These operations have a budget each:
 *
 * A poll of one register (DEVID and REVID alike): every PROBE_POLL_US while it fails, PROBE_POLLS times at most. The poll's own
 * result: 0, or the error of the last one. */
static int poll_register(Fs19xx *a, uint8_t reg, uint16_t *value)
{
    int r = Fs19xxErrBus;
    for (unsigned i = 0; i < PROBE_POLLS && r; ++i) {
        r = fs19xx_read(a, reg, value);
        if (r) sleep_us(a, PROBE_POLL_US);
    }
    return r;
}

/* ---- the owner's note line. Every retry taken is one line through Fs19xxBus note: the bus error line of the owner stops after its
 * first few errors of a boot, so without this a retry that is answered on the next try (pad2's 11:17 shape, after a boot's earlier
 * errors) leaves no trace. A step (a configure, or each of the read-back's readings) passes its first RETRY_NOTES lines, then one
 * closing line: a bus that fails every transfer cannot flood the log. The read-back's own worst case is 18 lines per reading, under
 * the cap. */
#define RETRY_NOTES 32u

/* What a retried transfer belongs to, in the note line. */
enum {StepPreset = 0, StepReadBack, StepAgain, StepReadBackAgain, StepDown};
static const char *const kStep[] = {"the preset", "the status read-back", "the configure again", "the second status read-back",
                                    "the power down"};

static void note_step(Fs19xx *a, uint8_t step) {a->step = step; a->notes = 0;}

/* Text into a fixed line, as fs19xx_status_names builds its names (the core has no libc): a string, then an unsigned in decimal, or
 * in hexadecimal with its 0x and at least two digits. The line is terminated and never longer than its buffer. */
struct Text {char *line; unsigned size, n;};

static void put_text(struct Text *t, const char *s)
{
    for (; *s; ++s) if (t->n + 1 < t->size) t->line[t->n++] = *s;
    t->line[t->n] = 0;
}

static void put_unsigned(struct Text *t, uint32_t v, unsigned base, unsigned width)
{
    if (base == 16) put_text(t, "0x");
    char digits[10];
    unsigned k = 0;
    do {const unsigned d = v % base; digits[k++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); v /= base;} while (v);
    for (; k < width && k < sizeof digits; ++k) digits[k] = '0';
    char one[2] = {0, 0};
    while (k) {one[0] = digits[--k]; put_text(t, one);}
}

/* A line of the note buffer: under NOTE_LINE bytes with its terminator, so under Fs19xxBus note's 200. */
#define NOTE_LINE 160u
#define put_decimal(t, v) put_unsigned((t), (v), 10u, 1u)
#define put_hex(t, v) put_unsigned((t), (v), 16u, 2u)

/* A transfer that got no acknowledge and is taken again: the address, the register, the try (of BUS_RETRIES) and the step. */
static void note_retry(Fs19xx *a, uint8_t reg, int write, int mismatch, unsigned retry)
{
    a->retries++;
    if (!a->bus->note || a->quiet || a->notes > RETRY_NOTES) return;
    char line[NOTE_LINE];
    struct Text t = {line, NOTE_LINE, 0};
    if (a->notes == RETRY_NOTES) {
        a->notes++;
        put_text(&t, "retry: "); put_hex(&t, a->address);
        put_text(&t, ": "); put_decimal(&t, RETRY_NOTES); put_text(&t, " retries of this step logged: no more until the next step");
    } else {
        a->notes++;
        put_text(&t, "retry: "); put_hex(&t, a->address);
        put_text(&t, write ? " write" : " read"); put_text(&t, " of register "); put_hex(&t, reg);
        put_text(&t, mismatch ? " read-back differs: taken again in " : " unanswered: taken again in "); put_decimal(&t, BUS_RETRY_US / 1000u);
        put_text(&t, " ms (try "); put_decimal(&t, retry); put_text(&t, " of "); put_decimal(&t, BUS_RETRIES);
        put_text(&t, ", "); put_text(&t, kStep[a->step]); put_text(&t, ")");
    }
    a->bus->note(a->bus->context, line);
}

/* The read-back's budget spent: the second attempt that follows. */
static void note_spent(Fs19xx *a)
{
    if (!a->bus->note || a->quiet) return;
    char line[NOTE_LINE];
    struct Text t = {line, NOTE_LINE, 0};
    put_text(&t, "retry: "); put_hex(&t, a->address);
    put_text(&t, ": the status read-back spent its budget: reset line "); put_decimal(&t, FS19XX_RESET_HOLD_US / 1000u);
    put_text(&t, " ms, probe, configure again");
    a->bus->note(a->bus->context, line);
}

/* A read or a write of the preset, or of a power down (the live path's single transfers are retried by AudioAmps.c): its first try, then while it fails at
 * most BUS_RETRIES more, BUS_RETRY_US apart. Every try is one transfer of the owner's bus (which checks the lines and frees a held
 * one before each) and is counted like any other: reads or writes, and bus_errors for a failed one. The one exit with a result is the
 * transfer's own: 0 when it was answered, or its error once the budget is spent, which the caller takes exactly as it took a single
 * failure before (Fs19xxErrBus: the configure stops and the amplifier is shut down). An amplifier that stays silent is not rescued.
 * A retried write sends the same bytes: the value is computed once, before the first try. Each retry is one note line. */
static int retried_read(Fs19xx *a, uint8_t reg, uint16_t *value)
{
    int r;
    for (unsigned retry = 0; ; ++retry) {
        r = fs19xx_read(a, reg, value);
        if (!r || retry == BUS_RETRIES) return r;
        note_retry(a, reg, 0, 0, retry + 1);
        sleep_us(a, BUS_RETRY_US);
    }
}

static int write_field(Fs19xx *a, uint8_t reg, uint16_t value, uint16_t mask)
{
    int r;
    for (unsigned retry = 0; ; ++retry) {
        r = fs19xx_write(a, reg, value);
        const int verify = !r && mask;
        if (verify) {
            uint16_t got;
            if (retried_read(a, reg, &got)) return Fs19xxErrBus;
            r = compare_write(a, got, value, mask);
        }
        if (!r || retry == BUS_RETRIES) return r;
        note_retry(a, reg, 1, verify, retry + 1);
        sleep_us(a, BUS_RETRY_US);
    }
}

static int retried_write(Fs19xx *a, uint8_t reg, uint16_t value)
{
    return write_field(a, reg, value, verify_mask(reg));
}

int fs19xx_probe(Fs19xx *a)
{
    const uint32_t before = a->bus_errors;
    uint16_t id = 0, rev = 0;
    if (poll_register(a, FS19XX_REG_DEVID, &id)) {a->state = Fs19xxAbsent; return a->last_error = Fs19xxErrTimeout;}
    a->expected_errors += a->bus_errors - before;
    a->devid = id;
    if (id >> 8 != FS19XX_DEVID_FAMILY) {a->state = Fs19xxAbsent; return a->last_error = Fs19xxErrId;}
    if (poll_register(a, FS19XX_REG_REVID, &rev)) {a->state = Fs19xxAbsent; return Fs19xxErrBus;}
    a->revid = rev & 0xffu;
    a->state = Fs19xxIdentified;
    return Fs19xxOk;
}

/* ------------------------------------------------------------------------------------------------- the preset container */
uint16_t fsm_crc16(const uint8_t *data, uint32_t length)
{
    uint16_t crc = 0;
    for (uint32_t i = 0; i < length; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) crc = crc & 1u ? (uint16_t)(crc >> 1 ^ 0xa001u) : (uint16_t)(crc >> 1);
    }
    return crc;
}

int fsm_check(const uint8_t *data, uint32_t size, uint32_t *descriptors)
{
    if (!data || size < FSM_HEADER) return FsmShort;
    if (le16(data + FSM_SIZE_AT) != size) return FsmBadSize;
    if (fsm_crc16(data + FSM_COUNT_AT, size - FSM_COUNT_AT) != le16(data + FSM_CRC_AT)) return FsmBadCrc;
    const uint32_t n = le16(data + FSM_COUNT_AT);
    if (FSM_HEADER + 4u * n > size) return FsmBadIndex;
    if (descriptors) *descriptors = n;
    return FsmOk;
}

/* A list of `type` in a block (room: the bytes from the block to the end of the file): its count and first unit, unit bytes each. */
static int block_list(const uint8_t *block, uint32_t room, uint16_t type, uint32_t unit, const uint8_t **list, uint32_t *count)
{
    const uint32_t n = le16(block + FSM_BLOCK_LISTS_AT);
    if (FSM_BLOCK_HEAD + 4u * n > room) return FsmBadList;
    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t *e = block + FSM_BLOCK_HEAD + 4u * i;
        if (le16(e + 2) != type) continue;
        const uint32_t at = FSM_BLOCK_HEAD + le16(e);
        if (at + 2u > room) return FsmBadList;
        const uint32_t c = le16(block + at);
        if (at + 2u + c * unit > room) return FsmBadList;
        *list = block + at + 2u;
        *count = c;
        return FsmOk;
    }
    *list = 0; *count = 0;
    return FsmOk;   /* absent: an empty list */
}

int fsm_find(const uint8_t *data, uint32_t size, uint8_t address, uint16_t devid, Fs19xxPreset *out)
{
    uint32_t n = 0;
    int r = fsm_check(data, size, &n);
    if (r) return r;
    for (unsigned i = 0; i < sizeof *out; ++i) ((uint8_t *)out)[i] = 0;
    const uint8_t *block = 0;
    for (uint32_t i = 0; i < n && !block; ++i) {
        const uint32_t at = le16(data + FSM_HEADER + 4u * i);
        if (le16(data + FSM_HEADER + 4u * i + 2u) != FSM_DESC_BLOCK || at + FSM_BLOCK_HEAD > size) continue;
        if (le16(data + at + FSM_BLOCK_ADDRESS_AT) == address) block = data + at;
    }
    if (!block) return FsmNoBlock;
    const uint32_t room = (uint32_t)(data + size - block);
    out->version = le16(block + FSM_BLOCK_VERSION_AT);
    out->type = le16(block + FSM_BLOCK_TYPE_AT);
    if (!(out->version & 0x8000u)) return FsmInvalid;
    if (out->type >> 8 != devid >> 8) return FsmWrongDevice;
    const uint8_t *list;
    uint32_t count;
    if ((r = block_list(block, room, FSM_LIST_SPEAKER, 2, &list, &count))) return r;
    if (list && count > 1) out->tcoef = le16(list + 2);
    if ((r = block_list(block, room, FSM_LIST_COMMON, 4, &out->common, &out->common_count))) return r;
    if ((r = block_list(block, room, FSM_LIST_SCENES, 6, &out->scenes, &out->scene_count))) return r;
    return FsmOk;
}

const char *fsm_error(int error)
{
    switch (error) {
    case FsmOk: return "ok";
    case FsmShort: return "shorter than its header";
    case FsmBadSize: return "size field differs from the file's size";
    case FsmBadCrc: return "CRC16 mismatch";
    case FsmBadIndex: return "descriptors past the end";
    case FsmNoBlock: return "no block for this address";
    case FsmInvalid: return "block not marked valid";
    case FsmWrongDevice: return "block for another device type";
    case FsmBadList: return "list past the end";
    default: return "?";
    }
}

/* --------------------------------------------------------------------------------------------------- units and the filter */
uint16_t fs19xx_filter(uint8_t reg, uint16_t value, int *changed)
{
    uint16_t v = value;
    if (reg == FS19XX_REG_PWRCTRL) v |= FS19XX_PWRCTRL_PWDN;
    else if (reg == FS19XX_REG_DACCTRL) v |= FS19XX_DACCTRL_MUTE_BIT;
    else if (reg == FS19XX_REG_VOLCTRL && (unsigned)(v >> 8) > FS19XX_GAIN_CAP) v = (uint16_t)(FS19XX_GAIN_CAP << 8 | (v & 0xffu));
    if (changed) *changed = v != value;
    return v;
}

static uint16_t field_mask(unsigned first, unsigned width_minus_1)
{
    unsigned last = first + width_minus_1;
    if (last > 15) last = 15;
    return (uint16_t)((0xffffu >> (15 - last)) & (0xffffu << first));
}

int fs19xx_unit(Fs19xx *a, uint16_t unit, uint16_t value)
{
    const uint8_t reg = (uint8_t)unit;
    const unsigned first = (unit >> 8) & 0xfu, width = (unit >> 12) & 0xfu;
    if (first == UNIT_SPECIAL && width) {
        if (width == UNIT_DELAY) {
            uint32_t ms = value;
            if (ms > DELAY_CAP_MS) {ms = DELAY_CAP_MS; a->filtered++;}
            sleep_us(a, ms * 1000u);
            return Fs19xxOk;
        }
        if (width == UNIT_WAIT) {
            const unsigned at = (value >> 8) & 0xfu;
            const uint16_t mask = field_mask(0, (value >> 12) & 0xfu);
            for (unsigned i = 0; i < WAIT_TRIES; ++i) {
                uint16_t v;
                sleep_us(a, 1000);
                if (retried_read(a, reg, &v)) return Fs19xxErrBus;
                if (((v >> at) & mask) == (value & 0xffu)) return Fs19xxOk;
            }
            a->waits_missed++;
            return Fs19xxOk;
        }
        a->skipped++;
        return Fs19xxOk;
    }
    uint16_t v = value, check = verify_mask(reg);
    if (!(first == 0 && width == 15)) {
        const uint16_t mask = field_mask(first, width);
        check &= mask;
        uint16_t old;
        if (retried_read(a, reg, &old)) return Fs19xxErrBus;
        v = (uint16_t)((old & ~mask) | ((uint32_t)value << first & mask));
    }
    int changed = 0;
    v = fs19xx_filter(reg, v, &changed);
    if (changed) a->filtered++;
    if (reg == FS19XX_REG_OTPACC && v == FS19XX_OTPACC_KEY) a->otp_unlocks++;
    /* Also verify any bits forced by the safety filter. */
    if (reg == FS19XX_REG_PWRCTRL) check |= FS19XX_PWRCTRL_PWDN;
    if (reg == FS19XX_REG_DACCTRL) check |= FS19XX_DACCTRL_MUTE_BIT;
    if (reg == FS19XX_REG_VOLCTRL) check |= 0xff00u;
    if (reg == FS19XX_REG_OTPACC && v == FS19XX_OTPACC_KEY) a->otp_open = 1;
    const int r = write_field(a, reg, v, check);
    if (!r && reg == FS19XX_REG_OTPACC && !v) a->otp_open = 0;
    return r;
}

/* ------------------------------------------------------------------------------------------------------- the sequences */
static int soft_reset(Fs19xx *a)
{
    for (unsigned i = 0; i < 5; ++i) {
        uint16_t v;
        if (i) ++a->retries;
        const uint32_t errors = a->bus_errors;
        const int request = send_write(a, FS19XX_REG_PWRCTRL, FS19XX_PWRCTRL_I2CR);
        if (request == FS19XX_BUS_INCOMPLETE) {sleep_us(a, 15000); continue;}
        (void)fs19xx_read(a, FS19XX_REG_PWRCTRL, &v);
        a->expected_errors += a->bus_errors - errors;
        sleep_us(a, 15000);
        if (fs19xx_write(a, FS19XX_REG_PWRCTRL, FS19XX_PWRCTRL_PWDN) ||
            fs19xx_read(a, FS19XX_REG_PWRCTRL, &v) || compare_write(a, v, FS19XX_PWRCTRL_PWDN, FS19XX_PWRCTRL_PWDN) ||
            fs19xx_read(a, FS19XX_REG_CHIPINI, &v)) continue;
        if (v == 0x0003u || v == 0x0300u) return Fs19xxOk;
    }
    return Fs19xxErrTimeout;
}

int fs19xx_otp_relock(Fs19xx *a)
{
    if (!a->otp_open) return Fs19xxOk;
    const int r = fs19xx_write(a, FS19XX_REG_OTPACC, 0);
    if (!r) a->otp_open = 0;
    return r;
}

int fs19xx_power_down(Fs19xx *a)
{
    a->start_op = 0;   /* a start cancelled half way begins again from its first register */
    return fs19xx_write_step(a, FS19XX_REG_PWRCTRL, FS19XX_PWRCTRL_PWDN);
}

static int down_state(Fs19xx *a, int r)
{
    a->muted = 1;
    if (a->state == Fs19xxPlaying || a->state == Fs19xxReady) a->state = r ? Fs19xxFailed : Fs19xxReady;
    return r ? Fs19xxErrBus : Fs19xxOk;
}

/* On an error the state stays as it was: the caller sends it again, or resets the amplifier. */
int fs19xx_shutdown_finish(Fs19xx *a)
{
    const int r = fs19xx_write_step(a, FS19XX_REG_SYSCTRL, 0);
    return r ? r : down_state(a, 0);
}

int fs19xx_shutdown(Fs19xx *a)
{
    const uint8_t step = a->step, notes = a->notes;
    a->verifying = 0;
    note_step(a, StepDown);
    int r = retried_write(a, FS19XX_REG_DACCTRL, FS19XX_DACCTRL_MUTE);
    if (a->otp_open) {
        const int lock = retried_write(a, FS19XX_REG_OTPACC, 0);
        if (!lock) a->otp_open = 0;
        r |= lock;
    }
    a->start_op = 0;   /* a start cancelled half way begins again from its first register */
    const int down = retried_write(a, FS19XX_REG_PWRCTRL, FS19XX_PWRCTRL_PWDN);
    sleep_us(a, FS19XX_STOP_WAIT_US);
    r |= down ? down : retried_write(a, FS19XX_REG_SYSCTRL, 0);
    a->step = step;
    a->notes = notes;
    return down_state(a, r);
}

/* The preset once the reset is over: the speaker coefficient, the common table, the music scene, then shut down. error: the reset's own
 * (then nothing is written and the amplifier is still shut down, as a failed configure leaves it). State Ready, or Failed. */
static int write_preset(Fs19xx *a, const Fs19xxPreset *p, int error)
{
    int r = error;
    if (!r) r = retried_write(a, FS19XX_REG_SPKCOEF, (uint16_t)(p->tcoef << 1));
    for (uint32_t i = 0; !r && i < p->common_count; ++i)
        r = fs19xx_unit(a, le16(p->common + 4 * i), le16(p->common + 4 * i + 2));
    for (uint32_t i = 0; !r && i < p->scene_count; ++i)
        if (le16(p->scenes + 6 * i) & FSM_SCENE_MUSIC) r = fs19xx_unit(a, le16(p->scenes + 6 * i + 2), le16(p->scenes + 6 * i + 4));
    a->state = Fs19xxReady;
    const int s = fs19xx_shutdown(a);
    if (r || s) {a->state = Fs19xxFailed; return a->last_error = r ? r : s;}
    return Fs19xxOk;
}

int fs19xx_configure(Fs19xx *a, const Fs19xxPreset *p)
{
    if (a->state != Fs19xxIdentified && a->state != Fs19xxReady) return Fs19xxErrState;
    if (!p || (p->common_count && !p->common) || (p->scene_count && !p->scenes)) return Fs19xxErrArg;
    note_step(a, StepPreset);
    a->unchecked = 0;
    const int r = write_preset(a, p, soft_reset(a));
    if (r) return r;
    a->preset = *p;
    a->unchecked = 1;
    return Fs19xxOk;
}

/* The power-up's registers in the reference's order (Linux fs19xx.c fs19xx_start_up), one transfer each. */
enum {StartI2sRead, StartI2sWrite, StartOtpOpen, StartPll1, StartPll2, StartPll3, StartOtpClose, StartSysctrl, StartPower, StartVolume,
      StartUnmute, StartTsRead, StartTsWrite};

int fs19xx_start_step(Fs19xx *a, unsigned gain, int muted)
{
    if (a->state != Fs19xxReady) return Fs19xxErrState;
    /* Configured and not read back: never powered up. The read-back is what shows an amplifier down with its configuration; a caller
     * that starts without it loses this bring-up's amplifier (Failed, as a failed start leaves it), still as its configure left it. */
    if (a->unchecked) {a->unchecked = 0; a->state = Fs19xxFailed; return a->last_error = Fs19xxErrState;}
    const unsigned g = fs19xx_gain_clamp(gain);
    int r, next = Fs19xxMore;
    switch (a->start_op) {
    case StartI2sRead: r = fs19xx_read(a, FS19XX_REG_I2SCTRL, &a->start_value); break;
    case StartI2sWrite:
        r = fs19xx_write_step(a, FS19XX_REG_I2SCTRL, (uint16_t)((a->start_value & ~(FS19XX_I2SCTRL_SR_MASK | FS19XX_I2SCTRL_DOE)) |
                                                          FS19XX_SR_48K << FS19XX_I2SCTRL_SR_SHIFT | FS19XX_I2SCTRL_DOE));
        break;
    case StartOtpOpen:
        a->otp_open = 1;   /* an unlock that was not acknowledged may still have landed */
        r = fs19xx_write_step(a, FS19XX_REG_OTPACC, FS19XX_OTPACC_KEY);
        break;
    case StartPll1: r = fs19xx_write_step(a, FS19XX_REG_PLLCTRL1, FS19XX_PLL1_6M144); break;
    case StartPll2: r = fs19xx_write_step(a, FS19XX_REG_PLLCTRL2, FS19XX_PLL2_6M144); break;
    case StartPll3: r = fs19xx_write_step(a, FS19XX_REG_PLLCTRL3, FS19XX_PLL3_6M144); break;
    case StartOtpClose: r = fs19xx_otp_relock(a); break;
    case StartSysctrl: r = fs19xx_write_step(a, FS19XX_REG_SYSCTRL, FS19XX_SYSCTRL_ON); break;
    case StartPower: r = fs19xx_write_step(a, FS19XX_REG_PWRCTRL, 0); break;
    case StartVolume:
        r = fs19xx_write_step(a, FS19XX_REG_VOLCTRL, (uint16_t)(g << 8 | 0x00c0u));
        if (muted) {if (!r) a->start_op = StartUnmute; next = Fs19xxSettle;}
        break;
    case StartUnmute:
        r = fs19xx_write_step(a, FS19XX_REG_DACCTRL, FS19XX_DACCTRL_UNMUTE);
        next = Fs19xxSettle;
        break;
    case StartTsRead: r = fs19xx_read(a, FS19XX_REG_TSCTRL, &a->start_value); break;
    default:
        r = fs19xx_write_step(a, FS19XX_REG_TSCTRL, (uint16_t)(a->start_value | FS19XX_TSCTRL_TSEN));
        next = Fs19xxOk;
        break;
    }
    if (r) return r;   /* the same register again */
    if (next != Fs19xxOk) {++a->start_op; return next;}
    a->start_op = 0;
    a->state = Fs19xxPlaying;
    a->gain = (uint8_t)g;
    a->muted = muted ? 1 : 0;
    return Fs19xxOk;
}

int fs19xx_start(Fs19xx *a, uint32_t rate, uint32_t bit_clock, unsigned gain, int muted)
{
    a->restarted = 0;
    if (a->state != Fs19xxReady) return Fs19xxErrState;
    if (rate != 48000 || bit_clock != 6144000) return Fs19xxErrArg;
    int r;
    unsigned retry = 0;
    for (;;) {
        r = fs19xx_start_step(a, gain, muted);
        if (r == Fs19xxErrBus && retry < BUS_RETRIES) {
            ++retry;
            ++a->retries;
            sleep_us(a, BUS_RETRY_US);
            continue;
        }
        if (r < 0) {
            /* The optional level 7 walk also starts muted. Only replay with
             * the clock still running and a confirmed shutdown of this slot. */
            const int down = !fs19xx_shutdown(a);
            if (muted && down && r == Fs19xxErrBus && !a->restarted) {
                a->restarted = 1;
                retry = 0;
                continue;
            }
            a->state = Fs19xxFailed;
            return a->last_error = r;
        }
        if (!r) return Fs19xxOk;
        if (r != Fs19xxVerify) retry = 0;
        if (r == Fs19xxSettle) sleep_us(a, FS19XX_START_WAIT_US);
    }
}

int fs19xx_mute_step(Fs19xx *a, int mute)
{
    if (!mute && a->state != Fs19xxPlaying) return Fs19xxErrState;
    const int r = fs19xx_write_step(a, FS19XX_REG_DACCTRL, mute ? FS19XX_DACCTRL_MUTE : FS19XX_DACCTRL_UNMUTE);
    if (!r) a->muted = mute ? 1 : 0;
    return r;
}

int fs19xx_mute(Fs19xx *a, int mute)
{
    if (!mute && a->state != Fs19xxPlaying) return Fs19xxErrState;
    const int r = retried_write(a, FS19XX_REG_DACCTRL, mute ? FS19XX_DACCTRL_MUTE : FS19XX_DACCTRL_UNMUTE);
    if (!r) a->muted = mute ? 1 : 0;
    return r;
}

/* --------------------------------------------------------------------------------------------------------------- status */
/* One status register into its field of the snapshot: one transfer, or the boot path's bounded retry. */
static int status_field(Fs19xx *a, Fs19xxStatus *s, unsigned field, int retried)
{
    uint8_t reg;
    uint16_t *value;
    switch (field) {
    case 0: reg = FS19XX_REG_STATUS; value = &s->status; break;
    case 1: reg = FS19XX_REG_DIGSTAT; value = &s->digstat; break;
    case 2: reg = FS19XX_REG_PWRCTRL; value = &s->pwrctrl; break;
    case 3: reg = FS19XX_REG_SYSCTRL; value = &s->sysctrl; break;
    case 4: reg = FS19XX_REG_VOLCTRL; value = &s->volctrl; break;
    case 5: reg = FS19XX_REG_DACCTRL; value = &s->dacctrl; break;
    default: return Fs19xxErrBus;
    }
    return retried ? retried_read(a, reg, value) : fs19xx_read(a, reg, value);
}

int fs19xx_read_status_field(Fs19xx *a, Fs19xxStatus *s, unsigned field) {return status_field(a, s, field, 0);}

/* The read-back's budget spent: the amplifier is brought up again, as the group's probe brings the four up after their reset lines
 * (AudioAmps.c audio_amps_probe, the reference's order): its reset line asserted FS19XX_RESET_HOLD_US, released, then
 * FS19XX_RESET_SETTLE_US before the first access; probed (DEVID and REVID polled); configured once more with the block it wrote (the
 * core's whole configure, its own soft reset included). The line is what recovers an amplifier whose I2C interface is gone: a soft
 * reset is a request over that same interface and cannot stand in for it. Its errors are a first configure's: a reset that never
 * completes, an amplifier that does not answer (Absent), a write that stays unanswered (shut down); with no line to drive, or one
 * that cannot be driven, nothing is tried and the amplifier stays as it was. */
static int configure_again(Fs19xx *a)
{
    note_step(a, StepAgain);
    a->reconfigures++;
    if (!a->bus->reset_line) return a->last_error = Fs19xxErrState;
    const int held = a->bus->reset_line(a->bus->context, a->address, 0);
    sleep_us(a, FS19XX_RESET_HOLD_US);
    const int released = a->bus->reset_line(a->bus->context, a->address, 1);
    sleep_us(a, FS19XX_RESET_SETTLE_US);
    if (held || released) return a->last_error = Fs19xxErrBus;
    const int probe = fs19xx_probe(a);
    if (probe) return probe;
    return write_preset(a, &a->preset, soft_reset(a));
}

/* The read-back after a configure: level 5 reads the six registers of each amplifier once all four are configured, to see that each is
 * powered down. That read met the same flap the probe and the preset meet (pad2, 2026-12-10 11:17: the top left amplifier, configured
 * and powered down, did not answer status reads; "level 5 FAILED: a status read failed", all four held in reset, no speakers that boot;
 * a later boot of the same image passed, 13:05). So the first status read after fs19xx_configure takes each register again within the preset's
 * budget (the first try, then at most BUS_RETRIES more, BUS_RETRY_US apart, every try counted), and a budget spent is not the verdict at
 * once: the amplifier comes up again on its reset line, is probed and configured once more (configure_again: the second and last
 * configure attempt), then the six registers are read again the same way. Still not answering, the amplifier is Failed, nothing can
 * start it until the group brings that slot up again. Any other status read (the level-6 poll, the live path, a read after a
 * start) is one transfer per register, as it was. The window (unchecked) closes with this read whatever it found: no third attempt. */
int fs19xx_read_status(Fs19xx *a, Fs19xxStatus *s)
{
    int r = 0;
    if (!a->unchecked) {
        for (unsigned field = 0; field < FS19XX_STATUS_FIELDS; ++field) r |= status_field(a, s, field, 0);
    } else {
        note_step(a, StepReadBack);
        for (unsigned field = 0; field < FS19XX_STATUS_FIELDS; ++field) r |= status_field(a, s, field, 1);
        if (r) {
            note_spent(a);
            r = configure_again(a);
            if (!r) {
                note_step(a, StepReadBackAgain);
                for (unsigned field = 0; field < FS19XX_STATUS_FIELDS; ++field) r |= status_field(a, s, field, 1);
            }
            if (r && a->state == Fs19xxReady) a->state = Fs19xxFailed;   /* configured, but not seen down: nothing starts it */
        }
        a->unchecked = 0;
        note_step(a, StepPreset);
    }
    s->ok = !r;
    return r ? Fs19xxErrBus : Fs19xxOk;
}

int fs19xx_status_running(const Fs19xxStatus *s)
{
    return s->ok && !(s->pwrctrl & FS19XX_PWRCTRL_PWDN) && s->sysctrl == FS19XX_SYSCTRL_ON && (s->digstat & FS19XX_DIGSTAT_DACRUN);
}

int fs19xx_status_down(const Fs19xxStatus *s) {return s->ok && (s->pwrctrl & FS19XX_PWRCTRL_PWDN);}

unsigned fs19xx_group_check(const Fs19xxStatus *now, const Fs19xxStatus *first, unsigned slots, uint16_t *electrical)
{
    const Fs19xxStatus *ref = 0;
    unsigned bad = 0, most = 0;
    for (unsigned i = 0; i < 32 && !first; ++i) {   /* what most of them show; the lowest slot's of two equally common ones */
        if (!(slots >> i & 1u) || !now[i].ok) continue;
        unsigned same = 0;
        for (unsigned k = 0; k < 32; ++k)
            if ((slots >> k & 1u) && now[k].ok && !((now[k].status ^ now[i].status) & FS19XX_STATUS_BITS)) ++same;
        if (same > most) {most = same; ref = &now[i];}
    }
    for (unsigned i = 0; i < 32; ++i) {
        if (!(slots >> i & 1u)) continue;
        const Fs19xxStatus *s = &now[i];
        unsigned differs = 0;
        if (s->ok && ref) differs |= s->status ^ ref->status;
        if (s->ok && first && first[i].ok) differs |= s->status ^ first[i].status;
        differs &= FS19XX_STATUS_BITS;
        if (!fs19xx_status_running(s) || (s->volctrl >> 8) > FS19XX_GAIN_HARD_LIMIT || differs) bad |= 1u << i;
        if (electrical) electrical[i] = (uint16_t)(differs & ~FS19XX_STATUS_CLOCKS);
    }
    return bad;
}

void fs19xx_status_names(uint16_t status, char *out, unsigned size)
{
    unsigned n = 0;
    if (!size) return;
    for (unsigned bit = 0; bit < 16; ++bit) {
        const char *name = fs19xx_status_bit(bit);
        if (!name || !(status >> bit & 1u)) continue;
        if (n && n + 1 < size) out[n++] = ' ';
        for (const char *c = name; *c && n + 1 < size; ++c) out[n++] = *c;
    }
    out[n] = 0;
}
