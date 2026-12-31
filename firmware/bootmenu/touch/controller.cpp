// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: ErhaiTouch.c, yzddmr6/onepluspad-2pro-macos (NOTICE-full-picker-1227.md).
// Pin mux, rising IRQ and LCD-ID from PianoTouch.cpp pinsToGpio, latchIrq and
// firmware. The waits and loop bounds below follow Nt36532.h identify,
// download, start and hostCommand. Yield on each wait and SRAM window.
#include "controller.h"
#include "panel.h"
#include "TouchPace.h"
#include "TouchTrack.h"

namespace {
using namespace pianotouch;
constexpr unsigned writeWindow = 512; // PianoTouch::gpioUp
constexpr unsigned nextEdgeUs = 13000; // a finger's reports are 8.3 to 12.6 ms apart (docs/drivers/touch.md)
constexpr unsigned engineFaults = 3;
enum Phase {
    Engine, TrimReset, Trim, Reset, Banks, Upload, AutoCopy, Boot, State,
    Calibrate, Command, Ack, Scan
};
struct Session {
    PanelBus *bus;
    struct Saved { uint32_t ctl, out; } pins[kIrq + 1];
    uint32_t intr;
    bool portrait;
    PanelImage fw;
    Image image;
    Chip chip;
    Phase phase;
    unsigned part, sent, command;
    MatrixConfig config;
    FrameSequence sequence;
    FrameRecovery recovery;
    ContactStall stall;
    panel_sample last;
    uint8_t finger;
    bool engine, engineTried;
    unsigned faults;
};

Session s{};
Matrix matrix{};
Tracker tracker{};
uint8_t tx[kMaxFrame], rx[kMaxFrame], frame[kMaxFrame];

uint32_t input(uint32_t ctl)
{
    return (ctl & ~((1u << 9) | (15u << 2) | (1u << 12))) |
           ((ctl & (1u << 11)) ? 1u << 12 : 0);
}

void claim(PanelBus &bus, bool resume)
{
    for (unsigned i = kMiso; i <= kIrq; ++i) {
        auto *pin = bus.page[i];
        s.pins[i] = {pin[0], pin[1] & 2u};
        // 6 mA, pull down. Leave IRQ drive and pull as found.
        pin[0] = i == kIrq ? input(pin[0]) :
                 (input(pin[0]) & ~0x3ffu) | (kDrive6mA << 6) | 1u;
    }
    bus.barrier();
    bus.page[kCs][1] = 2;
    bus.page[kClk][1] = 0;
    bus.page[kMosi][1] = 0;
    bus.barrier();
    for (unsigned i = kCs; i > kMiso; --i)
        bus.page[i][0] = bus.page[i][0] | (1u << 9) | (i == kCs ? 3u : 0u);
    auto *irq = bus.page[kIrq];
    s.intr = irq[2];
    irq[2] = (s.intr & ~(0x1fu | (7u << 8))) | (3u << 8) | 0x16u;
    if (!resume) irq[3] = 0;
    bus.barrier();
}

// The serial engine reads the reports, as PianoTouch does: one takes 40 ms or
// more by hand, and the controller writes the next over it after 8.3 ms. Its
// pins stay GPIO, with chip select high, until the engine has proved itself.
void startEngine()
{
    auto &bus = *s.bus;
    s.engineTried = true;
    const unsigned refused = bus.engineOpen();
    if (refused) {
        piano_panel_summary.engine = PANEL_BUS_REFUSED + refused;
        return;
    }
    for (unsigned i = kMiso; i <= kCs; ++i)
        bus.page[i][0] = (input(bus.page[i][0]) & ~0x3ffu) | (kDrive6mA << 6) | (kFunctionQup << 2);
    bus.barrier();
    s.engine = true;
    s.chip.bus.xfer = bus.engineTransfer;
    piano_panel_summary.engine = PANEL_BUS_ENGINE;
}

// Back to the pins as claim() left them, then the engine as it was found.
void stopEngine()
{
    if (!s.engine) return;
    auto &bus = *s.bus;
    s.engine = false;
    for (unsigned i = kMiso; i <= kCs; ++i)
        bus.page[i][0] = (input(bus.page[i][0]) & ~0x3ffu) | (kDrive6mA << 6) |
                         (i == kMiso ? 1u : (1u << 9) | (i == kCs ? 3u : 1u));
    bus.barrier();
    bus.engineClose();
    s.chip.bus.xfer = bus.transfer;
}

panel_result next(Phase phase, unsigned *wait, unsigned ms = 0)
{
    s.phase = phase;
    *wait = ms;
    return PANEL_MORE;
}

panel_result retryDownload(unsigned *wait)
{
    return s.chip.attempt < 3 ? next(Reset, wait) : PANEL_FAILED;
}

bool bank(Chip &c, const Partition &p, uint32_t dest, uint32_t length, uint32_t golden)
{
    return !write3(c, dest, p.sram) && !write3(c, length, p.size) && !write4(c, golden, p.crc);
}

panel_result setup(unsigned *wait)
{
    auto &c = s.chip;
    const auto &im = s.image;
    uint8_t b[40] = {};
    static constexpr uint8_t commands[] = {kCmdStylus, kCmdIdleBaseline, kCmdOpMode};
    static constexpr uint16_t values[] = {0, kIdleBaselineUpdate, kIdleOpMode};
    switch (s.phase) {
    case Engine:
        if (writeByte(c, kEngReset, 0x5a)) return PANEL_FAILED;
        return next(TrimReset, wait, 11);
    case TrimReset:
        if (c.tries == 15) return PANEL_FAILED;
        c.table = c.tries++ / 5;
        if (writeByte(c, kHwRegs[c.table].swrst, 0x69)) return PANEL_FAILED;
        return next(Trim, wait, 5);
    case Trim: {
        const auto addr = kHwRegs[c.table].trim;
        if (write(c, addr, b, 6) || read(c, addr, c.id, 6)) return PANEL_FAILED;
        if (!trimMatches(c.id, &c.e)) return next(TrimReset, wait, 10);
        if (read(c, kEnbCasc, b, 1)) return PANEL_FAILED;
        c.cascade = !(b[0] & 1);
        c.eventBuf = c.e && c.cascade ? kEventCascadeE : kEventSingle;
        c.pollInfo = c.e && c.cascade ? kPollInfoCascadeE : 0;
        return next(Reset, wait);
    }
    case Reset:
        ++c.attempt;
        if (writeByte(c, kSwrst, 0x69)) return retryDownload(wait);
        return next(Banks, wait, 5);
    case Banks:
        if (!bank(c, im.part[0], kIlmDes, kIlmLength, kIlmGolden) ||
            !bank(c, im.part[1], kDlmDes, kDlmLength, kDlmGolden) ||
            (im.cascade2nd && writeByte(c, kTxAutoCopyEn, 0x56)))
            return retryDownload(wait);
        s.part = s.sent = 0;
        return next(Upload, wait);
    case Upload: {
        while (s.part < im.count && !im.part[s.part].size) ++s.part;
        if (s.part == im.count) {
            c.polls = 0;
            return next(im.cascade2nd ? AutoCopy : Boot, wait);
        }
        const auto &p = im.part[s.part];
        const uint32_t left = p.size + 1 - s.sent;
        const uint32_t n = left < writeWindow ? left : writeWindow;
        const auto addr = p.sram + s.sent;
        if (setPage(c, addr)) return retryDownload(wait);
        tx[0] = uint8_t(0x80 | (addr & 127));
        for (unsigned i = 0; i < n; ++i) {
            const auto at = p.bin + s.sent + i;
            tx[1 + i] = at < s.fw.size ? s.fw.bytes[at] : 0;
        }
        if (raw(c, n + 1, false)) return retryDownload(wait);
        s.sent += n;
        if (left == n) { ++s.part; s.sent = 0; }
        return next(Upload, wait);
    }
    case AutoCopy:
        if (read(c, kTxAutoCopyEn, b, 1)) return retryDownload(wait);
        if (b[0]) return ++c.polls < 200 ? next(AutoCopy, wait, 1) : retryDownload(wait);
        return next(Boot, wait);
    case Boot: {
        const uint8_t crc[] = {0xae, 0};
        if (write(c, c.eventBuf + kEvResetComplete, b, 6) ||
            write(c, c.eventBuf + kEvHostCmd, crc, 2) || writeByte(c, kBootRdy, 1))
            return retryDownload(wait);
        c.polls = 0;
        return next(State, wait, 5);
    }
    case State:
        if (resetState(c, &c.resetState)) return retryDownload(wait);
        if (c.resetState < kResetStateInit || c.resetState > kResetStateMax)
            return ++c.polls < 11 ? next(State, wait, 10) : retryDownload(wait);
        s.bus->page[kIrq][3] = 0; // Only discard edges of the previous firmware.
        s.bus->barrier();
        c.payload = kDefaultPayload;
        if (c.pollInfo) {
            if (read(c, c.pollInfo, b, 40)) return PANEL_FAILED;
            const unsigned length = le16(b + 2);
            if (length >= kPacketHeaderBytes && length <= kMaxPayload) c.payload = length;
        }
        if (read(c, c.eventBuf + kEvFwInfo, b, 38)) return PANEL_FAILED;
        c.fwVersion = b[0];
        c.fwInfoValid = uint8_t(b[0] + b[1]) == 0xff;
        c.xNum = b[2];
        c.yNum = b[3];
        c.polls = 0;
        return next(Calibrate, wait);
    case Calibrate:
        if (resetState(c, &c.resetState)) return PANEL_FAILED;
        if ((c.resetState < kResetStateCalibrated || c.resetState > kResetStateMax) &&
            ++c.polls < 50) return next(Calibrate, wait, 10);
        s.command = c.polls = 0;
        return next(Command, wait, 35);
    case Command:
        if (sendHostCommand(c, commands[s.command], values[s.command])) return PANEL_FAILED;
        return next(Ack, wait, 20);
    case Ack:
        if (read(c, c.eventBuf + kEvHostCmd, b, 1)) return PANEL_FAILED;
        if (b[0] && ++c.polls < 5) return next(Command, wait);
        c.polls = 0;
        if (++s.command < sizeof commands) return next(Command, wait, 35);
        matrixReset(matrix, s.config);
        trackerReset(tracker, {});
        s.sequence = {};
        return next(Scan, wait);
    case Scan: break;
    }
    return PANEL_FAILED;
}

FrameResult packet(uint64_t now, bool &decoded)
{
    auto &c = s.chip;
    const auto kind = frameKind(frame, frameBytes(c));
    if (kind == FrameKind::handshake) return FrameResult::handshake;
    if (kind == FrameKind::watchdog) return FrameResult::watchdog;
    const auto *p = frame + kTransportBytes;
    if (p[0] != 0xa5) return FrameResult::invalid;
    auto seq = s.sequence;
    uint32_t gaps = 0;
    if (!seq.accept(le16(p + 2), gaps))
        return seq.duplicate(le16(p + 2)) && packetChecksum(p, c.payload) > 0 ?
               FrameResult::duplicate : FrameResult::invalid;
    const Feed feed = matrixFeed(matrix, p, c.payload);
    if (feed == Feed::badChecksum) ++piano_panel_summary.bad_checksum;
    if (feed == Feed::skipped || feed == Feed::badChecksum) return FrameResult::invalid;
    s.sequence = seq;
    if (feed == Feed::learning) {
        // About twelve scans precede idle (docs/drivers/touch.md §13), and
        // not each is caught. A reference that is still open when the finger
        // comes has the finger in it and never shows it. So the first good
        // scan gives the type and the next one the reference, as piano-thp
        // takes its first idle frame. It then follows the panel by 1/8.
        matrixSettle(matrix, 1);
    } else if (feed == Feed::decoded) {
        ++piano_panel_summary.decoded;
        trackerUpdate(tracker, matrix.points, matrix.pointCount, now);
        s.stall.decoded(now, matrix.pointCount);
        decoded = true;
    }
    return FrameResult::usable;
}

// What the first unusable report looked like, for macOS to read.
void keepBad()
{
    auto &sum = piano_panel_summary;
    if (sum.bad_bytes) return;
    sum.bad_bytes = frameBytes(s.chip) - 1;
    for (unsigned i = 0; i < sizeof sum.bad_report; ++i) {
        sum.bad_report[i] = frame[1 + i];
        sum.bad_packet[i] = frame[kTransportBytes + i];
    }
}

FrameResult decode(uint64_t now, bool &decoded)
{
    auto &c = s.chip;
    // One page and one contiguous read per edge. Splitting a 5449-byte
    // BOE report across repeated page selects risks a mid-scan rewrite.
    ++piano_panel_summary.reads;
    const uint64_t start = s.bus->nowUs();
    const int failed = readFrame(c, frame, sizeof frame);
    const uint32_t us = uint32_t(s.bus->nowUs() - start);
    if (us > piano_panel_summary.read_us) piano_panel_summary.read_us = us;
    if (failed) {
        // Try the engine again, then finish by hand.
        stopEngine();
        piano_panel_summary.engine = PANEL_BUS_LOST;
        s.engineTried = ++s.faults >= engineFaults;
        return FrameResult::invalid;
    }
    const auto result = packet(now, decoded);
    if (result == FrameResult::invalid) keepBad();
    return result;
}

// The latch does not say how old its edge is, and the menu's loop comes by
// every 10 ms. A report that was renewed while it was read is given up for the
// next one, read from its edge on.
FrameResult report(uint64_t now, bool &decoded)
{
    auto &bus = *s.bus;
    auto *irq = bus.page[kIrq];
    irq[3] = 0;
    bus.barrier();
    auto result = decode(now, decoded);
    if (result != FrameResult::invalid || !s.engine) return result;
    irq[3] = 0;
    bus.barrier();
    const uint64_t start = bus.nowUs();
    while (!(irq[3] & 1)) {
        if (bus.nowUs() - start >= nextEdgeUs) return result;
        bus.delayUs(20);
    }
    irq[3] = 0;
    bus.barrier();
    return decode(now, decoded);
}

panel_result scan(uint64_t now, panel_sample &sample, unsigned *wait)
{
    auto *irq = s.bus->page[kIrq];
    bool decoded = false;
    sample = s.last;
    if (!s.engine && !s.engineTried) startEngine();
    if (irq[3] & 1) {
        const auto result = report(now, decoded);
        s.recovery.observed(result);
        if (interruptsContact(result)) {
            trackerCancel(tracker);
            if (sample.contact != PANEL_UP) sample.contact = PANEL_CONFLICT;
        }
        if (s.recovery.due(now, true)) {
            const bool reset = s.recovery.watchdog >= kWatchdogRun && frame[1] == 0xfe;
            if (reset && writeByte(s.chip, kSwrst, 0xaa)) return PANEL_FAILED;
            stopEngine(); // the download keeps to the pins driven by hand
            s.engineTried = s.faults >= engineFaults;
            s.chip.attempt = 0;
            next(Reset, wait, reset ? 15 : 0); // PianoTouch::serve, 0xfe reset
        }
    }
    if (decoded) {
        if (!matrix.pointCount && !trackerLive(tracker)) {
            sample.contact = PANEL_UP;
        } else if (matrix.pointCount > 1 || trackerLive(tracker) > 1 ||
                   trackerActive(tracker, false) != trackerActive(tracker, true)) {
            sample.contact = PANEL_CONFLICT;
        } else if (sample.contact != PANEL_CONFLICT) {
            for (const auto &t : tracker.t) {
                if (t.state != TrackState::active) continue;
                if (sample.contact == PANEL_DOWN && s.finger != t.id) {
                    sample.contact = PANEL_CONFLICT;
                    break;
                }
                s.finger = t.id;
                sample.contact = PANEL_DOWN;
                sample.x = s.portrait ? kPanelH - 1 - t.y : t.x;
                sample.y = s.portrait ? t.x : t.y;
            }
        }
    } else if (stalled(sample.contact == PANEL_DOWN, now, s.stall.lastDecodedMs)) {
        // Loss of reports is never a picker confirmation.
        sample.contact = PANEL_CONFLICT;
        trackerCancel(tracker);
    }
    if (sample.contact == PANEL_DOWN && s.last.contact == PANEL_UP) ++piano_panel_summary.contacts;
    if (sample.contact != s.last.contact || sample.x != s.last.x || sample.y != s.last.y) {
        s.last = sample;
        return PANEL_CHANGED;
    }
    return s.phase == Scan ? PANEL_WAIT : PANEL_MORE;
}
} // namespace

