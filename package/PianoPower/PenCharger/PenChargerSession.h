// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure, non-blocking state machine of the SC96231 pen charger. No IOKit or OS dependency, so attachment, charging, faults,
// removal, a lost supply and sleep run deterministically in the host tests.
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4
// drivers/board/erhai/pen-charger/PenChargerSession.h (each imported revision in UPSTREAM).
// Kept: the hardware callbacks, step() returning the delay to the next deadline, supply requests matched by sequence, the
// return to WaitReady when the link goes away or restarts, the stop held until the pen leaves, the suspend that waits for
// the rail, resume during a suspend.
// Changed for the SC96231 ("the reference": linux-sm8750-piano 7f8d6bedde479a01f4a05d6d0581b43c7fd20a01
// drivers/power/supply/sc96231_charger.c, facts only):
//  - Hall sensors find the pen and the rail is up only while one is seated. The CPS8601 pings on a standing 7 V rail.
//  - One rail voltage, so no raise at attach and no low-voltage retry; no protection thresholds (Sc96231Regs.h).
//  - A failed start stops until the pen is reseated, as the reference does. The donor's rounds and backoff answered an ADSP
//    that drops hboost requests during early boot; here `ready` is false until the codec has read the charger.
//  - The pen's full bit, or 100 % for three minutes, ends the charge, as stock Piano does. The OnePlus pen's report does not.
#pragma once
#include "PenLink.h"
#include "Sc96231Regs.h"
#include <stdint.h>

namespace pianopen {

enum class Phase : uint8_t {
    Undocked,
    WaitReady,        // docked, no supply to be had
    SupplyOn,
    EnableSettle,
    Handshake,
    Running,
    Stopped,          // docked, done until the pen is reseated or the tablet wakes
    Suspending,
    Suspended,
};

enum class StopReason : uint8_t { None, Full, Protection, NoReceiver, Bus, Supply };

inline const char *phaseName(Phase p)
{
    switch (p) {
    case Phase::Undocked: return "undocked";
    case Phase::WaitReady: return "wait-ready";
    case Phase::SupplyOn: return "supply-on";
    case Phase::EnableSettle: return "enable-settle";
    case Phase::Handshake: return "handshake";
    case Phase::Running: return "running";
    case Phase::Stopped: return "stopped";
    case Phase::Suspending: return "suspending";
    case Phase::Suspended: return "suspended";
    }
    return "unknown";
}

inline const char *stopReasonName(StopReason r)
{
    switch (r) {
    case StopReason::None: return "none";
    case StopReason::Full: return "full";
    case StopReason::Protection: return "protection";
    case StopReason::NoReceiver: return "no-receiver";
    case StopReason::Bus: return "bus";
    case StopReason::Supply: return "supply";
    }
    return "unknown";
}

struct Hardware {
    void *ctx;
    int (*read)(void *ctx, uint16_t reg, uint8_t *data, unsigned n);
    int (*write)(void *ctx, uint16_t reg, const uint8_t *data, unsigned n);
    void (*setEnable)(void *ctx, bool high);
    bool (*docked)(void *ctx);
    void (*armIrq)(void *ctx);     // drops what is latched, then listens
    void (*maskIrq)(void *ctx);
    uint32_t (*requestSupply)(void *ctx, bool on);
};

struct Status {
    Phase phase = Phase::Undocked;
    bool docked = false;       // the Hall sensors
    bool attached = false;     // a pen identified itself: the dock's magnets alone are not proof of one
    bool charging = false;
    bool full = false;
    StopReason stopReason = StopReason::None;
    uint32_t stopIrq = 0;      // the interrupt bits of a protection stop
    uint32_t fwVersion = 0;
    int32_t penSoc = -1;
    uint64_t bleMac = 0;
    uint32_t lastIrq = 0;
    uint64_t irqCount = 0;
    uint32_t supplyErrors = 0;
    int32_t lastError = 0;
    int32_t answerMs = -1;     // from the enable line to the chip's first answer; -1: none

