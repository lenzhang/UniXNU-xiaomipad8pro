// SPDX-License-Identifier: BSD-2-Clause-Patent
// Southchip SC96231 pen transmitter: registers, command and interrupt bits, and the decoding of what the pen reports.
// Structure after yzddmr6/onepluspad-2pro-macos drivers/board/erhai/pen-charger/Cps8601Regs.h (BSD-2-Clause-Patent; see
// UPSTREAM). None of that file's CPS8601 registers, thresholds or frames apply to this chip and none are here.
// Values: linux-sm8750-piano 7f8d6bedde479a01f4a05d6d0581b43c7fd20a01 drivers/power/supply/sc96231_charger.c (facts only),
// called "the reference" below. The transmitter's own current, voltage, foreign-object and temperature limits are in the
// firmware in its MTP, which the reference neither reads nor writes: they are not here either.
#pragma once
#include <stdint.h>

namespace pianopen {

// A 16-bit big-endian register address, then data bytes; words are little endian.
constexpr uint16_t kRegFwVersion = 0x0004;   // 4 bytes
constexpr uint16_t kRegCommand = 0x0100;     // 4 bytes
constexpr uint16_t kRegIrqStatus = 0x0108;   // 4 bytes
constexpr uint16_t kRegIrqClear = 0x010c;    // 4 bytes, the bits to clear
constexpr uint16_t kRegI2cCheck = 0x01cc;    // 4 bytes; the last one is the handshake byte
constexpr uint16_t kRegPenSoc = 0x01d0;      // 4 bytes; byte 0: charge (6:0), full (7)
constexpr uint16_t kRegPenMac = 0x01dc;      // 8 bytes; the Bluetooth address is bytes 2..7, least significant first

constexpr uint32_t kCmdTxDisable = 1u << 18;
constexpr uint32_t kCmdTxEnable = 1u << 19;

constexpr uint32_t kIrqRxDetected = 1u << 14;
constexpr uint32_t kIrqEpt = 1u << 15;          // end of power transfer: the receiver's or the chip's own protection
constexpr uint32_t kIrqRxFound = 1u << 16;
constexpr uint32_t kIrqFod = 1u << 17;          // foreign object
constexpr uint32_t kIrqCepTimeout = 1u << 19;   // the receiver stopped regulating
constexpr uint32_t kIrqConfig = 1u << 24;
constexpr uint32_t kIrqBleConnect = 1u << 25;
constexpr uint32_t kIrqSoc = 1u << 27;
constexpr uint32_t kIrqFaults = kIrqEpt | kIrqFod | kIrqCepTimeout;
constexpr uint32_t kIrqPenData = kIrqConfig | kIrqBleConnect | kIrqSoc;   // the pen registers mean something from here on

constexpr uint8_t kHandshake = 0x55;

constexpr uint32_t kSettleMs = 20;             // an interrupt or Hall edge to its evaluation; each further edge restarts it
constexpr uint32_t kEnableSettleMs = 20;       // enable line high to the first look for the chip, and from one to the next
constexpr unsigned kEnableLooks = 3;           // the stock driver's (mca_wireless_revchg.ko of OS3.0.303 and OS4.0.4.0), whatever the error
constexpr uint32_t kHandshakeMs = 20;          // handshake written to handshake read back
constexpr uint32_t kNoReceiverMs = 20000;      // transmitting without a pen that identifies itself
constexpr uint32_t kFullHoldMs = 180000;       // 100 % reported for this long is full, also without the full bit

inline uint32_t le32(const uint8_t *p)
{
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
inline void putLe32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}

// Register access over a bus with write() and writeRead() (PenPins.h's I2cBus, TimedI2c in the tests): 0 or a negative errno.
template <class Bus>
int readRegs(Bus &bus, uint8_t address, uint16_t reg, uint8_t *data, unsigned n)
{
    const uint8_t at[2] = {uint8_t(reg >> 8), uint8_t(reg)};
    return bus.writeRead(address, at, sizeof at, data, n);
}
template <class Bus>
int writeRegs(Bus &bus, uint8_t address, uint16_t reg, const uint8_t *data, unsigned n)
{
    uint8_t tx[2 + 8] = {uint8_t(reg >> 8), uint8_t(reg)};
    if (n > sizeof tx - 2) return -22;
    for (unsigned i = 0; i < n; ++i) tx[2 + i] = data[i];
    return bus.write(address, tx, 2 + n);
}

// The address as a number, most significant byte first as written; 0: none reported (all zeroes or all ones).
inline uint64_t decodeMac(const uint8_t raw[8])
{
    uint64_t mac = 0;
    for (unsigned i = 0; i < 6; ++i) mac |= uint64_t(raw[2 + i]) << (8 * i);
    return mac == 0xffffffffffffull ? 0 : mac;
}
// The chip has the address as two registers, of its low two bytes and its high four, and fills them one after the other: for about a
// second only one holds something (the stock driver reads them apart too, and takes no address while the high four are zero).
inline bool wholeMac(uint64_t mac) { return uint16_t(mac) && mac >> 16; }

struct PenSoc {
    bool valid, full;
    uint8_t percent;
};
// Byte 0 reads zero until the pen's first report: a zero counts only with the charge interrupt.
inline PenSoc decodeSoc(uint8_t raw, uint32_t irq)
{
    const uint8_t percent = raw & 0x7f;
    if ((!raw && !(irq & kIrqSoc)) || percent > 100) return {false, false, 0};
    return {true, (raw & 0x80) != 0, percent};
}

inline void formatBleMac(uint64_t mac, char out[18])
{
    static const char digits[] = "0123456789ABCDEF";
    unsigned at = 0;
    for (int i = 5; i >= 0; --i) {
        const uint8_t b = uint8_t(mac >> (8 * i));
        out[at++] = digits[b >> 4];
        out[at++] = digits[b & 15];
        out[at++] = i ? ':' : '\0';
    }
}

}  // namespace pianopen
