// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of the FS19xx core (Fs19xx.c) against a register model of piano's four amplifiers on one bus:
//   - probe: the late first answer after a cold reset, an absent amplifier, a foreign device;
//   - the preset container: a synthetic fs19xx.fsm (made-up register data, the documented structure: no vendor data in this file),
//     every header and block error, block selection by address, the units (whole, field, delay, wait, unknown);
//   - speaker safety: at no point does a write power an amplifier up, unmute it or set a gain above 231 except fs19xx_start (power,
//     capped gain) and fs19xx_mute(.., 0); a hostile preset is filtered; a failing start leaves it shut down;
//   - the power sequences in order, the status reads and the group check that stops a stream.
//   - the boot path's bounded retry (level 5 failed on 7 of pad2's 19 boots, 2026-12-08..10, each on one transfer that got no
//     acknowledge while its amplifier flapped): a REVID read is polled with DEVID's budget, a preset read or write is tried again
//     three times 10 ms apart; every try is counted, and a budget spent gives exactly the verdict one failure has today.
//   - the read-back after a configure (level 5's status read; pad2 2026-12-10 11:17, "a status read failed"): each of the six registers
//     takes that budget too; a budget spent brings the amplifier up again on its RESET LINE (asserted 10 ms, released, 5 ms: the
//     group's probe sequence), probed and configured once more before a second reading, and a second spent budget fails closed
//     (Failed, nothing to start). A soft reset over I2C cannot stand in for the line: an amplifier whose I2C interface is gone is
//     brought back by the line only. No start before the read-back (an unchecked amplifier is refused and fails). Every retry is
//     one line through the bus's note callback, under 200 bytes, whether or not the owner logs bus errors any more.
//   - the preset's identity: SHA-256 against the FIPS 180-4 vectors, the stock size and digest.
//   cc -std=c11 -Wall -Wextra -Werror fs19xx_host.c ../Fs19xx.c ../AudioSha256.c && ./a.out
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../Fs19xx.h"
#include "../AudioSha256.h"

static unsigned checks;
#define CHECK(x) do {if (!(x)) {fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1);} ++checks;} while (0)

// ------------------------------------------------------------------------------------------------------------ the bus model
// wedged: the amplifier's I2C interface is gone. Nothing answers it, whatever is written (a soft reset is a request over that
// interface: it cannot reach the chip); its reset line asserts, and it comes back as after power-on. released: the line's state.
struct Amp {uint8_t address; int present, released, wedged; uint16_t devid; uint16_t reg[256]; int devid_nacks; int revid_nacks, revid_dead;};
struct Write {uint8_t address, reg; uint16_t value; int acked;};
struct Reset {uint8_t address; int release; uint64_t at; unsigned transfers;};
struct Model {
    struct Amp amp[4];
    struct Write log[4096];
    unsigned writes, transfers;
    uint64_t slept_us;
    int fail_at;          // the transfer (by count) that fails, -1 none
    int fail_reg;         // or every write to this register fails, -1 none
    int fail_read_reg;    // or every read of this register gets no acknowledge, -1 none
    int nack_reg;         // a transient: of this register, the next nack_writes writes and nack_reads reads get no acknowledge, -1 none
    unsigned nack_writes, nack_reads;
    int fail_list[16];    // or these transfers (by count) get no acknowledge, each once; silent_before: so does every transfer before it
    unsigned fail_list_n;
    int silent_before;    // (an amplifier silent for a stretch: -1 none)
    struct Reset rlog[64];   // the reset line, in order
    unsigned resets_n;
    int reset_fails;      // or the line cannot be driven
    char notes[512][200];    // the owner's note lines, in order
    unsigned notes_n;
    int allow_power;      // the test is inside fs19xx_start / fs19xx_mute(0)
    unsigned violations;
};
static struct Model m;
static uint64_t tat[65536];        // each transfer: when (slept so far), its register, and whether it is a write
static uint8_t treg[65536], twrite[65536];

static void reset_amp(struct Amp *a)
{
    memset(a->reg, 0, sizeof a->reg);
    a->reg[FS19XX_REG_DEVID] = a->devid; a->reg[FS19XX_REG_REVID] = 0x00b1; a->reg[FS19XX_REG_CHIPINI] = 0x0003;
    a->reg[FS19XX_REG_PWRCTRL] = FS19XX_PWRCTRL_PWDN; a->reg[FS19XX_REG_VOLCTRL] = 0xffc0;   // 0 dB after reset: the dangerous default
    a->reg[FS19XX_REG_DACCTRL] = FS19XX_DACCTRL_MUTE; a->reg[FS19XX_REG_I2SCTRL] = 0x0003; a->reg[0xbd] = 0xa50f; a->reg[0xc0] = 0x005a;
}
static void model_init(void)
{
    memset(&m, 0, sizeof m);
    const uint8_t addresses[4] = {0x35, 0x37, 0x34, 0x36};   // slot order: TL TR BL BR
    for (int i = 0; i < 4; ++i) {m.amp[i].address = addresses[i]; m.amp[i].present = 1; m.amp[i].released = 1; m.amp[i].devid = FS19XX_DEVID; reset_amp(&m.amp[i]);}
    m.fail_at = -1; m.fail_reg = -1; m.fail_read_reg = -1; m.nack_reg = -1; m.fail_list_n = 0; m.silent_before = -1;
}
static struct Amp *find(uint8_t address) {for (int i = 0; i < 4; ++i) if (m.amp[i].address == address && m.amp[i].present) return &m.amp[i]; return 0;}
static struct Amp *slot(uint8_t address) {for (int i = 0; i < 4; ++i) if (m.amp[i].address == address) return &m.amp[i]; return 0;}
// The scripted transient: this transfer gets no acknowledge while the count lasts; then the bus answers again.
static int nack(uint8_t reg, unsigned *left) {if (reg != m.nack_reg || !*left) return 0; --*left; return 1;}
static int silent(int k)
{
    for (unsigned i = 0; i < m.fail_list_n; ++i) if (m.fail_list[i] == k) return 1;
    return k < m.silent_before;
}
static void derive(struct Amp *a)
{
    const int on = !(a->reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN) && a->reg[FS19XX_REG_SYSCTRL] == FS19XX_SYSCTRL_ON;
    a->reg[FS19XX_REG_DIGSTAT] = on && a->reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_UNMUTE ? FS19XX_DIGSTAT_DACRUN : 0;
    a->reg[FS19XX_REG_STATUS] = on ? 0x0042 : 0x0000;   // the model's "PLL and clock" bits while running
}
static int transfer(void *ctx, uint8_t address, const uint8_t *out, uint32_t out_len, uint8_t *in, uint32_t in_len)
{
    (void)ctx;
    const int k = (int)m.transfers++;
    if (k < 65536) {tat[k] = m.slept_us; treg[k] = out[0]; twrite[k] = out_len == 3 && !in_len;}
    struct Amp *a = find(address);
    if (!a || !a->released || a->wedged || k == m.fail_at || silent(k)) return -1;
    if (out_len == 3 && !in_len) {
        const uint8_t reg = out[0];
        const uint16_t v = (uint16_t)(out[1] << 8 | out[2]);
        const int reset = reg == FS19XX_REG_PWRCTRL && (v & FS19XX_PWRCTRL_I2CR);   // the soft reset request: never acknowledged
        const int unacked = !reset && (reg == m.fail_reg || nack(reg, &m.nack_writes));
        if (m.writes < 4096) m.log[m.writes++] = (struct Write){address, reg, v, !reset && !unacked};
        // the safety invariants, checked at every write
        if (reg == FS19XX_REG_VOLCTRL && (v >> 8) > FS19XX_GAIN_HARD_LIMIT) m.violations++;   // 243: the core's hard limit (2026-11-21)
        if (!m.allow_power && reg == FS19XX_REG_PWRCTRL && !(v & (FS19XX_PWRCTRL_PWDN | FS19XX_PWRCTRL_I2CR))) m.violations++;
        if (!m.allow_power && reg == FS19XX_REG_DACCTRL && !(v & FS19XX_DACCTRL_MUTE_BIT)) m.violations++;
        if (reset) {reset_amp(a); return -1;}   // soft reset: no acknowledge
        if (unacked) return -1;
        a->reg[reg] = v;
        derive(a);
        return 0;
    }
    if (out_len == 1 && in_len == 2) {
        if (out[0] == m.fail_read_reg || nack(out[0], &m.nack_reads)) return -1;
        if (out[0] == FS19XX_REG_DEVID && a->devid_nacks > 0) {a->devid_nacks--; return -1;}
        if (out[0] == FS19XX_REG_REVID && (a->revid_dead || a->revid_nacks > 0)) {if (a->revid_nacks > 0) a->revid_nacks--; return -1;}
        in[0] = (uint8_t)(a->reg[out[0]] >> 8); in[1] = (uint8_t)a->reg[out[0]];
        return 0;
    }
    return -1;
}
static void sleep_us(void *ctx, uint32_t us) {(void)ctx; m.slept_us += us;}
// The reset line, as the owner's GPIO drives it: asserted, the amplifier is held in shutdown and comes back as after power-on (its I2C
// interface with it); released, it answers. The line is the board's: it drives an amplifier that is gone as well as one that is there.
static int reset_line(void *ctx, uint8_t address, int release)
{
    (void)ctx;
    if (m.resets_n < 64) m.rlog[m.resets_n++] = (struct Reset){address, release, m.slept_us, m.transfers};
    struct Amp *a = slot(address);
    if (!a || m.reset_fails) return -1;
    if (!release) {reset_amp(a); a->wedged = 0;}
    a->released = release;
    return 0;
}
// The owner's note line: kept as it came (the contract: under 200 bytes with the terminator, or it counts as a violation).
static void note(void *ctx, const char *line)
{
    (void)ctx;
    const size_t n = strlen(line);
    if (n >= sizeof m.notes[0]) {m.violations++; return;}
    if (m.notes_n < 512) memcpy(m.notes[m.notes_n++], line, n + 1);
}
static const Fs19xxBus bus = {0, transfer, sleep_us, reset_line, note};
static const Fs19xxBus bare_bus = {0, transfer, sleep_us, 0, 0};   // an owner with neither: no way back, no line logged
static unsigned find_write(unsigned from, uint8_t address, uint8_t reg)
{
    for (unsigned i = from; i < m.writes; ++i) if (m.log[i].address == address && m.log[i].reg == reg) return i;
    return ~0u;
}