    bool operator==(const Status &o) const
    {
        return phase == o.phase && docked == o.docked && attached == o.attached && charging == o.charging && full == o.full &&
               stopReason == o.stopReason && stopIrq == o.stopIrq && fwVersion == o.fwVersion && penSoc == o.penSoc &&
               bleMac == o.bleMac && lastIrq == o.lastIrq && irqCount == o.irqCount && supplyErrors == o.supplyErrors &&
               lastError == o.lastError && answerMs == o.answerMs;
    }
    bool operator!=(const Status &o) const { return !(*this == o); }
};

class Session {
public:
    static constexpr uint32_t kIdle = UINT32_MAX;

    explicit Session(const Hardware &hw) : hw_(hw) {}

    const Status &status() const { return st_; }
    bool sleepAckReady() const { return st_.phase == Phase::Suspended; }

    void beginSuspend(const SupplyState &s)
    {
        resumePending_ = false;
        if (st_.phase == Phase::Suspended || st_.phase == Phase::Suspending) return;
        quiesceChip();
        clearPen();
        noteDrop(s);
        // A drop already on its way (the pen left just before) is waited for, not asked for again.
        if (railUp_ && !dropSeq_) dropSeq_ = hw_.requestSupply(hw_.ctx, false);
        st_.phase = railUp_ && dropSeq_ ? Phase::Suspending : Phase::Suspended;
    }

    void resume()
    {
        if (st_.phase == Phase::Suspending) {
            resumePending_ = true;
            return;
        }
        if (st_.phase != Phase::Suspended) return;
        // A fresh session: the pen may have run down since it was full, or have been swapped.
        clearSession();
        st_.phase = Phase::Undocked;
        st_.docked = false;
        settling_ = true;
        settleAtMs_ = 0;
    }

    // `event`: an interrupt of the chip or an edge of a Hall sensor since the last call.
    // Returns the delay in ms to the next timed transition (or kIdle).
    uint32_t step(uint64_t nowMs, const SupplyState &s, bool event)
    {
        noteDrop(s);
        if (st_.phase == Phase::Suspended) return kIdle;
        if (st_.phase == Phase::Suspending) {
            if (railUp_ && dropSeq_) return kIdle;   // PianoPower's worker ends every request
            st_.phase = Phase::Suspended;
            if (!resumePending_) return kIdle;
            resume();
        }
        // The supply went away: a cable, a USB loan, a charger firmware restart. PianoPower takes the rail down itself.
        if (st_.phase >= Phase::SupplyOn && st_.phase <= Phase::Running && (!s.ready || s.pd != activePd_)) {
            quiesceChip();
            clearPen();
            railUp_ = false;
            dropSeq_ = 0;
            st_.phase = Phase::WaitReady;
        }
        if (event) {
            settling_ = true;
            settleAtMs_ = nowMs + kSettleMs;
        }
        if (settling_ && nowMs >= settleAtMs_) {
            settling_ = false;
            const bool docked = hw_.docked(hw_.ctx);
            if (docked != st_.docked) {
                st_.docked = docked;
                if (!docked) stopCharge();
                clearSession();
                st_.phase = docked ? Phase::WaitReady : Phase::Undocked;
            } else if (st_.phase == Phase::Running) {
                service(nowMs);
            }
        }

        if (st_.phase == Phase::WaitReady && s.ready) {
            activePd_ = s.pd;
            dropSeq_ = 0;
            supplySeq_ = hw_.requestSupply(hw_.ctx, true);
            railUp_ = supplySeq_ != 0;
            if (supplySeq_) st_.phase = Phase::SupplyOn;
        } else if (st_.phase == Phase::SupplyOn && s.doneSeq == supplySeq_) {
            if (s.status == SupplyStatus::Ok) {
                hw_.setEnable(hw_.ctx, true);
                st_.phase = Phase::EnableSettle;
                st_.answerMs = -1;
                looks_ = 0;
                enabledMs_ = nowMs;
                deadlineMs_ = nowMs + kEnableSettleMs;
            } else if (s.status == SupplyStatus::NotReady) {
                railUp_ = false;
                st_.phase = Phase::WaitReady;   // a source came first: `ready` says when to ask again
            } else {
                ++st_.supplyErrors;
                fail(StopReason::Supply, s.error);
            }
        } else if (st_.phase == Phase::EnableSettle && nowMs >= deadlineMs_) {
            uint8_t check[4];
            int e = hw_.read(hw_.ctx, kRegI2cCheck, check, sizeof check);
            if (!e && st_.answerMs < 0) st_.answerMs = int32_t(nowMs - enabledMs_);
            check[3] = kHandshake;
            if (!e) e = hw_.write(hw_.ctx, kRegI2cCheck, check, sizeof check);
            ++looks_;
            if (!e) {
                st_.phase = Phase::Handshake;
                deadlineMs_ = nowMs + kHandshakeMs;
            } else if (looks_ < kEnableLooks) {
                deadlineMs_ = nowMs + kEnableSettleMs;
            } else {
                fail(StopReason::Bus, e);
            }
        } else if (st_.phase == Phase::Handshake && nowMs >= deadlineMs_) {
            if (const int e = startTransmitter()) fail(StopReason::Bus, e);
            else {
                st_.phase = Phase::Running;
                st_.charging = true;
                startedMs_ = nowMs;
            }
        } else if (st_.phase == Phase::Running) {
            const uint64_t limit = runLimit();
            if (limit && nowMs >= limit) service(nowMs);
        }
        return nextDelay(nowMs);
    }

private:
    enum : int { kErrHandshake = -5, kErrVersion = -61 };

