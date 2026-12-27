// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4 drivers/common/tlmm/Sm8750TlmmPins.h.
// Changed here: PianoIrq.h's TLMM constants; an output's first level (GPIO99 starts high); takeInput() for the Hall sensors
// and the interrupt line; the register-pointer read is dropped (the SC96231's addresses are 16 bits, Sc96231Regs.h).
// TLMM pins a driver drives itself through their register pages: a single pin, and a software I2C bus
// (Sm8750TimedI2c.h) open drain on two of them, both taken for the life of the driver.
#pragma once
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <PianoIrq.h>
#include "Sm8750TimedI2c.h"

namespace pianopen {
namespace {

// TLMM CTL (pinctrl-sm8750.c PINGROUP): pull 1:0, function 5:2, drive strength 8:6, output enable 9,
// eGPIO present 11, eGPIO apps enable 12. IO: input level bit 0, output value bit 1.
constexpr uint32_t kCtlPullUp = 3, kCtlFunction = 0xfu << 2, kCtlConfig = 0x3ffu, kCtlOutputEnable = 1u << 9,
                   kCtlEgpioPresent = 1u << 11, kCtlEgpioEnable = 1u << 12;
constexpr uint32_t kIoOutHigh = 1u << 1;
constexpr uint32_t kStretchNs = 1000000;   // a clock held low this long ends the transfer

// Each UM10204 minimum gets two ticks more: one for the truncation of the conversion, one for a counter read that
// lags its edge. A device that documents longer clock stretches passes its own bound.
inline sm8750i2c::I2cTiming i2cTiming(const uint32_t (&ns)[8], uint32_t stretchNs = kStretchNs)
{
    uint64_t t[9];
    for (unsigned i = 0; i < 8; ++i) {
        nanoseconds_to_absolutetime(ns[i], &t[i]);
        t[i] += 2;
    }
    nanoseconds_to_absolutetime(stretchNs, &t[8]);
    return {t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7], t[8]};
}

struct Gpio {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *regs = nullptr;
    unsigned number = 0;
    uint32_t ctl = 0, io = 0;   // as found when the pin was taken
    bool driven = false;        // takeOutput() until restore()
    bool taken = false;         // takeInput() until restore()

    bool open(uint64_t tlmm, unsigned n)
    {
        if (map) return true;
        IODeviceMemory *memory = IODeviceMemory::withRange(tlmm + n * uint64_t(pianoirq::tlmm::kStride),
                                                           pianoirq::tlmm::kStride);
        map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(memory);
        if (!map) return false;
        regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        number = n;
        return true;
    }
    void snapshot()
    {
        ctl = regs[0];
        io = regs[1];
    }
    bool high() const { return regs[1] & 1; }
    // Strongly ordered memory and a barrier: the write has reached the pin when this returns.
    void write(unsigned word, uint32_t value)
    {
        regs[word] = value;
        __builtin_arm_dsb(0xf);
    }
    // GPIO function, output, its level set before the output is enabled so the line never glitches; an eGPIO pin
    // with the apps enable bit set, as for an I2C line.
    void takeOutput(bool level)
    {
        write(1, level ? kIoOutHigh : 0);
        write(0, (ctl & ~kCtlConfig) | kCtlOutputEnable | ((ctl & kCtlEgpioPresent) ? kCtlEgpioEnable : 0u));
        driven = true;
    }
    // GPIO function, input with the pull-up, the strength bits cleared (2 mA, as the board's DTS has them).
    void takeInput()
    {
        write(0, (ctl & ~kCtlConfig) | kCtlPullUp | ((ctl & kCtlEgpioPresent) ? kCtlEgpioEnable : 0u));
        taken = true;
    }
    void set(bool level)
    {
        if (driven) write(1, level ? kIoOutHigh : 0);
    }
    void restore()
    {
        if (!driven && !taken) return;
        if (driven) write(1, io & kIoOutHigh);
        write(0, ctl);
        driven = taken = false;
    }
    void close()
    {
        OSSafeReleaseNULL(map);
        regs = nullptr;
        driven = taken = false;
    }
};

// GPIO function, input with the pull-up: an open-drain line released high; output enable pulls it low. A pin the
// island TLMM can own (eGPIO) is driven by the apps TLMM only with its apps enable bit set, which is what the Linux
// pin controller does when it muxes such a pin (pinctrl-msm.c msm_pinmux_set_mux); give() puts the bit back as found.
inline uint32_t released(uint32_t ctl)
{
    ctl = (ctl & ~(kCtlFunction | kCtlOutputEnable | 3u)) | kCtlPullUp;
    return ctl & kCtlEgpioPresent ? ctl | kCtlEgpioEnable : ctl;
}

// One software I2C bus on two TLMM pins.
struct I2cBus {
    Gpio sda, scl;
    sm8750i2c::TimedI2c io;
    uint32_t sdaFree = 0, sclFree = 0;
    bool taken = false;
    unsigned idle = 0;       // after take(): bit 0 SDA high, bit 1 SCL high
    uint32_t errors = 0;     // failed transfers
    int last = 0;            // the last transfer's result

    bool map(uint64_t tlmm, const unsigned pins[2]) { return sda.open(tlmm, pins[0]) && scl.open(tlmm, pins[1]); }
    void take(const sm8750i2c::I2cTiming &timing)
    {
        sda.snapshot();
        scl.snapshot();
        sdaFree = released(sda.ctl);
        sclFree = released(scl.ctl);
        sda.write(0, sdaFree);
        sda.write(1, 0);
        scl.write(0, sclFree);
        scl.write(1, 0);
        taken = true;
        io.configure({this,
            [](void *ctx, bool release) {
                auto *b = static_cast<I2cBus *>(ctx);
                b->sda.write(0, release ? b->sdaFree : b->sdaFree | kCtlOutputEnable);
            },
            [](void *ctx, bool release) {
                auto *b = static_cast<I2cBus *>(ctx);
                b->scl.write(0, release ? b->sclFree : b->sclFree | kCtlOutputEnable);
            },
            [](void *ctx) { return static_cast<I2cBus *>(ctx)->sda.high(); },
            [](void *ctx) { return static_cast<I2cBus *>(ctx)->scl.high(); },
            [](void *) { return mach_absolute_time(); }}, timing);
        IODelay(10);   // the pull-up raises a released line well within this
        idle = (sda.high() ? 1 : 0) | (scl.high() ? 2 : 0);
    }
    void give()
    {
        if (!taken) return;
        Gpio *const pins[] = {&sda, &scl};
        const uint32_t free[] = {sdaFree, sclFree};
        for (unsigned i = 0; i < 2; ++i) {
            pins[i]->write(0, free[i]);
            pins[i]->write(1, pins[i]->io & kIoOutHigh);
            pins[i]->write(0, pins[i]->ctl);
        }
        taken = false;
    }
    void close()
    {
        give();
        sda.close();
        scl.close();
    }
    int count(int result)
    {
        last = result;
        if (result) ++errors;
        return result;
    }
    int writeRead(uint8_t address, const uint8_t *w, unsigned wn, uint8_t *r, unsigned rn)
    {
        return count(io.writeRead(address, w, wn, r, rn));
    }
    int write(uint8_t address, const uint8_t *bytes, unsigned n) { return count(io.write(address, bytes, n)); }
};

}  // namespace
}  // namespace pianopen