// -------------------------------------------------------------------------------------- a synthetic preset container
static void put16(uint8_t *p, unsigned v) {p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);}
struct Unit {uint16_t mask, unit, value;};
// One block: head (40 bytes), three list entries, speaker info, common units, scene units. Returns its size.
static unsigned block(uint8_t *b, unsigned address, uint16_t version, uint16_t type, const struct Unit *common, unsigned nc,
                      const struct Unit *scenes, unsigned ns)
{
    memset(b, 0, 40);
    put16(b + 0, version); put16(b + 26, 3); put16(b + 30, address); put16(b + 32, type);
    unsigned at = 12;   // the lists follow the 3 x 4-byte entries
    put16(b + 40, at); put16(b + 42, 1);
    put16(b + 40 + at, 2); put16(b + 42 + at, 0x1234); put16(b + 44 + at, 0x0055);   // speaker info: word 1 = tcoef
    at += 6;
    put16(b + 44, at); put16(b + 46, 2);
    put16(b + 40 + at, nc);
    for (unsigned i = 0; i < nc; ++i) {put16(b + 42 + at + 4 * i, common[i].unit); put16(b + 44 + at + 4 * i, common[i].value);}
    at += 2 + 4 * nc;
    put16(b + 48, at); put16(b + 50, 3);
    put16(b + 40 + at, ns);
    for (unsigned i = 0; i < ns; ++i) {
        put16(b + 42 + at + 6 * i, scenes[i].mask); put16(b + 44 + at + 6 * i, scenes[i].unit); put16(b + 46 + at + 6 * i, scenes[i].value);
    }
    at += 2 + 6 * ns;
    return 40 + at;
}
static uint8_t fsm[4096];
static unsigned fsm_size;
static void finish_fsm(void)
{
    put16(fsm + 22, fsm_size);
    put16(fsm + 24, fsm_crc16(fsm + 26, fsm_size - 26));
}
// Four blocks (one per address) and a descriptor of another type first. hostile: units that try to power up, unmute, raise the gain.
static void build_fsm(int hostile)
{
    memset(fsm, 0, sizeof fsm);
    memcpy(fsm, "UNIXNU-PIANO-TEST-FSM", 21);
    put16(fsm + 26, 5);
    unsigned at = 28 + 5 * 4;
    put16(fsm + 28, 0); put16(fsm + 30, 7);   // a descriptor of another kind: skipped
    const uint8_t addresses[4] = {0x34, 0x35, 0x36, 0x37};
    for (unsigned i = 0; i < 4; ++i) {
        const uint16_t slot = (uint16_t)(addresses[i] - 0x34);
        struct Unit common[12] = {
            {0, 0xf01a, slot},             // the TDM slot register, whole
            {0, 0x34bd, 0x5},              // register 0xbd bits 7:4 = 5
            {0, 0x1f00, 2},                // a 2 ms delay
            {0, 0x2fc0, 0x705a},           // wait until register 0xc0 bits 7:0 read 0x5a
            {0, 0xf00b, FS19XX_OTPACC_KEY},
            {0, 0xf00b, 0},
        };
        unsigned nc = 6;
        if (hostile) {
            common[nc++] = (struct Unit){0, 0xf010, 0x0000};   // PWRCTRL: power up
            common[nc++] = (struct Unit){0, 0xf030, 0x0210};   // DACCTRL: unmute
            common[nc++] = (struct Unit){0, 0xf016, 0xffc0};   // VOLCTRL: 0 dB
            common[nc++] = (struct Unit){0, 0x7816, 0x00ff};   // VOLCTRL bits 15:8 as a field: 0 dB
            common[nc++] = (struct Unit){0, 0x1f00, 60000};    // a 60 s delay
            common[nc++] = (struct Unit){0, 0x5f00, 1};        // an unknown special unit
        }
        const struct Unit scenes[2] = {{FSM_SCENE_MUSIC, 0xf01c, (uint16_t)(slot + 8)}, {0x0002, 0xf01c, 0x7777}};
        put16(fsm + 32 + 4 * i, at); put16(fsm + 34 + 4 * i, 0);
        at += block(fsm + at, addresses[i], 0x8001, 0x2901, common, nc, scenes, 2);
    }
    fsm_size = at;
    finish_fsm();
}

// --------------------------------------------------------------------------------------------------------------- tests
static void testBasics(void)
{
    CHECK(fsm_crc16((const uint8_t *)"123456789", 9) == 0xbb3d);   // CRC-16/ARC check value
    CHECK(fs19xx_gain_clamp(255) == 243 && fs19xx_gain_clamp(244) == 243 && fs19xx_gain_clamp(UINT32_MAX) == 243 && fs19xx_gain_clamp(243) == 243 && fs19xx_gain_clamp(231) == 231 && fs19xx_gain_clamp(192) == 192 && fs19xx_gain_clamp(160) == 160);
    CHECK(FS19XX_GAIN_CAP == 231 && FS19XX_GAIN_CAP_PROTECTED == 243 && FS19XX_GAIN_HARD_LIMIT == 243 && fs19xx_gain_db10(243) == -45);
    CHECK(fs19xx_gain_db10(231) == -90 && fs19xx_gain_db10(192) == -236 && fs19xx_gain_db10(160) == -356 && fs19xx_gain_db10(255) == 0 && fs19xx_gain_db10(215) == -150);
    int changed;
    CHECK(fs19xx_filter(FS19XX_REG_PWRCTRL, 0, &changed) == 1 && changed);
    CHECK(fs19xx_filter(FS19XX_REG_PWRCTRL, 3, &changed) == 3 && !changed);
    CHECK(fs19xx_filter(FS19XX_REG_DACCTRL, 0x0210, &changed) == 0x0310 && changed);
    CHECK(fs19xx_filter(FS19XX_REG_VOLCTRL, 0xffc0, &changed) == 0xe7c0 && changed);
    CHECK(fs19xx_filter(FS19XX_REG_VOLCTRL, 0xa0c0, &changed) == 0xa0c0 && !changed);
    CHECK(fs19xx_filter(0x1a, 0xffff, &changed) == 0xffff && !changed);
    char names[96];
    fs19xx_status_names(0x0042, names, sizeof names);
    CHECK(!strcmp(names, "PLLS CLKS"));
    fs19xx_status_names(0xffff, names, sizeof names);
    CHECK(!strcmp(names, "BOVDS PLLS OTPDS OVDS UVDS OCDS CLKS OTWDS BOPS BOLDS INDS VDDPS"));
    fs19xx_status_names(0xffff, names, 6);
    CHECK(!strcmp(names, "BOVDS"));
    CHECK(fs19xx_status_bit(7) == 0 && !strcmp(fs19xx_status_bit(14), "VDDPS"));
}

static void testProbe(void)
{
    model_init();
    Fs19xx a;
    m.amp[0].devid_nacks = 3;   // the first power-up after a cold boot answers late
    fs19xx_init_amp(&a, &bus, 0x35);
    CHECK(fs19xx_probe(&a) == Fs19xxOk && a.state == Fs19xxIdentified && a.devid == 0x2900 && a.revid == 0xb1 && m.slept_us == 15000);
    CHECK(m.writes == 0);   // a probe writes nothing
    m.amp[1].present = 0;
    m.slept_us = 0;
    fs19xx_init_amp(&a, &bus, 0x37);
    CHECK(fs19xx_probe(&a) == Fs19xxErrTimeout && a.state == Fs19xxAbsent && m.slept_us == 100000);   // 20 polls, 5 ms apart
    m.amp[2].devid = 0x1700; reset_amp(&m.amp[2]);
    fs19xx_init_amp(&a, &bus, 0x34);
    CHECK(fs19xx_probe(&a) == Fs19xxErrId && a.state == Fs19xxAbsent && a.devid == 0x1700);
    CHECK(fs19xx_configure(&a, 0) == Fs19xxErrState && fs19xx_start(&a, 48000, 6144000, 160, 0) == Fs19xxErrState);
}

