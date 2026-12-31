// SPDX-License-Identifier: BSD-2-Clause-Patent
// touch/engine.cpp against a model of SE2, its DMA, the apps SMMU and the
// clocks, with the values macOS found on tablet 1 (docs/drivers/touch.md):
// each fault is survived, everything goes back, and nothing is touched while
// its clock is off.
#include "touch/engine.h"
#include "touch/SmmuBypass.h"
#include "Nt36532.h"
#include "Se2Bus.h"
extern "C" {
#include "GeniSpi.h"
}
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>
using namespace pianotouch;

#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return false; } } while (0)

enum Fault {
    none, noClock, notSpi, busy, smmuOld, smmuFull, smmuTaken, smmuBypassed, smmuDeaf, noLoop, garbled, fast, stuck,
    later, clockLost, deaf, faults
};
static const char *names[] = {
    "reads", "no-clock", "not-spi", "engine-busy", "smmu-geometry", "smmu-full", "stream-taken", "stream-bypassed",
    "smmu-write-ignored", "loopback-dead", "loopback-garbled", "clock-too-fast", "never-idle",
    "stuck-later", "clock-lost", "sync-timeout"
};
static Fault fault;
static std::map<uint32_t, uint32_t> se, smmu;
static uint64_t us, doneAt, errors;
static bool clockOn, hurt;
static unsigned clockGets, clockPuts;
static uint32_t command, txLen, rxLen, txStat, rxStat;
static std::vector<uint8_t> sent, answer;
constexpr unsigned Pages = 128, Banks = 83, Groups = 127;

static bool passes()
{
    for (unsigned i = 0; i < Groups; ++i) {
        const uint32_t match = smmu[0x800 + 4 * i], to = smmu[0xc00 + 4 * i];
        if (!(match >> 31) || ((match ^ kQup1Stream) & 0x7fff & ~(match >> 16))) continue;
        if (((to >> 16) & 3) == 1) return true;
        const unsigned b = to & 255;
        return !(smmu[(Pages + b) * 4096] & 1) && (smmu[0x1800 + 4 * b] & 1) && smmu[0x1000 + 4 * b] == 0x10000;
    }
    return false;
}

static void run()
{
    const uint32_t op = command >> 27;
    if (!op || ((op & 1) && !txLen) || ((op & 2) && !rxLen)) return;
    const auto at = [](uint32_t low) { return reinterpret_cast<uint8_t *>(uintptr_t(uint64_t(se[low + 4]) << 32 | se[low])); };
    const uint32_t bytes = op & 1 ? txLen : rxLen;
    const uint32_t divider = se[GENI_SER_M_CLK_CFG] >> 4, hz = fault == fast ? 100000000 : 19200000;
    if (!divider || !(se[SE_GENI_DMA_MODE_EN] & 1) || se[0x278] ) hurt = true;
    doneAt = us + uint64_t(bytes) * 8 * divider * 1000000 / hz;
    const bool loop = se[SE_SPI_LOOPBACK] & 1;
    if (!passes()) {
        txStat = rxStat = GENI_DMA_AHB_ERR;
    } else if (fault == stuck || (loop && fault == noLoop) || (!loop && fault == later && op == 2)) {
        doneAt = ~0ull; // never
    } else {
        if (op & 1) {
            std::vector<uint8_t> out(at(SE_DMA_TX_PTR_L), at(SE_DMA_TX_PTR_L) + txLen);
            if (loop) memcpy(at(SE_DMA_RX_PTR_L), out.data(), rxLen);
            else sent.insert(sent.end(), out.begin(), out.end());
            if (loop && fault == garbled) at(SE_DMA_RX_PTR_L)[7] ^= 1;
        } else {
            for (uint32_t i = 0; i < rxLen; ++i) at(SE_DMA_RX_PTR_L)[i] = i < answer.size() ? answer[i] : 0;
        }
        txStat = op & 1 ? GENI_DMA_DONE : 0;
        rxStat = op & 2 ? GENI_DMA_DONE : 0;
        se[SE_DMA_TX_LEN_IN] = txLen;
        se[SE_DMA_RX_LEN_IN] = rxLen;
    }
    command = txLen = rxLen = 0;
}

