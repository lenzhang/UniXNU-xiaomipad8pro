// SPDX-License-Identifier: BSD-2-Clause-Patent
// The panel's reports through QUP1's serial engine 2, as PianoTouch.cpp reads
// them: geniUp, geniLoopback and busXfer there, with the same SE DMA, rate,
// mode and chip-select window. New here: what was found is put back.
#include "engine.h"
#include "SmmuBypass.h"
#include "Nt36532.h"
#include "Se2Bus.h"
extern "C" {
#include "GeniSpi.h"
}

namespace {
using namespace pianotouch;
constexpr uint32_t Hz = 9600000;                 // PianoTouch's piano-touch-khz default
constexpr uint32_t Delays = 0x278;               // chip-select and word delays
constexpr unsigned IdleUs = 2000, SyncUs = 10000;
constexpr size_t Align = 256, Buffer = kMaxFrame; // whole cache lines, and nobody else's
constexpr unsigned Probe = 1024;                 // bytes on the wire that measure the rate
static_assert(Buffer % Align == 0);

// Configuration only, in the order it goes back. Commands, FIFOs and
// write-one-to-clear registers are not state.
constexpr uint16_t kConfig[] = {
    SE_GSI_EVENT_EN, GENI_OUTPUT_CTRL, SE_GENI_CGC_CTRL, SE_DMA_GENERAL_CFG, SE_GENI_DMA_MODE_EN,
    SE_GENI_CLK_SEL, GENI_SER_M_CLK_CFG, Delays, SE_GENI_BYTE_GRAN,
    SE_GENI_TX_PACKING_CFG0, SE_GENI_TX_PACKING_CFG1, SE_GENI_RX_PACKING_CFG0, SE_GENI_RX_PACKING_CFG1,
    SE_SPI_CPHA, SE_SPI_LOOPBACK, SE_SPI_CPOL, SE_SPI_DEMUX_OUTPUT_INV, SE_SPI_DEMUX_SEL, SE_SPI_TRANS_CFG,
    SE_SPI_WORD_LEN, SE_SPI_TX_TRANS_LEN, SE_SPI_RX_TRANS_LEN, SE_GENI_RX_WATERMARK_REG,
    SE_GENI_RX_RFR_WATERMARK_REG, SE_GENI_M_IRQ_EN, SE_GENI_S_IRQ_EN, SE_IRQ_EN,
};
constexpr unsigned kConfigs = sizeof kConfig / sizeof *kConfig;

const EngineIo *io;
geni_spi spi;
SmmuBypass stream;
uint32_t found[kConfigs];
bool clocked, saved;
uint64_t deadline;
uint8_t memory[2 * Buffer + Align], pattern[Probe], answer[Probe];

uint32_t seRead(void *base, uint32_t reg) { return io->read(uint64_t(uintptr_t(base)) + reg); }
void seWrite(void *base, uint32_t reg, uint32_t v) { io->write(uint64_t(uintptr_t(base)) + reg, v); }
void delay(void *, unsigned us) { io->delayUs(us); }
void clean(void *, void *p, size_t n) { io->cache(p, n, false); }
void drop(void *, void *p, size_t n) { io->cache(p, n, true); }
uint32_t smmuRead(uint32_t at) { return io->read(kSmmu + at); }
void smmuWrite(uint32_t at, uint32_t v) { io->write(kSmmu + at, v); }
bool expired() { return io->nowUs() >= deadline; }

bool idle(unsigned us)
{
    const uint64_t start = io->nowUs();
    while (io->read(kSe2 + SE_GENI_STATUS) & GENI_STATUS_M_ACTIVE) {
        if (io->nowUs() - start >= us) return false;
        io->delayUs(1);
    }
    return true;
}

int transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
    if (!idle(IdleUs)) return GENI_ERR_TIMEOUT;
    // Each poll waits one microsecond: twice the wire time and a margin.
    spi.poll_limit = length * 16 / (Hz / 1000000) + 1000;
    const int rc = rx && tx ? geni_spi_write_read(&spi, tx, 2, rx + 2, length - 2) :
                              geni_spi_transfer(&spi, tx, nullptr, length, 0);
    // DMA done comes before the last bit has left.
    return rc ? rc : idle(IdleUs) ? 0 : GENI_ERR_TIMEOUT;
}