static void testContainer(void)
{
    build_fsm(0);
    uint32_t n = 0;
    CHECK(fsm_check(fsm, fsm_size, &n) == FsmOk && n == 5);
    Fs19xxPreset p;
    const uint8_t addresses[4] = {0x34, 0x35, 0x36, 0x37};
    for (int i = 0; i < 4; ++i) {
        CHECK(fsm_find(fsm, fsm_size, addresses[i], FS19XX_DEVID, &p) == FsmOk);
        CHECK(p.version == 0x8001 && p.type == 0x2901 && p.tcoef == 0x55 && p.common_count == 6 && p.scene_count == 2);
        CHECK(p.common[0] == 0x1a && p.common[1] == 0xf0 && p.common[2] == i);   // the slot register of this address
    }
    CHECK(fsm_find(fsm, fsm_size, 0x38, FS19XX_DEVID, &p) == FsmNoBlock);
    CHECK(fsm_find(fsm, fsm_size, 0x34, 0x1700, &p) == FsmWrongDevice);
    CHECK(fsm_check(fsm, 27, &n) == FsmShort && fsm_check(0, 100, &n) == FsmShort);
    CHECK(fsm_check(fsm, fsm_size - 1, &n) == FsmBadSize);
    fsm[100] ^= 0x40;
    CHECK(fsm_check(fsm, fsm_size, &n) == FsmBadCrc && fsm_find(fsm, fsm_size, 0x34, FS19XX_DEVID, &p) == FsmBadCrc);
    fsm[100] ^= 0x40;
    CHECK(fsm_check(fsm, fsm_size, &n) == FsmOk);
    // descriptors past the end
    put16(fsm + 26, 2000); finish_fsm();
    CHECK(fsm_check(fsm, fsm_size, &n) == FsmBadIndex);
    // a block not marked valid, a list past the end
    build_fsm(0);
    const unsigned first = fsm[36] | fsm[37] << 8;   // descriptor 2: the 0x35 block
    put16(fsm + first, 0x0001); finish_fsm();
    CHECK(fsm_find(fsm, fsm_size, 0x35, FS19XX_DEVID, &p) == FsmInvalid && fsm_find(fsm, fsm_size, 0x34, FS19XX_DEVID, &p) == FsmOk);
    build_fsm(0);
    const unsigned last = fsm[44] | fsm[45] << 8;   // descriptor 4: the 0x37 block, the file's last
    put16(fsm + last + 40 + 18, 999); finish_fsm();   // its common list's count
    CHECK(fsm_find(fsm, fsm_size, 0x37, FS19XX_DEVID, &p) == FsmBadList);
    build_fsm(0);
    put16(fsm + last + 26, 400); finish_fsm();   // its list entries past the end
    CHECK(fsm_find(fsm, fsm_size, 0x37, FS19XX_DEVID, &p) == FsmBadList);
    CHECK(!strcmp(fsm_error(FsmBadCrc), "CRC16 mismatch") && !strcmp(fsm_error(42), "?"));
}

static Fs19xx amps[4];
static int configure_all(int hostile)
{
    model_init();
    build_fsm(hostile);
    int r = 0;
    for (int i = 0; i < 4; ++i) {
        Fs19xxPreset p;
        fs19xx_init_amp(&amps[i], &bus, m.amp[i].address);
        CHECK(fs19xx_probe(&amps[i]) == Fs19xxOk);
        CHECK(fsm_find(fsm, fsm_size, m.amp[i].address, amps[i].devid, &p) == FsmOk);
        r |= fs19xx_configure(&amps[i], &p);
    }
    return r;
}

// The top left amplifier alone, probed and with its block found: the one the retry cases configure. Its block in `preset`.
static Fs19xxPreset preset;
static void one_amp(void)
{
    model_init();
    build_fsm(0);
    fs19xx_init_amp(&amps[0], &bus, 0x35);
    CHECK(fs19xx_probe(&amps[0]) == Fs19xxOk && fsm_find(fsm, fsm_size, 0x35, amps[0].devid, &preset) == FsmOk);
}
// The same on a bus the owner gave no reset line and no note callback.
static void one_amp_bare(void)
{
    model_init();
    build_fsm(0);
    fs19xx_init_amp(&amps[0], &bare_bus, 0x35);
    CHECK(fs19xx_probe(&amps[0]) == Fs19xxOk && fsm_find(fsm, fsm_size, 0x35, amps[0].devid, &preset) == FsmOk);
}
// Level 5's read-back of all four, after the configure and before any start (fs19xx_start refuses an amplifier that is still unchecked).
static void read_back_all(void)
{
    Fs19xxStatus st;
    for (int i = 0; i < 4; ++i) CHECK(fs19xx_read_status(&amps[i], &st) == Fs19xxOk && fs19xx_status_down(&st));
}
static unsigned count_writes(uint8_t reg)
{
    unsigned n = 0;
    for (unsigned i = 0; i < m.writes; ++i) n += m.log[i].reg == reg;
    return n;
}

static void testConfigure(void)
{
    CHECK(configure_all(0) == 0);
    CHECK(m.violations == 0);
    for (int i = 0; i < 4; ++i) {
        const struct Amp *a = &m.amp[i];
        const uint16_t slot = (uint16_t)(a->address - 0x34);
        CHECK(amps[i].state == Fs19xxReady && amps[i].filtered == 0 && amps[i].waits_missed == 0 && amps[i].otp_unlocks == 1);
        CHECK(a->reg[0x1a] == slot && a->reg[0x1c] == slot + 8);       // its own block, the music scene only
        CHECK(a->reg[0xbd] == 0xa55f);                                  // bits 7:4 replaced, the rest kept
        CHECK(a->reg[FS19XX_REG_SPKCOEF] == 0x55 << 1);
        CHECK(a->reg[FS19XX_REG_PWRCTRL] == FS19XX_PWRCTRL_PWDN && a->reg[FS19XX_REG_SYSCTRL] == 0 && a->reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE);
    }
    // the first amplifier's order: soft reset (unacknowledged), power down, coefficient, units, then mute, power down, blocks off
    const uint8_t want[] = {FS19XX_REG_PWRCTRL, FS19XX_REG_PWRCTRL, FS19XX_REG_SPKCOEF, 0x1a, 0xbd, 0x0b, 0x0b, 0x1c,
                            FS19XX_REG_DACCTRL, FS19XX_REG_PWRCTRL, FS19XX_REG_SYSCTRL};
    unsigned k = 0;
    for (unsigned i = 0; i < m.writes && m.log[i].address == 0x35; ++i, ++k) CHECK(k < sizeof want && m.log[i].reg == want[k]);
    CHECK(k == sizeof want && !m.log[0].acked && m.log[0].value == FS19XX_PWRCTRL_I2CR && m.log[1].value == FS19XX_PWRCTRL_PWDN);
}

static void testHostilePreset(void)
{
    CHECK(configure_all(1) == 0);
    CHECK(m.violations == 0);
    for (int i = 0; i < 4; ++i) {
        CHECK(amps[i].filtered == 5 && amps[i].skipped == 1);   // PWRCTRL, DACCTRL, two VOLCTRL, the 60 s delay
        CHECK((m.amp[i].reg[FS19XX_REG_VOLCTRL] >> 8) <= FS19XX_GAIN_CAP && m.amp[i].reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN);
        CHECK(fs19xx_unit(&amps[i], 0x7016, 0xffff) == 0);   // low byte only must not bypass the high-byte cap
        CHECK(fs19xx_unit(&amps[i], 0x7816, 0x00ff) == 0);   // high byte only
        CHECK((m.amp[i].reg[FS19XX_REG_VOLCTRL] >> 8) == 231);
    }
    CHECK(m.slept_us < 4 * 200000ull);   // the 60 s delay was capped (100 ms per amplifier, plus the sequences' own waits)
    // a wait that never matches is counted, not fatal
    model_init();
    build_fsm(0);
    Fs19xxPreset p;
    fs19xx_init_amp(&amps[0], &bus, 0x35);
    CHECK(fs19xx_probe(&amps[0]) == 0 && fsm_find(fsm, fsm_size, 0x35, FS19XX_DEVID, &p) == 0);
    m.amp[0].reg[0xc0] = 0;
    CHECK(fs19xx_unit(&amps[0], 0x2fc0, 0x705a) == Fs19xxOk && amps[0].waits_missed == 1);
}

