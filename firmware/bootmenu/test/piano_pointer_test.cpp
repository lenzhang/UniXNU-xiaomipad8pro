// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline only. Feed synthetic NT36532E packets through PianoTouch's real
// decoder and tracker. No controller access, firmware or unit calibration.
#include "../../../package/PianoTouch/TouchTrack.h"
#include <Protocol/AbsolutePointer.h>

#include <cassert>
#include <cstdio>

using namespace pianotouch;

struct Frame {
    unsigned ms;
    int col = -1, row = -1; // no peak means clear glass
    bool second = false, corrupt = false;
};

static Feed decode(Matrix &matrix, const Frame &frame)
{
    constexpr unsigned cols = 60, rows = 40;
    uint8_t p[kPacketHeaderBytes + 2 * cols * rows] = {};
    p[0] = 0xa5;
    put16(p + 2, frame.ms);
    put16(p + 28, frame.ms);
    p[48] = cols;
    p[49] = rows;
    p[56] = 3;
    auto peak = [&](unsigned col, unsigned row) {
        assert(col < cols && row < rows);
        put16(p + kPacketHeaderBytes + 2 * (row * cols + col), 600);
    };
    if (frame.col >= 0)
        peak(frame.col, frame.row);
    if (frame.second)
        peak(40, 10);

    constexpr uint32_t words = (sizeof p - kChecksumPrefixBytes) / 4;
    put32(p + 8, words);
    put32(p + 16, ~words);
    uint16_t checksum = 0;
    for (unsigned i = kChecksumPrefixBytes; i < sizeof p; i += 2)
        checksum -= le16(p + i);
    put16(p + 4, checksum);
    put16(p + 12, ~checksum);
    if (frame.corrupt)
        p[kPacketHeaderBytes] ^= 1;
    return matrixFeed(matrix, p, sizeof p);
}

// Rotate panel coordinates clockwise into the mock GOP before publication.
// Both axes have inclusive endpoints, regardless of the surface aspect ratio.
static EFI_ABSOLUTE_POINTER_STATE pressed(int x, int y, unsigned degrees)
{
    auto scale = [](unsigned v, unsigned size) {
        return (UINT64(v) * UINT16_MAX + (size - 1) / 2) / (size - 1);
    };
    UINT64 u = scale(x, kPanelW), v = scale(y, kPanelH);
    for (unsigned i = 0; i < degrees; i += 90) {
        UINT64 next = UINT16_MAX - v;
        v = u;
        u = next;
    }
    return {u, v, 0, EFI_ABSP_TouchActive};
}

struct Panel {
    Matrix matrix;
    Tracker tracker;
    unsigned rotation;
    EFI_ABSOLUTE_POINTER_STATE state;
    EFI_STATUS pending;
    EFI_ABSOLUTE_POINTER_MODE mode;
    EFI_ABSOLUTE_POINTER_PROTOCOL protocol;

    static EFI_STATUS read(EFI_ABSOLUTE_POINTER_PROTOCOL *self, EFI_ABSOLUTE_POINTER_STATE *out)
    {
        auto &panel = *static_cast<Panel *>(self->WaitForInput);
        EFI_STATUS status = panel.pending;
        if (status == EFI_SUCCESS)
            *out = panel.state;
        panel.pending = EFI_NOT_READY;
        return status;
    }

    void start(int panel, unsigned degrees, int invert_y = -1)
    {
        const auto axes = chooseOrientation(panel, nullptr, UINT32_MAX, invert_y);
        MatrixConfig config;
        config.flipX = axes.flipX;
        config.flipY = axes.flipY;
        matrixReset(matrix, config);
        trackerReset(tracker, {});
        // Model an already running source. Learning time is not a boot measurement.
        for (unsigned i = 0; i < kProbeFrames + kRefFrames; ++i)
            assert(decode(matrix, {i}) == Feed::learning);
        assert(matrix.haveReference);
        rotation = degrees;
        state = {};
        pending = EFI_NOT_READY;
        mode = {0, 0, 0, UINT16_MAX, UINT16_MAX, 0, 0};
        protocol = {nullptr, read, this, &mode};
    }

    void announce(const Frame &frame)
    {
        assert(pending == EFI_NOT_READY);
        if (decode(matrix, frame) != Feed::decoded) {
            pending = EFI_DEVICE_ERROR;
            return;
        }
        trackerUpdate(tracker, matrix.points, matrix.pointCount, frame.ms);
        // An ambiguous sample must not turn into a lift on the previous card.
        if (matrix.pointCount > 1 || trackerLive(tracker) > 1 ||
            trackerActive(tracker, false) != trackerActive(tracker, true)) {
            pending = EFI_DEVICE_ERROR;
            return;
        }
        auto next = state;
        next.ActiveButtons = 0; // lift retains the last tracked position
        for (const auto &t : tracker.t)
            if (t.state == TrackState::active)
                next = pressed(t.x, t.y, rotation);
        if (next.ActiveButtons != state.ActiveButtons ||
            next.CurrentX != state.CurrentX || next.CurrentY != state.CurrentY) {
            state = next;
            pending = EFI_SUCCESS;
        }
    }
};

static Panel panel;

static void protocol_test()
{
    panel.start(kPanelBoe, 90);
    auto &p = panel.protocol;
    EFI_ABSOLUTE_POINTER_STATE s;
    assert(p.GetState(&p, &s) == EFI_NOT_READY);
    panel.announce({20, 29, 35});
    assert(p.GetState(&p, &s) == EFI_SUCCESS && s.ActiveButtons == EFI_ABSP_TouchActive);
    assert(s.CurrentX < 8000 && s.CurrentY > 31000 && s.CurrentY < 33000);
    panel.announce({30, 29, 35});
    assert(p.GetState(&p, &s) == EFI_NOT_READY);
    panel.announce({40, 29, 34});
    auto down = s;
    assert(p.GetState(&p, &s) == EFI_SUCCESS && s.ActiveButtons && s.CurrentX > down.CurrentX);
    auto moved = s;
    panel.announce({50});
    assert(p.GetState(&p, &s) == EFI_NOT_READY); // one missed scan is not a lift
    panel.announce({60});
    panel.announce({70});
    assert(p.GetState(&p, &s) == EFI_SUCCESS && !s.ActiveButtons);
    assert(s.CurrentX == moved.CurrentX && s.CurrentY == moved.CurrentY);
    assert(p.GetState(&p, &s) == EFI_NOT_READY);
}

int main()
{
    protocol_test();
    puts("PASS: synthetic Piano matrix to normalized EFI down, motion and lift");
}