int panel_open(int portrait, int resume, uint32_t *max_x, uint32_t *max_y)
{
    auto &bus = pianoPanel();
    *max_x = (portrait ? kPanelH : kPanelW) - 1;
    *max_y = (portrait ? kPanelW : kPanelH) - 1;
    // Only the confirmation belonging to this picker can still rely on
    // the image and matrix reference. An intervening loader can reset the
    // panel. Never replay the finger that selected the entry.
    if (resume && s.phase == Scan) {
        s.bus = &bus;
        s.portrait = portrait;
        if (s.last.contact != PANEL_UP) s.last.contact = PANEL_CONFLICT;
        // The new wait starts its elapsed clock at zero. Tracker::lastMs
        // otherwise rejects every early confirmation as an old scan.
        trackerReset(tracker, {});
        s.stall = {};
        s.recovery = {};
        s.engineTried = false;
        s.faults = 0;
        s.chip.bus.xfer = bus.transfer;
        claim(bus, true);
        return 1;
    }
    auto *id = bus.page[kLcdId];
    const uint32_t saved = id[0];
    id[0] = input(saved);
    bus.barrier();
    bus.delayUs(20); // PianoTouch::firmware
    const int panel = id[1] & 1;
    id[0] = saved;
    bus.barrier();

    s = {};
    s.fw = panel == kPanelBoe ? bus.boe : bus.csot;
    if (parseImage(s.fw.bytes, s.fw.size, s.image)) return 0;
    const auto *cal = bus.calibration && calibrationValid(*bus.calibration) ? bus.calibration : nullptr;
    const auto axes = chooseOrientation(panel, cal, UINT32_MAX, bus.invertY);
    s.config.cal = cal;
    s.config.flipX = axes.flipX;
    s.config.flipY = axes.flipY;
    s.portrait = portrait;
    s.chip.bus = {nullptr, bus.transfer, nullptr, writeWindow, kMaxFrame - 2};
    s.chip.tx = tx;
    s.chip.rx = rx;
    s.chip.txBytes = sizeof tx;
    s.chip.rxBytes = sizeof rx;
    s.bus = &bus;
    claim(bus, false);
    return 1;
}

