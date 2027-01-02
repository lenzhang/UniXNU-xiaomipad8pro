// SPDX-License-Identifier: BSD-2-Clause-Patent
// Test stand-ins: a register device on two open-drain lines, and the SC96231 behind one of them.
// Origin of WireSlave: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4
// drivers/board/erhai/pen-charger/tests/pen_charger.cpp. Changed: one or two address bytes, a device that can be unpowered,
// writes and reads handed to the owner. Never linked into the kext.
#pragma once
#include "../PenBoard.h"
#include "../Sc96231Regs.h"
#include "../Sm8750TimedI2c.h"
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace pianopen::test {

struct WireSlave {
    uint8_t address;
    unsigned addressBytes;
    std::function<bool()> powered = [] { return true; };
    std::function<void(uint16_t, uint8_t)> wrote = [](uint16_t, uint8_t) {};
    std::map<uint16_t, uint8_t> regs;
    uint64_t ticks = 0;

    bool masterSda = true, masterScl = true, slaveSda = true, prevSda = true, prevScl = true;
    enum State { Idle, AddrByte, Reg, WriteData, ReadData } state = Idle;
    uint8_t shift = 0;
    unsigned bits = 0, regBytes = 0;
    bool ackPhase = false, ackLow = false, rwRead = false;
    uint16_t regAddr = 0;

    WireSlave(uint8_t a, unsigned n) : address(a), addressBytes(n) {}
    bool sdaLine() const { return masterSda && slaveSda; }
    bool sclLine() const { return masterScl; }
    void sda(bool release) { masterSda = release; update(); }
    void scl(bool release) { masterScl = release; update(); }

    void update()
    {
        const bool sda = sdaLine(), scl = sclLine();
        if (prevScl && scl && prevSda != sda) {
            state = sda ? Idle : AddrByte;   // STOP or START
            bits = 0;
            ackPhase = false;
            slaveSda = true;
        } else if (!prevScl && scl) {
            if (state == ReadData) {
                if (ackPhase) {
                    if (sda) state = Idle;   // the master's NACK ends the read
                    else {
                        shift = regs[++regAddr];
                        bits = 0;
                    }
                }
            } else if (state != Idle && !ackPhase) {
                shift = uint8_t(shift << 1 | (sda ? 1 : 0));
                if (++bits == 8) {
                    ackPhase = ackLow = true;
                    if (state == AddrByte) {
                        rwRead = shift & 1;
                        if (shift >> 1 != address || !powered()) state = Idle, ackPhase = false;
                        else if (!rwRead) regBytes = 0;
                    } else if (state == Reg) {
                        regAddr = uint16_t(regBytes++ ? regAddr << 8 | shift : shift);
                    } else {
                        regs[regAddr] = shift;
                        wrote(regAddr++, shift);
                    }
                }
            }
        } else if (prevScl && !scl) {
            if (state == ReadData) {
                if (!ackPhase && bits == 8) {
                    slaveSda = true;   // the master acknowledges
                    ackPhase = true;
                } else {
                    ackPhase = false;
                    slaveSda = shift & 0x80;
                    shift = uint8_t(shift << 1);
                    ++bits;
                }
            } else if (ackPhase && ackLow) {
                slaveSda = ackLow = false;
            } else if (ackPhase) {
                slaveSda = true;
                ackPhase = false;
                bits = 0;
                if (state == AddrByte && rwRead) {
                    state = ReadData;
                    shift = regs[regAddr];
                    slaveSda = shift & 0x80;
                    shift = uint8_t(shift << 1);
                    bits = 1;
                } else if (state == AddrByte) state = Reg;
                else if (state == Reg && regBytes == addressBytes) state = WriteData;
            }
        }
        prevSda = sdaLine();
        prevScl = sclLine();
    }
};

// The transmitter: it answers only with its rail and its enable line up, and forgets everything without them.
struct Chip {
    WireSlave wire{kI2cAddress, 2};
    sm8750i2c::TimedI2c i2c;
    std::vector<std::string> *log;
    unsigned railMv = 0;
    bool enable = false, transmitting = false, dead = false, handshakeStuck = false;
    bool armed = false, latched = false;
    std::function<bool()> started = [] { return true; };   // false: powered, and does not answer yet
    uint32_t version = 0x01020304;

    explicit Chip(std::vector<std::string> *l) : log(l)
    {
        wire.powered = [this] { return up() && !dead && started(); };
        wire.wrote = [this](uint16_t reg, uint8_t) {
            if (reg == kRegCommand + 3) {
                const uint32_t c = get(kRegCommand);
                transmitting = c == kCmdTxEnable;
                log->push_back(c == kCmdTxEnable ? "tx on" : c == kCmdTxDisable ? "tx off" : "command ?");
            } else if (reg == kRegIrqClear + 3) {
                put(kRegIrqStatus, get(kRegIrqStatus) & ~get(kRegIrqClear));
            } else if (reg == kRegI2cCheck + 3 && handshakeStuck) {
                wire.regs[reg] = 0;
            }
        };
        const sm8750i2c::I2cTiming timing = {10, 5, 4, 1, 4, 5, 4, 5, 1000};
        i2c.configure({&wire,
            [](void *c, bool r) { static_cast<WireSlave *>(c)->sda(r); }, [](void *c, bool r) { static_cast<WireSlave *>(c)->scl(r); },
            [](void *c) { return static_cast<WireSlave *>(c)->sdaLine(); }, [](void *c) { return static_cast<WireSlave *>(c)->sclLine(); },
            [](void *c) { return ++static_cast<WireSlave *>(c)->ticks; }}, timing);
    }
    bool up() const { return railMv >= 5000 && enable; }
    uint32_t get(uint16_t reg)
    {
        uint8_t b[4];
        for (unsigned i = 0; i < 4; ++i) b[i] = wire.regs[uint16_t(reg + i)];
        return le32(b);
    }
    void put(uint16_t reg, uint32_t v)
    {
        uint8_t b[4];
        putLe32(b, v);
        for (unsigned i = 0; i < 4; ++i) wire.regs[uint16_t(reg + i)] = b[i];
    }
    void power(bool was)
    {
        if (up() == was) return;
        wire.regs.clear();
        transmitting = false;
        if (up()) put(kRegFwVersion, version);
    }
    void setRail(unsigned mv)
    {
        const bool was = up();
        railMv = mv;
        power(was);
    }
    void setEnable(bool high)
    {
        const bool was = up();
        if (enable != high) log->push_back(high ? "enable 1" : "enable 0");
        enable = high;
        power(was);
    }
    void raise(uint32_t bits)
    {
        put(kRegIrqStatus, get(kRegIrqStatus) | bits);
        latched = true;
    }
    void pen(uint64_t mac, uint8_t soc)
    {
        for (unsigned i = 0; i < 6; ++i) wire.regs[uint16_t(kRegPenMac + 2 + i)] = uint8_t(mac >> (8 * i));
        wire.regs[kRegPenSoc] = soc;
    }
};

}  // namespace pianopen::test