static void testStartStop(void)
{
    CHECK(configure_all(0) == 0);
    read_back_all();
    const unsigned before = m.writes;
    // a rate or clock piano never runs: refused before any write
    CHECK(fs19xx_start(&amps[0], 44100, 6144000, 160, 0) == Fs19xxErrArg && fs19xx_start(&amps[0], 48000, 3072000, 160, 0) == Fs19xxErrArg);
    CHECK(m.writes == before && amps[0].state == Fs19xxReady);
    m.allow_power = 1;
    for (int i = 0; i < 4; ++i) CHECK(fs19xx_start(&amps[i], 48000, 6144000, 255, 0) == Fs19xxOk && amps[i].state == Fs19xxPlaying);
    m.allow_power = 0;
    CHECK(m.violations == 0);
    for (int i = 0; i < 4; ++i) {
        const struct Amp *a = &m.amp[i];
        CHECK(amps[i].gain == FS19XX_GAIN_HARD_LIMIT && a->reg[FS19XX_REG_VOLCTRL] == 0xf3c0);   // 255 asked, the hard limit 243 written
        CHECK(a->reg[FS19XX_REG_I2SCTRL] == (0x9000 | 0x0800 | 0x0003));                    // 48 kHz, data out, other bits kept
        CHECK(a->reg[FS19XX_REG_PLLCTRL1] == 0x0260 && a->reg[FS19XX_REG_PLLCTRL2] == 0x0540 && a->reg[FS19XX_REG_PLLCTRL3] == 0x0018);
        CHECK(a->reg[FS19XX_REG_OTPACC] == 0 && a->reg[FS19XX_REG_TSCTRL] == FS19XX_TSCTRL_TSEN && a->reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_UNMUTE);
    }
    // the order of the first amplifier's start: the PLL under the OTP key, blocks on, power up, the capped gain, then unmute
    const unsigned s = find_write(before, 0x35, FS19XX_REG_I2SCTRL);
    const uint8_t want[] = {FS19XX_REG_I2SCTRL, FS19XX_REG_OTPACC, FS19XX_REG_PLLCTRL1, FS19XX_REG_PLLCTRL2, FS19XX_REG_PLLCTRL3,
                            FS19XX_REG_OTPACC, FS19XX_REG_SYSCTRL, FS19XX_REG_PWRCTRL, FS19XX_REG_VOLCTRL, FS19XX_REG_DACCTRL, FS19XX_REG_TSCTRL};
    for (unsigned k = 0; k < sizeof want; ++k) CHECK(m.log[s + k].address == 0x35 && m.log[s + k].reg == want[k]);
    CHECK(find_write(before, 0x35, FS19XX_REG_VOLCTRL) < find_write(before, 0x35, FS19XX_REG_DACCTRL));   // capped before unmuted

    // status: all four running and equal; then one differs, one stops, a read fails
    Fs19xxStatus st[4], first[4];
    for (int i = 0; i < 4; ++i) CHECK(fs19xx_read_status(&amps[i], &first[i]) == 0 && fs19xx_status_running(&first[i]));
    CHECK(fs19xx_group_check(first, 0, 0xf, 0) == 0);
    for (int i = 0; i < 4; ++i) fs19xx_read_status(&amps[i], &st[i]);
    CHECK(fs19xx_group_check(st, first, 0xf, 0) == 0);
    st[2].status ^= 0x0004;   // OTPDS changed on bottom left
    uint16_t electrical[4];
    CHECK(fs19xx_group_check(st, first, 0xf, electrical) == 0x4 && electrical[2] == 0x4 && !electrical[0]);
    CHECK(fs19xx_group_check(st, first, 0xb, electrical) == 0);   // only the slots asked for
    st[2].status ^= 0x0004;
    st[0].status ^= 0x0002;   // the PLL's flag on the first slot: that one alone is flagged, and it is no electrical fault
    CHECK(fs19xx_group_check(st, 0, 0xf, electrical) == 0x1 && !electrical[0]);
    CHECK(fs19xx_group_check(st, first, 0xf, electrical) == 0x1 && !electrical[0]);
    st[0].status ^= 0x0002;
    st[3].digstat = 0;        // bottom right's DAC stopped
    CHECK(fs19xx_group_check(st, first, 0xf, 0) == 0x8);
    st[3].digstat = FS19XX_DIGSTAT_DACRUN;
    st[1].ok = 0;
    CHECK(fs19xx_group_check(st, first, 0xf, 0) == 0x2);
    st[1].ok = 1;
    first[0].status = 0x0040;  // top left's own first reading differs from now
    CHECK(fs19xx_group_check(st, first, 0xf, 0) == 0x1);
    st[0].volctrl = 0xf4c0;    // a gain above the hard limit 243 read back
    CHECK(fs19xx_group_check(st, 0, 0xf, 0) & 0x1);
    st[0].volctrl = 0xf3c0;    // 243 itself is healthy (the protected cap; AudioLive allows it only under protection)
    CHECK(!(fs19xx_group_check(st, 0, 0xf, 0) & 0x1));

    // shut down: mute, power down, 35 ms, blocks off; then the status says down
    const uint64_t slept = m.slept_us;
    for (int i = 0; i < 4; ++i) CHECK(fs19xx_shutdown(&amps[i]) == 0 && amps[i].state == Fs19xxReady);
    CHECK(m.slept_us - slept == 4 * 35000ull);
    for (int i = 0; i < 4; ++i) {CHECK(fs19xx_read_status(&amps[i], &st[i]) == 0 && fs19xx_status_down(&st[i]) && !fs19xx_status_running(&st[i]));}
    CHECK(fs19xx_mute(&amps[0], 0) == Fs19xxErrState && m.amp[0].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE);   // not playing

    // started muted: no unmute until fs19xx_mute(.., 0)
    m.allow_power = 1;
    CHECK(fs19xx_start(&amps[0], 48000, 6144000, 160, 1) == 0 && amps[0].muted && m.amp[0].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE);
    CHECK(m.amp[0].reg[FS19XX_REG_VOLCTRL] == 0xa0c0 && fs19xx_mute(&amps[0], 0) == 0 && m.amp[0].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_UNMUTE);
    m.allow_power = 0;
    CHECK(fs19xx_mute(&amps[0], 1) == 0 && m.amp[0].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE);
    CHECK(fs19xx_shutdown(&amps[0]) == 0 && m.violations == 0);
}

static void testFailures(void)
{
    // four bus failures in the middle of a start: the amplifier is shut down again and marked failed
    CHECK(configure_all(0) == 0);
    read_back_all();
    m.allow_power = 1;
    m.nack_reg = FS19XX_REG_PWRCTRL; m.nack_writes = 4;   // the PWRCTRL power-up write of the start
    CHECK(fs19xx_start(&amps[0], 48000, 6144000, 160, 0) == Fs19xxErrBus && amps[0].state == Fs19xxFailed);
    m.allow_power = 0;
    CHECK(m.amp[0].reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN);
    CHECK(m.amp[0].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE && m.amp[0].reg[FS19XX_REG_SYSCTRL] == 0);
    // four bus failures while the OTP is unlocked: the shutdown locks it again before the power-down
    CHECK(configure_all(0) == 0);
    read_back_all();
    m.nack_reg = FS19XX_REG_PLLCTRL2; m.nack_writes = 4;   // PLLCTRL2
    unsigned w = m.writes;
    CHECK(fs19xx_start(&amps[0], 48000, 6144000, 160, 0) == Fs19xxErrBus && amps[0].state == Fs19xxFailed && !amps[0].otp_open);
    CHECK(m.amp[0].reg[FS19XX_REG_OTPACC] == 0 && (m.amp[0].reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN) && m.violations == 0);
    while (m.log[w].reg != FS19XX_REG_DACCTRL) ++w;
    CHECK(m.log[w + 1].reg == FS19XX_REG_OTPACC && m.log[w + 1].value == 0 && m.log[w + 2].reg == FS19XX_REG_PWRCTRL);
    // a shutdown whose mute write fails still powers down and switches the blocks off
    CHECK(configure_all(0) == 0);
    read_back_all();
    m.allow_power = 1;
    CHECK(fs19xx_start(&amps[1], 48000, 6144000, 160, 0) == 0);
    m.allow_power = 0;
    m.fail_reg = FS19XX_REG_DACCTRL;
    CHECK(fs19xx_shutdown(&amps[1]) == Fs19xxErrBus && amps[1].state == Fs19xxFailed);
    CHECK(m.amp[1].reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN && m.amp[1].reg[FS19XX_REG_SYSCTRL] == 0);
    m.fail_reg = -1;
    // the soft reset never completes (CHIPINI stays 0): configure fails, the amplifier stays down
    model_init();
    build_fsm(0);
    Fs19xxPreset p;
    fs19xx_init_amp(&amps[2], &bus, 0x34);
    CHECK(fs19xx_probe(&amps[2]) == 0 && fsm_find(fsm, fsm_size, 0x34, FS19XX_DEVID, &p) == 0);
    m.fail_reg = FS19XX_REG_PWRCTRL;   // the power-down write after each reset request fails
    CHECK(fs19xx_configure(&amps[2], &p) == Fs19xxErrTimeout && amps[2].state == Fs19xxFailed);
    m.fail_reg = -1;
    CHECK(m.violations == 0);
}