static uint32_t rd(uint64_t a)
{
    if (a >= kSmmu && a < kSmmu + kSmmuBytes) {
        const uint32_t r = uint32_t(a - kSmmu);
        if (r == 0x74) return fault == deaf ? 1 : 0;
        return smmu[r];
    }
    hurt |= !clockOn; // the bus would stall
    if (a == kQup1 + QUPV3_HW_VER_REG) return 0x40000000;
    hurt |= a < kSe2 || a >= kSe2 + kSe2Bytes;
    const uint32_t r = uint32_t(a - kSe2);
    const bool active = us < doneAt;
    if (r == SE_GENI_STATUS) return fault == busy || active;
    if (r == SE_DMA_TX_IRQ_STAT) return active ? 0 : txStat;
    if (r == SE_DMA_RX_IRQ_STAT) return active ? 0 : rxStat;
    return se[r];
}

static void wr(uint64_t a, uint32_t v)
{
    if (a >= kSmmu && a < kSmmu + kSmmuBytes) {
        const uint32_t r = uint32_t(a - kSmmu);
        if (fault == smmuDeaf && r == 0xc00 + 4 * 5) return;
        if (r != 0x68 && r != 0x70) smmu[r] = v;
        return;
    }
    hurt |= !clockOn || a < kSe2 || a >= kSe2 + kSe2Bytes;
    const uint32_t r = uint32_t(a - kSe2);
    switch (r) {
    case SE_GENI_M_IRQ_CLEAR: case SE_GENI_S_IRQ_CLEAR: return;
    case SE_DMA_TX_IRQ_CLR: txStat &= ~v; return;
    case SE_DMA_RX_IRQ_CLR: rxStat &= ~v; return;
    case SE_GENI_M_CMD0: command = v; return;
    case SE_GENI_M_CMD_CTRL_REG: if (fault != stuck) doneAt = 0; ++errors; return;
    case SE_DMA_TX_FSM_RST: case SE_DMA_RX_FSM_RST: return;
    case SE_DMA_TX_LEN: txLen = v; run(); return;
    case SE_DMA_RX_LEN: rxLen = v; run(); return;
    }
    se[r] = v;
}

static const EngineIo tablet = {
    rd, wr, [](unsigned d) { us += d; }, [] { return us += 1; }, [](void *, size_t, bool) {},
    [](bool on) -> uint32_t {
        ++(on ? clockGets : clockPuts);
        clockOn = on && fault != noClock;
        return clockOn ? 19200000 : 0;
    },
    [] { return clockOn; },
};