panel_result panel_step(uint64_t now, panel_sample *sample, unsigned *wait)
{
    static const char *const stages[] = {
        "engine", "trim-reset", "trim", "reset", "banks", "sram", "auto-copy", "boot",
        "reset-state", "calibration", "command", "command-ack", "scanning"
    };
    static_assert(sizeof stages / sizeof *stages == Scan + 1);
    piano_panel_summary.phase = stages[s.phase];
    *wait = 0;
    if (s.phase == Scan) return scan(now, *sample, wait);
    const auto result = setup(wait);
    if (s.phase == Scan && s.recovery.pending) s.recovery.finished(now, true);
    return result;
}

void panel_close()
{
    if (!s.bus) return;
    stopEngine();
    auto &bus = *s.bus;
    auto *irq = bus.page[kIrq];
    irq[3] = 0;
    irq[2] = s.intr;
    irq[0] = s.pins[kIrq].ctl;
    // Stop driving before restoring a saved output latch (CS may have
    // been low when muxed to SE2).
    for (unsigned i = kMiso; i <= kCs; ++i) {
        auto *pin = bus.page[i];
        pin[0] = input(pin[0]);
        pin[1] = s.pins[i].out;
        pin[0] = s.pins[i].ctl;
    }
    bus.barrier();
    s.bus = nullptr;
}