// ---- the boot path's bounded retry. Level 5 failed on 7 of pad2's 19 boots (2026-12-08..10): an amplifier's I2C interface flaps while
// it comes out of reset and while its preset moves it, and the first transfer that got no acknowledge ended the level (one REVID read:
// "not all four amplifiers answered"; six preset writes: "configuring an amplifier failed"). The other polls on this bus (DEVID, the
// level-6 status) already take such a failure; the boot path's operations do now too, each within a budget. A budget spent is the
// failure it was today: the amplifier absent, or the configure FAILED and the amplifier shut down.
static void testBootRetry(void)
{
    Fs19xx *a = &amps[0];

    // ---- REVID, polled like DEVID: every 5 ms, up to 100 ms
    // DEVID answered, the next transaction got no acknowledge (nd1-pad2-0606 06:07, bottom right): the poll 5 ms later answers
    model_init();
    m.amp[0].revid_nacks = 1;
    fs19xx_init_amp(a, &bus, 0x35);
    CHECK(fs19xx_probe(a) == Fs19xxOk && a->state == Fs19xxIdentified && a->devid == 0x2900 && a->revid == 0xb1);
    CHECK(a->reads == 3 && a->bus_errors == 1 && m.transfers == 3 && m.slept_us == 5000 && m.writes == 0);   // the failed poll is counted
    // a late DEVID and a late REVID: each its own budget
    model_init();
    m.amp[0].devid_nacks = 2; m.amp[0].revid_nacks = 3;
    fs19xx_init_amp(a, &bus, 0x35);
    CHECK(fs19xx_probe(a) == Fs19xxOk && a->revid == 0xb1 && a->reads == 7 && a->bus_errors == 5 && m.slept_us == 25000);
    // the budget's last poll answers (19 failed)
    model_init();
    m.amp[0].revid_nacks = 19;
    fs19xx_init_amp(a, &bus, 0x35);
    CHECK(fs19xx_probe(a) == Fs19xxOk && a->revid == 0xb1 && a->reads == 21 && a->bus_errors == 19 && m.slept_us == 95000);
    // REVID never answers: after the whole budget (DEVID, then 20 polls 5 ms apart) absent with today's bus error of one failed read
    model_init();
    m.amp[0].revid_dead = 1;
    fs19xx_init_amp(a, &bus, 0x35);
    CHECK(fs19xx_probe(a) == Fs19xxErrBus && a->state == Fs19xxAbsent && a->last_error == Fs19xxErrBus && a->revid == 0);
    CHECK(a->reads == 21 && a->bus_errors == 20 && m.transfers == 21 && m.slept_us == 100000 && m.writes == 0);
    CHECK(fs19xx_configure(a, &preset) == Fs19xxErrState && fs19xx_start(a, 48000, 6144000, 160, 0) == Fs19xxErrState);   // nothing to configure or start
    model_init();
    m.amp[0].revid_nacks = 1000;
    fs19xx_init_amp(a, &bus, 0x35);
    CHECK(fs19xx_probe(a) == Fs19xxErrBus && a->state == Fs19xxAbsent && a->reads == 21 && m.amp[0].revid_nacks == 980);   // 20 polls: no 21st

    // ---- the preset. One clean configure of the amplifier, for the counts (a try of a transfer is a write, a read, a transfer)
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk && a->state == Fs19xxReady && a->bus_errors == 1);   // the soft reset's own unacknowledged request
    const uint32_t writes = a->writes, reads = a->reads, errors = a->bus_errors;
    const unsigned transfers = m.transfers;
    const uint64_t slept = m.slept_us;

    // the speaker coefficient: no acknowledge once, the next try 10 ms later is taken; the failed try is counted
    one_amp(); m.nack_reg = FS19XX_REG_SPKCOEF; m.nack_writes = 1;
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk && a->state == Fs19xxReady);
    CHECK(a->writes == writes + 1 && a->reads == reads && a->bus_errors == errors + 1 && m.transfers == transfers + 1);
    CHECK(m.slept_us == slept + 10000 && m.amp[0].reg[FS19XX_REG_SPKCOEF] == 0x55 << 1 && count_writes(FS19XX_REG_SPKCOEF) == 2);
    const unsigned c = find_write(0, 0x35, FS19XX_REG_SPKCOEF);
    CHECK(!m.log[c].acked && m.log[c + 1].acked && m.log[c].value == m.log[c + 1].value);   // the same write again
    // a table's whole-register write: the same
    one_amp(); m.nack_reg = 0x1a; m.nack_writes = 1;
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk && a->state == Fs19xxReady && m.amp[0].reg[0x1a] == 1);
    CHECK(a->writes == writes + 1 && a->reads == reads && a->bus_errors == errors + 1 && m.transfers == transfers + 1 && m.slept_us == slept + 10000);
    // three times, the third retry taken: the budget is three retries (30 ms at most per transfer)
    one_amp(); m.nack_reg = 0x1a; m.nack_writes = 3;
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk && a->state == Fs19xxReady && m.amp[0].reg[0x1a] == 1);
    CHECK(a->writes == writes + 3 && a->reads == reads && a->bus_errors == errors + 3 && m.transfers == transfers + 3 && m.slept_us == slept + 30000);
    CHECK(count_writes(0x1a) == 4);
    // a field unit's read-modify-write read
    one_amp(); m.nack_reg = 0xbd; m.nack_reads = 1;
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk && a->state == Fs19xxReady && m.amp[0].reg[0xbd] == 0xa55f);
    CHECK(a->writes == writes && a->reads == reads + 1 && a->bus_errors == errors + 1 && m.transfers == transfers + 1 && m.slept_us == slept + 10000);
    // a wait's read: the retry answers, the wait is not missed
    one_amp(); m.nack_reg = 0xc0; m.nack_reads = 1;
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk && a->state == Fs19xxReady && a->waits_missed == 0);
    CHECK(a->writes == writes && a->reads == reads + 1 && a->bus_errors == errors + 1 && m.transfers == transfers + 1 && m.slept_us == slept + 10000);

    // ---- the budget spent. Each operation that gets no acknowledge again and again: the first try and three retries, 10 ms apart,
    // then the verdict one failed transfer has today (Fs19xxErrBus, configured FAILED), the amplifier shut down (powered down, muted,
    // the blocks off), no unit after it written, and nothing left to start. reads_before: the reads before the operation (the probe's
    // two and the soft reset's three, then the units' own); slept_before: the sleeps of the configure before it; written: the first
    // unit's register 0x1a (the synthetic table's units in order: 0x1a written whole, 0xbd read and written, a 2 ms delay, the wait
    // on 0xc0)
    const struct {int write, read; uint32_t reads_before; uint64_t slept_before; uint16_t written;} spent[] = {
        {FS19XX_REG_SPKCOEF, -1, 5, 0, 0},     // the speaker coefficient: the preset's first write
        {0x1a, -1, 6, 0, 0},                   // the first unit's whole-register write
        {-1, 0xbd, 7, 0, 1},                   // the second unit's read-modify-write read
        {-1, 0xc0, 9, 3000, 1},                // the wait's read (after the delay and the wait's own 1 ms)
    };
    for (unsigned i = 0; i < 4; ++i) {
        one_amp();
        m.fail_reg = spent[i].write; m.fail_read_reg = spent[i].read;
        CHECK(fs19xx_configure(a, &preset) == Fs19xxErrBus && a->state == Fs19xxFailed && a->last_error == Fs19xxErrBus);
        CHECK(fs19xx_start(a, 48000, 6144000, 160, 0) == Fs19xxErrState && fs19xx_mute(a, 0) == Fs19xxErrState);
        CHECK(a->reads == spent[i].reads_before + 3 + (spent[i].read < 0 ? 0 : 4));   // its four tries and three shutdown checks
        CHECK(count_writes((uint8_t)spent[i].write) == (spent[i].write < 0 ? 0u : 4u));   // its four tries, and no write past it
        CHECK(m.slept_us == 15000 + spent[i].slept_before + 30000 + FS19XX_STOP_WAIT_US);
        CHECK(m.amp[0].reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN && m.amp[0].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE &&
              m.amp[0].reg[FS19XX_REG_SYSCTRL] == 0);
        CHECK(m.amp[0].reg[0x1a] == spent[i].written && m.amp[0].reg[0x1c] == 0 && a->otp_unlocks == 0);   // the tables stopped at it
    }
    CHECK(m.amp[0].reg[0xbd] == 0xa55f);   // (the last case: the unit before the wait was written)
    // five in a row: still the first try and three retries (no fourth retry), the verdict the same
    one_amp(); m.nack_reg = FS19XX_REG_SPKCOEF; m.nack_writes = 5;
    CHECK(fs19xx_configure(a, &preset) == Fs19xxErrBus && a->state == Fs19xxFailed && count_writes(FS19XX_REG_SPKCOEF) == 4 && m.nack_writes == 1);
    CHECK(m.violations == 0);   // every try passed the safety invariants, like the clean writes
}

// ---- the read-back after a configure. Level 5 reads the six status registers of each amplifier once all four are configured
// (AudioSession.c level5 -> audio_amps_read -> fs19xx_read_status) and, on the base, failed closed on the first read that got no
// acknowledge. pad2, 2026-12-10 11:17: the top left amplifier, configured and powered down, did not answer status reads -> "level 5
// FAILED: a status read failed", all four held in reset, no speakers that boot; a later boot of the same image passed, 13:05). The
// read-back now takes each register again within the preset's budget, and a spent budget resets, probes and configures the amplifier
// once more before the second reading; a second spent budget fails closed. The hold of all four is AudioAmps.c's (amps_host.c); here it
// is the amplifier's own verdict. Every retry prints one line: the step, the attempt and the bus counters.
struct Counters {uint32_t reads, writes, errors; unsigned transfers; uint64_t slept;};
static struct Counters counters(const Fs19xx *a) {return (struct Counters){a->reads, a->writes, a->bus_errors, m.transfers, m.slept_us};}
// The counters moved by exactly this since `before` (every try is a transfer: transfers = reads + writes).
static int moved(const Fs19xx *a, struct Counters before, uint32_t reads, uint32_t writes, uint32_t errors, uint64_t slept_us)
{
    return a->reads == before.reads + reads && a->writes == before.writes + writes && a->bus_errors == before.errors + errors &&
           m.transfers == before.transfers + reads + writes && m.slept_us == before.slept + slept_us;
}
static unsigned count_resets(void)   // the soft reset requests in the write log
{
    unsigned n = 0;
    for (unsigned i = 0; i < m.writes; ++i) n += m.log[i].reg == FS19XX_REG_PWRCTRL && (m.log[i].value & FS19XX_PWRCTRL_I2CR);
    return n;
}
// The read-back's second attempt drove the reset line once, as the group's probe does (AudioAmps.c audio_amps_probe): the top left
// amplifier's line asserted, nothing transferred while it is held, released FS19XX_RESET_HOLD_US later, and the first access
// FS19XX_RESET_SETTLE_US after that: the probe's read of DEVID.
static int line_toggled(void)
{
    if (m.resets_n != 2 || m.rlog[0].address != 0x35 || m.rlog[0].release || m.rlog[1].release != 1) return 0;
    const unsigned k = m.rlog[1].transfers;
    return m.rlog[0].transfers == k && m.rlog[1].at - m.rlog[0].at == FS19XX_RESET_HOLD_US &&
           tat[k] - m.rlog[1].at == FS19XX_RESET_SETTLE_US && !twrite[k] && treg[k] == FS19XX_REG_DEVID;
}
#define LINE_US (FS19XX_RESET_HOLD_US + FS19XX_RESET_SETTLE_US)
static int reads_the_model(const Fs19xxStatus *st, const struct Amp *a)   // the six registers as the model holds them
{
    return st->ok && st->status == a->reg[FS19XX_REG_STATUS] && st->digstat == a->reg[FS19XX_REG_DIGSTAT] &&
           st->pwrctrl == a->reg[FS19XX_REG_PWRCTRL] && st->sysctrl == a->reg[FS19XX_REG_SYSCTRL] &&
           st->volctrl == a->reg[FS19XX_REG_VOLCTRL] && st->dacctrl == a->reg[FS19XX_REG_DACCTRL];
}
static int left_down(void)   // what a configure leaves: powered down, muted, the blocks off
{
    return (m.amp[0].reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN) && m.amp[0].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE &&
           m.amp[0].reg[FS19XX_REG_SYSCTRL] == 0;
}
static int nothing_to_start(Fs19xx *a) {return fs19xx_start(a, 48000, 6144000, 160, 0) == Fs19xxErrState && fs19xx_start_step(a, 160, 1) == Fs19xxErrState && fs19xx_mute(a, 0) == Fs19xxErrState;}
// One line per retry, in the order of level 5's own counter lines (writes, then reads): the step, the attempt, and the bus counters with
// what the step added. Under 200 characters.
static void retry_line(const Fs19xx *a, struct Counters before, const char *step, unsigned attempt, const char *what)
{
    char line[224];
    const int n = snprintf(line, sizeof line, "RETRY %#x %s %u: %s: writes %u (+%u), reads %u (+%u), bus errors %u (+%u), transfers %u (+%u), "
                    "slept %llu ms (+%llu)", a->address, step, attempt, what, a->writes, a->writes - before.writes, a->reads,
                    a->reads - before.reads, a->bus_errors, a->bus_errors - before.errors, m.transfers, m.transfers - before.transfers,
                    (unsigned long long)(m.slept_us / 1000), (unsigned long long)((m.slept_us - before.slept) / 1000));
    CHECK(n > 0 && (unsigned)n < 200);
    puts(line);
}

