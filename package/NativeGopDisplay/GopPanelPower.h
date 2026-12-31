// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace gopcompose {

// Used under the copy lock. A request can supersede the one in flight. Only the
// work loop publishes a completed wake, so a stale completion cannot light the panel.
struct PanelPower {
    bool wantedOn = true;
    bool pending = false;
    bool ready = true;
    bool wakeComplete = false;
    bool offline = false;   // a wake without verified scan-out: final, nothing lights the panel

    bool request(bool on)
    {
        if (on == wantedOn)
            return false;
        wantedOn = on;
        pending = true;
        wakeComplete = false;
        return true;
    }

    bool begin(bool &on)
    {
        if (!pending || offline)
            return false;
        on = wantedOn;
        pending = false;
        ready = false;
        return true;
    }

    // A panel wake and a backlight-only wake both release presentation. A wake
    // that leaves the flips paused does not: the work loop takes the display offline.
    void finish(bool on, bool scanout = true)
    {
        offline = !scanout;
        ready = on && scanout;
        wakeComplete = ready && wantedOn && !pending;
    }

    // The panel is awake, but its scan-out is not verified after a rate change: nothing is presented, and its wake is asked for again, once.
    void hold()
    {
        ready = wakeComplete = false;
        pending = wantedOn;
    }

    bool canPresent() const { return wantedOn && !pending && ready; }
};

} // namespace gopcompose
