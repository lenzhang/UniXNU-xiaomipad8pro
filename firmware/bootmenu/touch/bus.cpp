// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos, Nt36536Protocol.h and ErhaiTouch.c.
// See NOTICE-full-picker-1227.md. Routing and bus limits from Se2Bus.h and
// docs/drivers/touch.md section 2 of Piano.
#include "panel.h"
#include "controller.h"
#include "engine.h"
#include "TouchSpiTlmm.h"
#include "PianoTouchCalibration.h"
#include "TouchFirmware.h"

static touch_spi spi;

static inline void touch_delay_us(unsigned us)
{
    uint64_t hz;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    const auto start = touch_cntvct();
    const auto ticks = (hz * us + 999999) / 1000000;
    while (touch_cntvct() - start < ticks) {}
}

static void barrier() { touch_spi_barrier(&spi); }

static uint64_t now_us()
{
    uint64_t hz;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    const auto ticks = touch_cntvct();
    return ticks / hz * 1000000 + ticks % hz * 1000000 / hz;
}

// The engine's registers and buffers. QUP and SMMU are identity mapped as
// device memory (MemoryMapLib.c); the clock controller is not, so its clocks
// go through the firmware's driver (pogo_uefi_platform.c).
static uint32_t engine_read(uint64_t address)
{
    uint32_t value;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb sy" : "=r"(value) : "r"(address) : "memory");
    return value;
}

static void engine_write(uint64_t address, uint32_t value)
{
    // Never from the zero register: the hypervisor emulates the SMMU.
    __asm__ volatile("dsb sy\n\tstr %w0, [%1]\n\tdsb sy" :: "r"(value), "r"(address) : "memory");
}

static void engine_cache(void *bytes, size_t size, bool drop)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = 4ull << ((ctr >> 16) & 15), end = uintptr_t(bytes) + size;
    for (uintptr_t at = uintptr_t(bytes) & ~(line - 1); at < end; at += line) {
        if (drop) __asm__ volatile("dc civac, %0" :: "r"(at) : "memory");
        else __asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static unsigned engine_open()
{
    static const EngineIo tablet = {engine_read, engine_write, touch_delay_us, now_us, engine_cache,
                                    piano_touch_clock, piano_touch_clock_on};
    return engineOpen(tablet);
}

// Nt36532.h supplies complete chip-select windows. Reads send an offset
// and zero dummy byte. The rest are pure receive, with MOSI held low.
static int transfer(void *, const uint8_t *tx, uint8_t *rx, uint32_t length)
{
    touch_spi_begin(&spi);
    int high = 0;
    touch_spi_set(&spi, TOUCH_SPI_MOSI, 0);
    if (rx) {
        touch_spi_write_byte(&spi, tx[0], &high, 0);
        touch_spi_write_byte(&spi, 0, &high, 0);
        touch_spi_pace(&spi);
        for (uint32_t i = 2; i < length; ++i)
            rx[i] = touch_spi_read_byte(&spi);
    } else {
        for (uint32_t i = 0; i < length; ++i)
            touch_spi_write_byte(&spi, tx[i], &high, 1);
    }
    touch_spi_end(&spi);
    return 0;
}

PanelBus &pianoPanel()
{
    using namespace pianotouch;
    static PanelBus bus = {{}, barrier, touch_delay_us, now_us, transfer,
                           engine_open, engineTransfer, engineClose,
                           {csot, sizeof csot}, {boe, sizeof boe},
                           kUnitCalibrationPresent ? &kUnitCalibration : nullptr, kUnitInvertYOverride};
    uint64_t hz;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    spi.half_cycle_ticks = touch_spi_half_cycle_ticks(hz, 19200000);
    for (unsigned i = 0; i < kPins; ++i)
        bus.page[i] = reinterpret_cast<volatile uint32_t *>(kTlmm + kGpio[i] * 0x1000);
    for (unsigned i = kMiso; i <= kCs; ++i)
        spi.regs[i] = bus.page[i];
    return bus;
}