static void testReadBack(void)
{
    Fs19xx *a = &amps[0];
    Fs19xxStatus st;
    static uint16_t clean[256];

    // One clean configure of the top left amplifier for the counts: c.writes writes, c.reads reads (the probe's two among them), one bus
    // error (the reset request), cs of sleeps. Its read-back is six reads and nothing else: every register answered, the amplifier is down.
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk && a->state == Fs19xxReady);
    const struct Counters c = counters(a);
    const uint64_t cs = m.slept_us;
    const unsigned resets = count_resets();
    memcpy(clean, m.amp[0].reg, sizeof clean);
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk && reads_the_model(&st, &m.amp[0]) && fs19xx_status_down(&st) && !fs19xx_status_running(&st));
    CHECK(a->state == Fs19xxReady && moved(a, c, 6, 0, 0, 0) && count_resets() == resets);
    struct Counters b;

    // ---- (a) silent once after a good configure, then answering: level 5 passes on one retry. The failed try is counted, the next
    // comes 10 ms later, and nothing else moved: no reset, no write
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    b = counters(a);
    m.nack_reg = FS19XX_REG_STATUS; m.nack_reads = 1;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk && st.ok && reads_the_model(&st, &m.amp[0]) && fs19xx_status_down(&st) && a->state == Fs19xxReady);
    CHECK(moved(a, b, 7, 0, 1, 10000) && count_resets() == resets && m.violations == 0);
    retry_line(a, b, "read-back", 1, "STATUS unanswered once, taken again 10 ms later: answered");
    // each of the six registers is read within the budget
    static const uint8_t regs[FS19XX_STATUS_FIELDS] = {FS19XX_REG_STATUS, FS19XX_REG_DIGSTAT, FS19XX_REG_PWRCTRL, FS19XX_REG_SYSCTRL,
                                                       FS19XX_REG_VOLCTRL, FS19XX_REG_DACCTRL};
    for (unsigned i = 0; i < FS19XX_STATUS_FIELDS; ++i) {
        one_amp();
        CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
        b = counters(a);
        m.nack_reg = regs[i]; m.nack_reads = 1;
        CHECK(fs19xx_read_status(a, &st) == Fs19xxOk && reads_the_model(&st, &m.amp[0]) && fs19xx_status_down(&st));
        CHECK(moved(a, b, 7, 0, 1, 10000) && count_resets() == resets);
        char what[80];
        snprintf(what, sizeof what, "register 0x%02x unanswered once, taken again 10 ms later: answered", regs[i]);
        retry_line(a, b, "read-back", 1, what);
    }
    // the budget's last try answers (three unanswered)
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    b = counters(a);
    m.nack_reg = FS19XX_REG_STATUS; m.nack_reads = 3;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk && reads_the_model(&st, &m.amp[0]) && fs19xx_status_down(&st));
    CHECK(moved(a, b, 9, 0, 3, 30000) && count_resets() == resets);
    retry_line(a, b, "read-back", 1, "STATUS unanswered three times: the fourth try answered");
    // pad2's 11:17 shape: three of the six reads get no acknowledge (STATUS, DIGSTAT and DACCTRL), each is taken again
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    b = counters(a);
    m.fail_list[0] = (int)m.transfers; m.fail_list[1] = (int)m.transfers + 2; m.fail_list[2] = (int)m.transfers + 7; m.fail_list_n = 3;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk && reads_the_model(&st, &m.amp[0]) && fs19xx_status_down(&st) && a->state == Fs19xxReady);
    CHECK(moved(a, b, 9, 0, 3, 30000) && count_resets() == resets);
    retry_line(a, b, "read-back", 1, "three of six reads unanswered (pad2 11:17), each taken again: answered");

    // ---- (b) silent for the whole budget. The reset line once (10 ms asserted, 5 ms after the release), a probe and a configure;
    // answering then: level 5 passes. The second attempt is a configure's own transfers again (c.writes writes, c.reads reads, its one
    // bus error, cs of sleeps), after a first pass of four tries and before a second pass of six reads
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    b = counters(a);
    m.nack_reg = FS19XX_REG_STATUS; m.nack_reads = 4;   // the four tries of the first pass; the read after the second configure answers
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk && st.ok && reads_the_model(&st, &m.amp[0]) && fs19xx_status_down(&st) && a->state == Fs19xxReady);
    CHECK(moved(a, b, 9 + c.reads + 6, c.writes, 4 + c.errors, 30000 + LINE_US + cs) && count_resets() == resets + 1 && line_toggled());
    CHECK(!memcmp(m.amp[0].reg, clean, sizeof clean) && m.violations == 0);   // the same configuration again, every write safe
    CHECK(m.log[c.writes].reg == FS19XX_REG_PWRCTRL && m.log[c.writes].value == FS19XX_PWRCTRL_I2CR && !m.log[c.writes].acked &&   // the reset request,
          m.log[c.writes + 1].value == FS19XX_PWRCTRL_PWDN && m.log[c.writes + 2].reg == FS19XX_REG_SPKCOEF);                    // then the configure
    retry_line(a, b, "configure-again", 2, "STATUS silent through the budget: line, probe, configure: answered");
    // the whole first pass silent (six budgets, 180 ms): the same way back
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    b = counters(a);
    m.silent_before = (int)m.transfers + 4 * FS19XX_STATUS_FIELDS;   // six registers, four tries each: then it answers
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk && reads_the_model(&st, &m.amp[0]) && fs19xx_status_down(&st) && a->state == Fs19xxReady);
    CHECK(moved(a, b, 24 + c.reads + 6, c.writes, 24 + c.errors, 180000 + LINE_US + cs) && count_resets() == resets + 1 && line_toggled());
    CHECK(!memcmp(m.amp[0].reg, clean, sizeof clean) && m.violations == 0);
    m.silent_before = -1;
    retry_line(a, b, "configure-again", 2, "silent through six budgets (180 ms): line, probe, configure: answered");
    // after the second configure a register gets no acknowledge once more: taken again like any other (the second reading has the
    // budget too). The first pass is nine transfers, the second attempt a probe and a configure (c.writes + c.reads), then the second reading begins
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    b = counters(a);
    m.nack_reg = FS19XX_REG_STATUS; m.nack_reads = 4;
    m.fail_list[0] = (int)m.transfers + 9 + (int)(c.writes + c.reads); m.fail_list_n = 1;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk && reads_the_model(&st, &m.amp[0]) && fs19xx_status_down(&st) && a->state == Fs19xxReady);
    CHECK(moved(a, b, 9 + c.reads + 7, c.writes, 5 + c.errors, 40000 + LINE_US + cs) && count_resets() == resets + 1);
    retry_line(a, b, "configure-again", 2, "STATUS silent through the budget, then unanswered once more: answered");
    m.fail_list_n = 0;

    // ---- (c) silent through everything: fails closed. STATUS never answers: both budgets are spent around one reset line, probe and
    // configure (two reset requests in all, no third), the amplifier is Failed with the configuration a configure leaves (powered
    // down, muted, the blocks off), nothing starts it, and level 5 holds all four as on a failed read before
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    b = counters(a);
    m.fail_read_reg = FS19XX_REG_STATUS;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxErrBus && !st.ok && a->state == Fs19xxFailed && a->last_error == Fs19xxErrBus);
    CHECK(moved(a, b, 9 + c.reads + 9, c.writes, 8 + c.errors, 60000 + LINE_US + cs) && count_resets() == resets + 1);
    CHECK(left_down() && !memcmp(m.amp[0].reg, clean, sizeof clean) && m.violations == 0 && nothing_to_start(a));
    retry_line(a, b, "configure-again", 2, "STATUS silent through both budgets: FAILED closed");
    // a later read is an ordinary one: one try per register, no third configure
    struct Counters d = counters(a);
    CHECK(fs19xx_read_status(a, &st) == Fs19xxErrBus && !st.ok && a->state == Fs19xxFailed && moved(a, d, 6, 0, 1, 0) && count_resets() == resets + 1);
    m.fail_read_reg = -1;
    // the amplifier is gone (nothing answers any more): six budgets, the line is driven all the same (it is the board's), the probe's
    // 20 polls (100 ms) hear nothing: Absent, nothing written
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    b = counters(a);
    m.amp[0].present = 0;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxErrBus && !st.ok && a->state == Fs19xxAbsent && a->last_error == Fs19xxErrTimeout);
    CHECK(moved(a, b, 44, 0, 44, 180000 + LINE_US + 100000) && count_resets() == resets && m.resets_n == 2 && nothing_to_start(a));
    retry_line(a, b, "configure-again", 2, "amplifier gone: the probe after the line hears nothing: FAILED closed");
    m.amp[0].present = 1;
    // the second attempt's probe gets no answer (DEVID): Absent, nothing written past the line, no soft reset request
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    b = counters(a);
    m.nack_reg = FS19XX_REG_STATUS; m.nack_reads = 4; m.fail_read_reg = FS19XX_REG_DEVID;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxErrBus && !st.ok && a->state == Fs19xxAbsent && a->last_error == Fs19xxErrTimeout);
    CHECK(moved(a, b, 29, 0, 24, 30000 + LINE_US + 100000) && count_resets() == resets);
    CHECK(m.amp[0].reg[0x1a] == 0 && m.amp[0].reg[FS19XX_REG_PWRCTRL] == FS19XX_PWRCTRL_PWDN && nothing_to_start(a));   // reset, not configured
    retry_line(a, b, "configure-again", 2, "no DEVID after the line (100 ms): FAILED closed");
    // the second configure's first table write stays unanswered (its four tries): shut down, Failed, no second reading
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    b = counters(a);
    for (unsigned i = 0; i < 4; ++i) m.fail_list[i] = (int)m.transfers + (int)i;   // the four tries of the first pass's STATUS
    m.fail_list_n = 4;
    m.fail_reg = 0x1a;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxErrBus && !st.ok && a->state == Fs19xxFailed && a->last_error == Fs19xxErrBus);
    CHECK(moved(a, b, 18, 10, 9, 30000 + LINE_US + 15000 + 30000 + FS19XX_STOP_WAIT_US));
    CHECK(left_down() && m.amp[0].reg[0x1a] == 0 && m.amp[0].reg[0x1c] == 0 && count_resets() == resets + 1 && m.violations == 0 && nothing_to_start(a));
    retry_line(a, b, "configure-again", 2, "the second configure's write stays unanswered: FAILED closed");
    m.fail_reg = -1; m.fail_list_n = 0;

    // ---- (d) the earlier shapes stand (testBootRetry runs them), and a configure that failed on its preset's budget is not read
    // back: an ordinary read, no second attempt
    one_amp();
    m.fail_reg = 0x1a;
    CHECK(fs19xx_configure(a, &preset) == Fs19xxErrBus && a->state == Fs19xxFailed);
    b = counters(a);
    m.fail_reg = -1;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk && st.ok && a->state == Fs19xxFailed && moved(a, b, 6, 0, 0, 0) && count_resets() == resets);

    // ---- (e) the read-back is the first status read after a configure, and only that. After one that passed, or after a start, a
    // read that gets no acknowledge is one transfer as before (the level-6 poll keeps its own retry): no budget, no configure
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk && fs19xx_read_status(a, &st) == Fs19xxOk);
    b = counters(a);
    m.nack_reg = FS19XX_REG_STATUS; m.nack_reads = 1;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxErrBus && !st.ok && moved(a, b, 6, 0, 1, 0) && count_resets() == resets && a->state == Fs19xxReady);
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    m.allow_power = 1;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk && fs19xx_start(a, 48000, 6144000, 160, 0) == Fs19xxOk);   // read back first: a start needs it
    m.allow_power = 0;
    b = counters(a);
    m.nack_reg = FS19XX_REG_STATUS; m.nack_reads = 1;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxErrBus && moved(a, b, 6, 0, 1, 0) && count_resets() == resets && a->state == Fs19xxPlaying);

    // ---- four amplifiers as level 5 reads them: three answer and are down; the fourth is gone and fails closed on its own
    CHECK(configure_all(0) == 0);
    m.amp[3].present = 0;
    Fs19xxStatus st4[4];
    unsigned failed = 0;
    for (int i = 0; i < 4; ++i) if (fs19xx_read_status(&amps[i], &st4[i])) failed |= 1u << i;
    CHECK(failed == 0x8 && !st4[3].ok && amps[3].state == Fs19xxAbsent && nothing_to_start(&amps[3]));
    for (int i = 0; i < 3; ++i) CHECK(st4[i].ok && fs19xx_status_down(&st4[i]) && amps[i].state == Fs19xxReady);
    CHECK(m.resets_n == 2 && m.rlog[0].address == 0x36 && m.rlog[0].transfers == m.rlog[1].transfers);   // its line alone, once
    m.amp[3].present = 1;
    CHECK(m.violations == 0);
}