unsigned start()
{
    const uint32_t hz = io->clock(true);
    clocked = hz != 0;
    if (!clocked || !io->clockOn()) return EngineClocks;

    spi = {};
    spi.se = {reinterpret_cast<void *>(uintptr_t(kSe2)), seRead, seWrite, delay};
    spi.wrapper = {reinterpret_cast<void *>(uintptr_t(kQup1)), seRead, seWrite, delay};
    if (geni_spi_read_info(&spi) || spi.info.protocol != GENI_PROTO_SPI ||
        (spi.info.geni_status & (GENI_STATUS_M_ACTIVE | (1u << 12))))
        return EngineState;

    if (!stream.plan(kQup1Stream, kSmmuBytes, smmuRead)) return EnginePlan;
    for (unsigned i = 0; i < kConfigs; ++i) found[i] = io->read(kSe2 + kConfig[i]);
    saved = true;
    deadline = io->nowUs() + SyncUs;
    if (!stream.apply(kQup1Stream, smmuRead, smmuWrite, expired)) return EngineStream;

    uint8_t *const buffer = memory + (Align - uintptr_t(memory) % Align) % Align;
    spi.use_dma = 1;
    spi.poll_only = 2; // the kernel's piano-touch-seirq=2: outputs on, polled
    spi.caller_recovers = 1;
    spi.dma = {nullptr, clean, drop, drop, buffer, buffer + Buffer, uintptr_t(buffer), uintptr_t(buffer) + Buffer, Buffer};
    if (geni_spi_init(&spi) || geni_spi_set_clock(&spi, Hz, hz, 0)) return EngineSetup;
    io->write(kSe2 + Delays, 0);

    // The engine to itself, with the pins still ours: clocks, mode and DMA
    // work, and the time on the wire is the rate whatever the clock tree says.
    for (unsigned i = 0; i < Probe; ++i) pattern[i] = uint8_t(i ? 0xa5 ^ (i * 37) : 0);
    geni_spi_setup(&spi, GENI_SPI_LOOP, 0);
    spi.poll_limit = 5000;
    const uint64_t before = io->nowUs();
    const int rc = geni_spi_transfer(&spi, pattern, answer, Probe, 0);
    const uint64_t us = io->nowUs() - before;
    if (rc || !idle(IdleUs)) return EngineLoopback;
    geni_spi_setup(&spi, 0, 0);
    for (unsigned i = 0; i < Probe; ++i)
        if (answer[i] != pattern[i]) return EngineLoopback;
    return us < uint64_t(Probe) * 8 * 1000000 / Hz * 3 / 4 ? EngineRate : EngineReady;
}
} // namespace

unsigned engineOpen(const EngineIo &tablet)
{
    io = &tablet;
    const unsigned step = start();
    if (step) engineClose();
    return step;
}

// One chip-select window: the offset and its dummy byte, then receive only.
int engineTransfer(void *, const uint8_t *tx, uint8_t *rx, uint32_t length)
{
    // An access with a branch off stalls the bus (PianoTouch::se2Clocked).
    if (!io || !clocked || !io->clockOn() || length < 2) return GENI_ERR_IO;
    return transfer(tx, rx, length);
}

void engineClose()
{
    if (!io) return;
    const bool reachable = clocked && io->clockOn();
    if (reachable && saved && !idle(IdleUs)) {
        io->write(kSe2 + SE_GENI_M_CMD_CTRL_REG, GENI_M_CMD_CANCEL);
        if (!idle(IdleUs)) {
            io->write(kSe2 + SE_GENI_M_CMD_CTRL_REG, GENI_M_CMD_ABORT);
            (void)idle(IdleUs);
        }
        io->write(kSe2 + SE_DMA_TX_FSM_RST, 1);
        io->write(kSe2 + SE_DMA_RX_FSM_RST, 1);
    }
    deadline = io->nowUs() + SyncUs;
    stream.undo(smmuRead, smmuWrite, expired);
    if (reachable && saved) {
        constexpr uint16_t latches[] = {SE_GENI_M_IRQ_CLEAR, SE_GENI_S_IRQ_CLEAR, SE_DMA_TX_IRQ_CLR, SE_DMA_RX_IRQ_CLR};
        for (const auto latch : latches) io->write(kSe2 + latch, ~0u);
        for (unsigned i = 0; i < kConfigs; ++i) io->write(kSe2 + kConfig[i], found[i]);
    }
    if (clocked) io->clock(false);
    clocked = saved = false;
    io = nullptr;
}