    static uint32_t remainingMs(uint64_t nowMs, uint64_t deadlineMs)
    {
        if (nowMs >= deadlineMs) return 0u;
        const uint64_t diff = deadlineMs - nowMs;
        return diff > UINT32_MAX - 1u ? UINT32_MAX - 1u : uint32_t(diff);
    }

    int read32(uint16_t reg, uint32_t *out)
    {
        uint8_t raw[4] = {};
        const int e = hw_.read(hw_.ctx, reg, raw, sizeof raw);
        if (!e) *out = le32(raw);
        return e;
    }
    int write32(uint16_t reg, uint32_t value)
    {
        uint8_t raw[4];
        putLe32(raw, value);
        return hw_.write(hw_.ctx, reg, raw, sizeof raw);
    }

    void clearPen()
    {
        st_.attached = false;
        st_.charging = false;
        st_.penSoc = -1;
        st_.bleMac = 0;
        hundredMs_ = 0;
    }
    void clearSession()
    {
        clearPen();
        st_.full = false;
        st_.stopReason = StopReason::None;
        st_.stopIrq = 0;
        st_.lastError = 0;
        st_.answerMs = -1;
    }

    // Transmitter off by command, then by its enable line, which works on a chip that no longer answers.
    void quiesceChip()
    {
        hw_.maskIrq(hw_.ctx);
        if (st_.phase == Phase::EnableSettle || st_.phase == Phase::Handshake || st_.phase == Phase::Running)
            (void)write32(kRegCommand, kCmdTxDisable);
        hw_.setEnable(hw_.ctx, false);
        st_.charging = false;
    }
    // The chip first, then its rail.
    void stopCharge()
    {
        quiesceChip();
        if (railUp_ && !dropSeq_) dropSeq_ = hw_.requestSupply(hw_.ctx, false);
    }
    void fail(StopReason why, int error)
    {
        stopCharge();
        clearPen();
        st_.stopReason = why;
        st_.lastError = error;
        st_.phase = Phase::Stopped;
    }
    void noteDrop(const SupplyState &s)
    {
        if (!dropSeq_ || s.doneSeq != dropSeq_) return;
        // Done or not, nothing more is asked here: PianoPower keeps a rail that would not drop as its own to finish.
        dropSeq_ = 0;
        railUp_ = false;
    }