// ---- the second attempt is the reset line, not a soft reset (the review of 82d25ea6f, first finding). An amplifier whose status
// reads stay silent may have lost its I2C interface: a soft reset is a request over that interface and cannot reach such a chip, while
// the reset line brings it back as after power-on. The model's wedged amplifier answers nothing at all until its line is asserted.
static void testRecovery(void)
{
    Fs19xx *a = &amps[0];
    Fs19xxStatus st;
    static uint16_t clean[256];

    // one clean configure for the counts (c: its transfers and errors, cs: its sleeps)
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    const struct Counters c = counters(a);
    const uint64_t cs = m.slept_us;
    const unsigned resets = count_resets();
    memcpy(clean, m.amp[0].reg, sizeof clean);

    // the interface lost after a good configure: the whole first reading is silent (six budgets, 180 ms), then the line is driven
    // once (asserted 10 ms, released, 5 ms, then DEVID), the probe and the configure answer, the second reading too: Ok, down,
    // Ready, the same configuration in the model, and one soft reset request more (the second configure's own)
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    struct Counters b = counters(a);
    m.amp[0].wedged = 1;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk && st.ok && reads_the_model(&st, &m.amp[0]) && fs19xx_status_down(&st) && a->state == Fs19xxReady);
    CHECK(moved(a, b, 24 + c.reads + 6, c.writes, 24 + c.errors, 180000 + LINE_US + cs) && count_resets() == resets + 1 && line_toggled());
    CHECK(!memcmp(m.amp[0].reg, clean, sizeof clean) && !m.amp[0].wedged && m.violations == 0);
    CHECK(m.log[c.writes].reg == FS19XX_REG_PWRCTRL && m.log[c.writes].value == FS19XX_PWRCTRL_I2CR && m.log[c.writes + 2].reg == FS19XX_REG_SPKCOEF);
    // recovered, then STATUS unanswered once more: the second reading's budget takes it
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    b = counters(a);
    m.amp[0].wedged = 1; m.nack_reg = FS19XX_REG_STATUS; m.nack_reads = 1;   // (not spent while it is wedged: the second reading's)
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk && reads_the_model(&st, &m.amp[0]) && fs19xx_status_down(&st) && a->state == Fs19xxReady);
    CHECK(moved(a, b, 24 + c.reads + 7, c.writes, 25 + c.errors, 180000 + LINE_US + 10000 + cs) && line_toggled());

    // the line cannot be driven: nothing else is tried (no probe, no soft reset, no write); ErrBus, Failed, down and muted as its
    // configure left it; a later read is an ordinary one
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    b = counters(a);
    m.reset_fails = 1;
    m.nack_reg = FS19XX_REG_STATUS; m.nack_reads = 4;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxErrBus && !st.ok && a->state == Fs19xxFailed && a->last_error == Fs19xxErrBus);
    CHECK(moved(a, b, 9, 0, 4, 30000 + LINE_US) && count_resets() == resets && m.resets_n == 2);
    CHECK(left_down() && nothing_to_start(a));
    m.reset_fails = 0; m.nack_reg = -1;
    struct Counters d = counters(a);
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk && st.ok && moved(a, d, 6, 0, 0, 0) && m.resets_n == 2);

    // an owner that gave no reset line: the same first reading, then nothing can bring it back (ErrState), nothing tried
    one_amp_bare();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    b = counters(a);
    m.amp[0].wedged = 1;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxErrBus && a->state == Fs19xxFailed && a->last_error == Fs19xxErrState);
    CHECK(moved(a, b, 24, 0, 24, 180000) && m.resets_n == 0 && count_resets() == resets && nothing_to_start(a));
    // on that bus a transient is still taken again (the budget needs no line), and nothing is passed to a note callback
    one_amp_bare();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    b = counters(a);
    m.nack_reg = FS19XX_REG_STATUS; m.nack_reads = 1; m.notes_n = 0;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk && moved(a, b, 7, 0, 1, 10000) && m.notes_n == 0);

    // the line is driven and the chip answers the probe, but its reset never completes (the power-down write after each request is
    // not acknowledged): five tries (75 ms), the shut-down (its power-down write tried four times), Failed with the reset's own error
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    b = counters(a);
    m.amp[0].wedged = 1; m.fail_reg = FS19XX_REG_PWRCTRL;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxErrBus && !st.ok && a->state == Fs19xxFailed && a->last_error == Fs19xxErrTimeout);
    CHECK(moved(a, b, 32, 15, 38, 210000 + LINE_US + 75000 + FS19XX_STOP_WAIT_US) && line_toggled());
    CHECK(left_down() && nothing_to_start(a));
    m.fail_reg = -1;
    CHECK(m.violations == 0);
}