static bool replay(Fault which)
{
    fault = which;
    se.clear();
    smmu.clear();
    us = 1000;
    doneAt = errors = clockGets = clockPuts = 0;
    command = txLen = rxLen = txStat = rxStat = 0;
    clockOn = hurt = false;
    sent.clear();
    se[GENI_FW_REVISION_RO] = which == notSpi ? 0x302 : 0x102;
    se[GENI_IF_DISABLE_RO] = 1;
    se[SE_HW_PARAM_0] = 0x20102864;
    se[GENI_SER_M_CLK_CFG] = 0x41; // anything but ours
    se[0x278] = 0x1234;
    se[SE_IRQ_EN] = 0xf;
    smmu[0x20] = 0x40000000 | Groups;
    smmu[0x24] = (6u << 28) | Banks | (which == smmuOld ? 1u << 31 : 0);
    smmu[0x28] = 1u << 12;
    for (unsigned i = 0; i < (which == smmuFull ? Groups : 5); ++i) {
        smmu[0x800 + 4 * i] = 0x80000000 | (0x400 + i);
        smmu[0xc00 + 4 * i] = i % Banks;
        smmu[(Pages + i % Banks) * 4096] = 1;
    }
    smmu[(Pages + 81) * 4096] = 1; // the highest one we may take is in use
    if (which == smmuTaken || which == smmuBypassed) {
        smmu[0x800 + 4 * 9] = 0x80000000 | kQup1Stream;
        smmu[0xc00 + 4 * 9] = which == smmuBypassed ? 1u << 16 : 3;
        smmu[(Pages + 3) * 4096] = 1;
    }
    const auto seFound = se, smmuFound = smmu;
    const auto same = [](const auto &now, const auto &before) {
        for (const auto &[r, v] : now) {
            const auto i = before.find(r);
            if ((i == before.end() ? 0 : i->second) != v &&
                !(r == GENI_FORCE_DEFAULT_REG || (r >= SE_DMA_TX_PTR_L && r <= SE_DMA_RX_LEN_IN))) {
                printf("  register %#x: %#x, found %#x\n", r, v, i == before.end() ? 0 : i->second);
                return false;
            }
        }
        return true;
    };

    const uint64_t before = us;
    const unsigned step = engineOpen(tablet);
    const uint64_t opened = us - before;
    static const std::map<Fault, unsigned> refused = {
        {noClock, EngineClocks}, {notSpi, EngineState}, {busy, EngineState}, {smmuOld, EnginePlan}, {smmuFull, EnginePlan},
        {smmuTaken, EnginePlan}, {smmuDeaf, EngineStream}, {deaf, EngineStream}, {noLoop, EngineLoopback},
        {garbled, EngineLoopback}, {fast, EngineRate}, {stuck, EngineLoopback}};
    const auto want = refused.find(which);
    CHECK(step == (want == refused.end() ? 0 : want->second));
    CHECK(opened < 40000);
    if (!step) {
        CHECK(se[GENI_SER_M_CLK_CFG] == 0x21 && !se[0x278] && se[SE_IRQ_EN] && !se[SE_SPI_CPHA] && !se[SE_SPI_CPOL]);
        if (which != smmuBypassed) CHECK(smmu[0x800 + 4 * 5] == 0x800000a3 && smmu[0xc00 + 4 * 5] == 80);
        // The transaction of Nt36532.h's readFrame: page select, then one
        // window with the offset, a dummy and 5448 bytes of the event buffer.
        answer.resize(5448);
        for (unsigned i = 0; i < answer.size(); ++i) answer[i] = uint8_t(i * 7 + 1);
        static uint8_t tx[8192], rx[8192];
        tx[0] = 0x00;
        if (which == clockLost) clockOn = false;
        const uint64_t start = us;
        const int rc = engineTransfer(nullptr, tx, rx, 5450);
        if (which == later || which == clockLost) {
            CHECK(rc && us - start < 20000);
        } else {
            CHECK(!rc && sent == (std::vector<uint8_t>{0, 0}) && !memcmp(rx + 2, answer.data(), answer.size()));
            CHECK(us - start >= 4540 && us - start < 5200);
            const uint8_t page[] = {0xff, 0x11, 0xc4};
            CHECK(!engineTransfer(nullptr, page, nullptr, 3) && sent.size() == 5 && sent[2] == 0xff && sent[4] == 0xc4);
        }
        engineClose();
    }
    CHECK(!hurt && !clockOn && clockGets == 1 && clockPuts <= 1);
    if (which != clockLost) CHECK(same(se, seFound));
    CHECK(same(smmu, smmuFound));
    CHECK(engineTransfer(nullptr, answer.data(), nullptr, 2)); // closed
    printf("PASS engine %s: step %u, %llu us to open\n", names[which], step, (unsigned long long)opened);
    return true;
}

int main()
{
    int failures = 0;
    for (unsigned i = 0; i < faults; ++i) failures += !replay(Fault(i));
    return failures != 0;
}