    int startTransmitter()
    {
        uint8_t check[4] = {};
        int e = hw_.read(hw_.ctx, kRegI2cCheck, check, sizeof check);
        if (e) return e;
        if (check[3] != kHandshake) return kErrHandshake;
        uint32_t version = 0, pending = 0;
        if ((e = read32(kRegFwVersion, &version))) return e;
        if (!version || version == UINT32_MAX) return kErrVersion;
        st_.fwVersion = version;
        if ((e = read32(kRegIrqStatus, &pending))) return e;
        if (pending && (e = write32(kRegIrqClear, pending))) return e;
        hw_.armIrq(hw_.ctx);
        return write32(kRegCommand, kCmdTxEnable);
    }

    int updatePen(uint64_t nowMs, uint32_t irq)
    {
        const bool last = nowMs >= startedMs_ + kNoReceiverMs;   // the last look for a pen
        if (!st_.attached && !(irq & kIrqPenData) && !last) return 0;
        uint8_t raw[8] = {}, soc[4] = {};
        int e = hw_.read(hw_.ctx, kRegPenMac, raw, sizeof raw);
        if (e) return e;
        // Half an address names another pen. What is still half by the last look is a pen whose other half is zero.
        const uint64_t mac = decodeMac(raw);
        if (wholeMac(mac) || (mac && last)) {
            st_.bleMac = mac;
            st_.attached = true;
        }
        if ((e = hw_.read(hw_.ctx, kRegPenSoc, soc, sizeof soc))) return e;
        const PenSoc p = decodeSoc(soc[0], irq);
        if (!p.valid) return 0;
        st_.penSoc = p.percent;
        st_.full = p.full;
        if (p.percent != 100) hundredMs_ = 0;
        else if (!hundredMs_) hundredMs_ = nowMs;
        else if (nowMs >= hundredMs_ + kFullHoldMs) st_.full = true;
        return 0;
    }

    // One look at a transmitting chip: after its interrupt, a Hall edge that changed nothing, or a time limit.
    void service(uint64_t nowMs)
    {
        uint32_t irq = 0;
        int e = read32(kRegIrqStatus, &irq);
        if (!e && irq) {
            ++st_.irqCount;
            st_.lastIrq = irq;
            e = write32(kRegIrqClear, irq);
        }
        if (!e) e = updatePen(nowMs, irq);
        if (e) {
            fail(StopReason::Bus, e);
        } else if (st_.full) {
            // The pen stays identified and shown: only the coil ends.
            stopCharge();
            st_.stopReason = StopReason::Full;
            st_.phase = Phase::Stopped;
        } else if (irq & kIrqFaults) {
            fail(StopReason::Protection, 0);
            st_.stopIrq = irq & kIrqFaults;
        } else if (!st_.attached && nowMs >= startedMs_ + kNoReceiverMs) {
            fail(StopReason::NoReceiver, 0);
        }
    }

    uint64_t runLimit() const
    {
        return !st_.attached ? startedMs_ + kNoReceiverMs : hundredMs_ ? hundredMs_ + kFullHoldMs : 0;
    }

    uint32_t nextDelay(uint64_t nowMs) const
    {
        uint32_t next = kIdle;
        const auto soonest = [&](uint64_t atMs) {
            const uint32_t d = remainingMs(nowMs, atMs);
            if (d < next) next = d;
        };
        if (settling_) soonest(settleAtMs_);
        if (st_.phase == Phase::EnableSettle || st_.phase == Phase::Handshake) soonest(deadlineMs_);
        if (st_.phase == Phase::Running && runLimit()) soonest(runLimit());
        return next;
    }

    Hardware hw_;
    Status st_{};
    bool settling_ = true;          // the first look at the dock
    bool railUp_ = false;           // asked for and not known to be down
    bool resumePending_ = false;
    uint32_t activePd_ = 0;
    uint32_t supplySeq_ = 0, dropSeq_ = 0;
    uint64_t settleAtMs_ = 0, deadlineMs_ = 0, enabledMs_ = 0, startedMs_ = 0, hundredMs_ = 0;
    unsigned looks_ = 0;       // for the chip, since the enable line
};

}  // namespace pianopen