// ---- no start without the read-back (the review, second finding). A configure leaves the amplifier unchecked until its first
// fs19xx_read_status. The start's first step used to clear that mark and go on, so a caller that never read the status powered an
// amplifier up that had not been seen down with its configuration. An unchecked amplifier is refused now: nothing of the start is
// written, it is Failed (as a failed start leaves it: nothing else starts it in this bring-up), and it stays as its configure left it.
static void testUncheckedStart(void)
{
    Fs19xx *a = &amps[0];
    Fs19xxStatus st;

    // the synchronous start: refused; fs19xx_start's own error path shuts the amplifier down again (three safe writes, no power-up)
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    struct Counters b = counters(a);
    CHECK(fs19xx_start(a, 48000, 6144000, 160, 0) == Fs19xxErrState && a->state == Fs19xxFailed && a->last_error == Fs19xxErrState);
    CHECK(moved(a, b, 3, 3, 0, FS19XX_STOP_WAIT_US));
    CHECK(left_down() && m.amp[0].reg[FS19XX_REG_I2SCTRL] == 0x0003 && !m.amp[0].reg[FS19XX_REG_PLLCTRL1] && !m.amp[0].reg[FS19XX_REG_TSCTRL]);
    CHECK(m.amp[0].reg[FS19XX_REG_VOLCTRL] == 0xffc0 && m.violations == 0 && nothing_to_start(a));
    // the window is over: a later read is an ordinary one and finds it down
    struct Counters d = counters(a);
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk && st.ok && fs19xx_status_down(&st) && moved(a, d, 6, 0, 0, 0) && m.resets_n == 0);

    // the stepped start: its first step refuses and writes nothing at all
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    b = counters(a);
    CHECK(fs19xx_start_step(a, 160, 1) == Fs19xxErrState && a->state == Fs19xxFailed && a->last_error == Fs19xxErrState);
    CHECK(fs19xx_start_step(a, 160, 1) == Fs19xxErrState);
    CHECK(moved(a, b, 0, 0, 0, 0) && left_down() && m.amp[0].reg[FS19XX_REG_I2SCTRL] == 0x0003 && m.violations == 0);

    // read back, then started: as before (level 5 reads, level 7 starts)
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk && fs19xx_read_status(a, &st) == Fs19xxOk && fs19xx_status_down(&st));
    m.allow_power = 1;
    CHECK(fs19xx_start(a, 48000, 6144000, 160, 0) == Fs19xxOk && a->state == Fs19xxPlaying);
    m.allow_power = 0;
    // stopped and configured again (state Ready lets it): unchecked until the next read-back
    CHECK(fs19xx_shutdown(a) == Fs19xxOk && fs19xx_configure(a, &preset) == Fs19xxOk);
    CHECK(fs19xx_start(a, 48000, 6144000, 160, 0) == Fs19xxErrState && a->state == Fs19xxFailed);
    // a read-back that needed the second attempt ends the window too: the recovered amplifier may start
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    m.nack_reg = FS19XX_REG_STATUS; m.nack_reads = 4;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk && fs19xx_status_down(&st));
    m.allow_power = 1;
    CHECK(fs19xx_start(a, 48000, 6144000, 160, 0) == Fs19xxOk && a->state == Fs19xxPlaying);
    m.allow_power = 0;
    CHECK(m.violations == 0);
}

// ---- one line per retry at run time (the review, third finding). The core cannot print: it passes each retry to the owner through
// Fs19xxBus note (AudioBoard.cpp kBus hands the line to piano_audio_log, not behind its bus error line's limit of eight). A line
// names the address, the register and the try; every one is under 200 bytes (the model counts a longer one as a violation); a step
// passes at most 32 lines and then one closing line, and the next step starts afresh.
static int noted(const char *line, const char *part) {return strstr(line, part) != 0;}

static void testNotes(void)
{
    Fs19xx *a = &amps[0];
    Fs19xxStatus st;

    // a preset write taken again: one line
    one_amp(); m.notes_n = 0;
    m.nack_reg = FS19XX_REG_SPKCOEF; m.nack_writes = 1;
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    CHECK(m.notes_n == 1 && !strcmp(m.notes[0], "retry: 0x35 write of register 0x14 unanswered: taken again in 10 ms (try 1 of 3, the preset)"));
    // a preset read taken again three times: three lines, the tries in order
    one_amp(); m.notes_n = 0;
    m.nack_reg = 0xbd; m.nack_reads = 3;
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    CHECK(m.notes_n == 3 && !strcmp(m.notes[0], "retry: 0x35 read of register 0xbd unanswered: taken again in 10 ms (try 1 of 3, the preset)"));
    CHECK(noted(m.notes[1], "(try 2 of 3, the preset)") && noted(m.notes[2], "(try 3 of 3, the preset)") && !noted(m.notes[2], "try 2"));
    // a clean configure and a clean read-back: no line; the probe's polls are not retries: none either
    one_amp(); m.notes_n = 0;
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk && fs19xx_read_status(a, &st) == Fs19xxOk && m.notes_n == 0);
    model_init(); m.notes_n = 0; m.amp[0].devid_nacks = 3;
    fs19xx_init_amp(a, &bus, 0x35);
    CHECK(fs19xx_probe(a) == Fs19xxOk && m.notes_n == 0);

    // pad2's 11:17 shape: three of the six reads unanswered once, one line each, of the status read-back
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    m.notes_n = 0;
    m.fail_list[0] = (int)m.transfers; m.fail_list[1] = (int)m.transfers + 2; m.fail_list[2] = (int)m.transfers + 7; m.fail_list_n = 3;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk);
    CHECK(m.notes_n == 3 && !strcmp(m.notes[0], "retry: 0x35 read of register 0x00 unanswered: taken again in 10 ms (try 1 of 3, the status read-back)"));
    CHECK(noted(m.notes[1], "register 0x06 ") && noted(m.notes[1], "the status read-back") && noted(m.notes[2], "register 0x30 ") && noted(m.notes[2], "the status read-back"));
    m.fail_list_n = 0;

    // past the owner's eight: the interface is lost after a clean configure (one bus error so far), the first reading spends six
    // budgets (its 18 retries are all logged), the budget's own line follows, and the second reading's retry is logged too, the
    // 20th line, after 26 bus errors
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    m.notes_n = 0;
    m.amp[0].wedged = 1; m.nack_reg = FS19XX_REG_STATUS; m.nack_reads = 1;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk && fs19xx_status_down(&st));
    CHECK(m.notes_n == 20 && a->bus_errors == 27);
    CHECK(noted(m.notes[17], "register 0x30 ") && noted(m.notes[17], "try 3 of 3, the status read-back"));
    CHECK(!strcmp(m.notes[18], "retry: 0x35: the status read-back spent its budget: reset line 10 ms, probe, configure again"));
    CHECK(!strcmp(m.notes[19], "retry: 0x35 read of register 0x00 unanswered: taken again in 10 ms (try 1 of 3, the second status read-back)"));
    // a retry inside the second configure is of the configure again
    one_amp();
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    m.notes_n = 0;
    m.amp[0].wedged = 1; m.nack_reg = 0x1a; m.nack_writes = 1;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk);
    CHECK(m.notes_n == 20 && !strcmp(m.notes[19], "retry: 0x35 write of register 0x1a unanswered: taken again in 10 ms (try 1 of 3, the configure again)"));
    // an ordinary read (the read-back is over) that gets no acknowledge is one transfer: no retry, no line
    struct Counters b = counters(a);
    m.nack_reg = FS19XX_REG_STATUS; m.nack_reads = 1;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxErrBus && moved(a, b, 6, 0, 1, 0) && m.notes_n == 20);

    // bounded: a step passes its first 32 lines, then one closing line and no more; the next step starts afresh
    one_amp(); m.notes_n = 0;
    CHECK(fs19xx_configure(a, &preset) == Fs19xxOk);
    m.nack_reg = 0x1a;
    for (unsigned i = 0; i < 40; ++i) {m.nack_writes = 1; CHECK(fs19xx_unit(a, 0xf01a, (uint16_t)i) == Fs19xxOk);}   // each write: once unanswered
    CHECK(m.notes_n == 33 && a->bus_errors == 41);
    CHECK(!strcmp(m.notes[31], "retry: 0x35 write of register 0x1a unanswered: taken again in 10 ms (try 1 of 3, the preset)"));
    CHECK(!strcmp(m.notes[32], "retry: 0x35: 32 retries of this step logged: no more until the next step"));
    m.nack_reg = FS19XX_REG_STATUS; m.nack_reads = 1;
    CHECK(fs19xx_read_status(a, &st) == Fs19xxOk && m.notes_n == 34 && noted(m.notes[33], "the status read-back"));
    CHECK(m.violations == 0);
}


static int hex_is(const uint8_t d[32], const char *hex)
{
    for (unsigned i = 0; i < 32; ++i) {
        unsigned v;
        if (sscanf(hex + 2 * i, "%2x", &v) != 1 || v != d[i]) return 0;
    }
    return 1;
}

static void testIdentity(void)
{
    uint8_t d[32];
    audio_sha256("", 0, d);
    CHECK(hex_is(d, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    audio_sha256("abc", 3, d);
    CHECK(hex_is(d, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    const char *two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    audio_sha256(two, (uint32_t)strlen(two), d);
    CHECK(hex_is(d, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
    AudioSha256 s;
    static uint8_t a[1000];
    memset(a, 'a', sizeof a);
    audio_sha256_init(&s);
    for (int i = 0; i < 1000; ++i) audio_sha256_update(&s, a, sizeof a);
    audio_sha256_final(&s, d);
    CHECK(hex_is(d, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
    // byte-at-a-time and in one go agree across the 55/56/64-byte padding edges
    for (uint32_t n = 50; n < 130; ++n) {
        uint8_t one[32];
        audio_sha256(a, n, one);
        audio_sha256_init(&s);
        for (uint32_t i = 0; i < n; ++i) audio_sha256_update(&s, a + i, 1);
        audio_sha256_final(&s, d);
        CHECK(!memcmp(one, d, 32));
    }
    CHECK(hex_is(audio_preset_sha256, "ab060b8476065bd789f327f7f8e724a2e17d94e93a85e2e8aa4b4954ce88b90e") && AUDIO_PRESET_BYTES == 4348);
    static uint8_t fake[AUDIO_PRESET_BYTES];
    CHECK(!audio_preset_is_stock(fake, sizeof fake) && !audio_preset_is_stock(fake, 4347) && !audio_preset_is_stock(0, 4348));
}

int main(void)
{
    testBasics();
    testIdentity();
    testProbe();
    testContainer();
    testConfigure();
    testHostilePreset();
    testStartStop();
    testFailures();
    testBootRetry();
    testReadBack();
    testRecovery();
    testUncheckedStart();
    testNotes();
    printf("PASS fs19xx: %u checks\n", checks);
    return 0;
}
