// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The last percent, full and the held limit with the charger in (docs/drivers/charging-policy.md 33.8), through the real link, policy and
// contract decoder. The power side is a MODEL: the buck holds the system at the float it is told, gives at most 90 % of its input limit, and
// the parallel packs (one cell, R in series) take or give the rest. It was fitted to the owner's reading of 2027-01-01 at 99 % with
// the limit just switched on: float 4400 under fuller cells, 1.1-1.3 A out of the battery, the buck near 0.
#include <cstdio>
#include <cstdlib>

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); } } while (0)
#include "ChargeBench.h"
#include "BatteryMap.h"

using namespace pianopower;
using namespace pianopower::test;

static Options product()
{
    Options o;
    o.installed = o.order = o.caps = o.qc = o.fvHot = o.stockTable = true;
    return o;
}

static Charger ppsCharger(unsigned ppsMa = 3000)   // the Xiaomi charger as the policy sees it after the pump: fixed 9 V 3 A and a PPS range
{
    Charger c = fixedOnly();
    c.type = PIANO_CHG_T_PPS;
    c.fw[1][2] = 3000; c.fixed9RdoMa = 1600;
    c.n = c.ppsObject = 3;
    c.fw[2][0] = 5000; c.fw[2][1] = 11000; c.fw[2][2] = ppsMa;
    return c;
}

// The Xiaomi charger as its firmware reports it after MiPPS (fixtures/xiaomi_orig_pad1_20261213.h): the ranges first, and a request
// in force, object 7, that no table names.
static Charger xiaomiCharger()
{
    Charger c;
    const uint32_t l[4][3] = {{3600, 10000, 5000}, {3600, 11000, 5000}, {5000, 5000, 3000}, {9000, 9000, 3000}};
    for (unsigned i = 0; i < 4; ++i) for (unsigned k = 0; k < 3; ++k) c.fw[i][k] = l[i][k];
    c.n = 4; c.fixed9Object = 2; c.fixed9RdoMa = 1600; c.ppsObject = 7;
    c.type = PIANO_CHG_T_PPS;
    return c;
}

struct Tablet : Bench {
    static constexpr double kFullMah = 9200, kOhm = 0.04;
    double mah, loadMw = 9000, buckMw = 0;
    int battMa = 0;
    unsigned flips = 0, drains = 0;   // status changes; seconds in which the battery gave current
    bool shown = false;
    ChargingShown status;

    static Options options(bool canon) {Options o = product(); o.canon = canon; return o;}
    Tablet(const Charger &c, double percent, bool limit) : Bench(c, options(c.ppsObject == 7))
    {
        if (c.ppsObject == 7) rdo = 0x7301f441u;
        link.cfg.source_max = 1;
        link.syncPpsOption(m);
        CHECK(!piano_charge_config_limit(&link.cfg, limit, 80, 75));
        mah = kFullMah * percent / 100;
        power(0);
    }
    double percent() const {return mah * 100 / kFullMah;}
    double ocv() const {return percent() >= 90 ? 4300 + (percent() - 90) * 16 : 3700 + (percent() - 40) * 12;}   // 4.46 V at 100 %, 4.18 at 80 %
    void power(double seconds)
    {
        const double cell = ocv(), most = connected ? 0.9 * icl * bus / 1000 : 0;
        const double spare = (most - loadMw) / cell * 1000;   // what the charger has beyond the system, as battery current
        double ma = -loadMw / cell * 1000;                    // no charger: the battery runs the tablet
        if (most > 0 && enable) {
            ma = std::min({(fv - cell) / kOhm, double(fcc), spare});
            if (ma > 0 && ma < 150 && percent() > 99.5) ma = 0;   // the PMIC ends the charge itself
        } else if (most > 0) {   // the charge off: the rail is held at the float, and fuller cells feed it down to there
            ma = std::max(ma, std::min({0.0, spare, (fv - cell) / kOhm}));
        }
        battMa = int(ma);
        buckMw = connected ? loadMw + ma * cell / 1000 : 0;
        mah = std::min(kFullMah, mah + ma * seconds / 3600);
        for (auto &g : packs) {
            g.currentMa = battMa / 2; g.averageMa = battMa / 2;
            g.voltageMv = int(cell + ma * kOhm);
            g.fullMah = int(kFullMah / 2); g.remainingMah = int(mah / 2);
            g.socPct = int(percent() + 0.5);
            g.status = percent() > 99.8 ? kGaugeFc : 0;
        }
    }
    void second()
    {
        power(1);
        tick(1000);
        const bool full = combinePacks(packs, 2).full;
        const bool now_shown = status.step(connected && !full && !link.st.hold && enable, battMa >= kChargingShownMa, connected, unsigned(percent()), now);
        if (now_shown != shown) ++flips;
        shown = now_shown;
        if (battMa < -20) ++drains;
    }
    void run(unsigned seconds) {for (unsigned i = 0; i < seconds; ++i) second();}
    void mark() {flips = drains = 0;}
    void unplug() {connected = false; port.attached = port.sourceSeen = false; ch.type = 0; bus = 0; ch.pd = false;}
};

// Rule 1: while it charges, the battery takes current through every ordinary change of load, until it is full. Then rule 2.
static void tail(const Charger &source)
{
    static const double loads[] = {9000, 14000, 11000, 13500, 9500, 12500};   // W, the owner's 9-14 W
    Tablet t(source, 97, false);
    t.run(30);
    CHECK(t.path() == PIANO_CHG_PATH_PPS_9V && t.icl == 2800 && t.fv == 4480);
    t.mark();
    unsigned s = 0;
    for (; s < 7200 && t.link.plan.why_off != PIANO_CHG_OFF_FULL; ++s) {
        t.loadMw = loads[s / 20 % 6];
        t.second();
        if (t.link.plan.why_off == PIANO_CHG_OFF_NONE && t.percent() < 99.5) CHECK(t.battMa >= kChargingShownMa);
    }
    CHECK(t.link.plan.why_off == PIANO_CHG_OFF_FULL && t.percent() > 99.5 && t.drains == 0);
    CHECK(t.flips <= 1 && !t.shown);                       // one change of the status: from charging to full
    // full: an hour of the same load, all of it from the charger, at 9 V
    t.mark();
    const double at = t.mah;
    for (s = 0; s < 3600; ++s) {t.loadMw = loads[s / 20 % 6]; t.second();}
    CHECK(t.bus == 9000 && t.path() == PIANO_CHG_PATH_PPS_9V && t.fv == 4480 && !t.enable);
    CHECK(t.drains == 0 && t.mah == at && t.flips == 0);
}

// Rules 2 and 3: the limit switched on at 99 %, and reached at 80 %: the percentage stands still.
static void held(const Charger &source)
{
    for (double percent : {99.0, 80.0}) {
        Tablet t(source, percent, percent < 90);
        t.run(30);
        if (percent > 90) {CHECK(t.enable); CHECK(!piano_charge_config_limit(&t.link.cfg, 1, 80, 75));}
        t.run(10);
        CHECK(t.link.st.hold && !t.enable && t.fv == 4480 && t.link.plan.fv_why == PIANO_CHG_FV_WHY_FULL);
        t.mark();
        const double at = t.mah;
        for (unsigned s = 0; s < 3600; ++s) {t.loadMw = s / 30 % 2 ? 14000 : 9000; t.second();}
        CHECK(t.bus == 9000 && t.icl == 2800 && t.mah == at && t.drains == 0 && t.flips == 0 && t.buckMw >= 9000);
        // a peak above the charger's power: the battery helps, and only for as long as it lasts
        t.loadMw = 35000; t.run(30);
        CHECK(t.battMa < -1000 && t.buckMw > 20000);
        t.loadMw = 9000; t.run(2);
        CHECK(t.battMa == 0);
        t.mark(); t.run(600);
        CHECK(t.drains == 0 && t.link.st.hold && !t.enable);
    }
}

// Rule 3: a peak in the tail, and at full, is put back once it is over; the status does not flip for it.
static void peaks(const Charger &source)
{
    Tablet t(source, 97, false);
    t.run(120);
    t.mark();
    CHECK(t.shown);
    for (unsigned k = 0; k < 6; ++k) {
        t.loadMw = 35000; t.run(30);
        CHECK(t.battMa < -1000);
        t.loadMw = 9000; t.run(60);
        CHECK(t.battMa > 500);
    }
    CHECK(t.flips == 0);
    t.loadMw = 35000; t.run(90);       // a minute is the most the status stands without a charge
    CHECK(!t.shown);
    t.loadMw = 9000; t.run(3600 * 2);
    CHECK(t.link.plan.why_off == PIANO_CHG_OFF_FULL);
    t.loadMw = 45000;                  // a little more than 1 % out of a full battery
    for (unsigned s = 0; s < 600 && t.percent() > 98.8; ++s) t.second();
    CHECK(t.percent() < 98.9 && t.percent() > 98);
    const double low = t.mah;
    t.loadMw = 9000; t.run(20);
    CHECK(t.enable && t.battMa > 0);
    t.run(3600 * 2);
    CHECK(t.mah > low && t.percent() > 99.5);
}

// A charger that drops PPS in the tail: 5 V, its fixed 9 V, and 5 V when that goes too. The charge goes on meanwhile.
static void dropped(const Charger &source)
{
    Tablet t(source, 97, false);
    t.run(60);
    CHECK(t.path() == PIANO_CHG_PATH_PPS_9V);
    t.refuse.insert(key(PIANO_CHG_PPS, piano_charge_pps_word(9000, 3000)));
    auto start = t.writes.size();
    t.run(60);
    CHECK(t.wrote(PIANO_CHG_PD_FIXED, 5000, start) && t.path() == PIANO_CHG_PATH_PD_9V && t.bus == 9000 && t.icl == 1600 && t.enable && !t.barrierFails);
    t.ch.fixed9Object = 0; t.ch.n = 1; t.ch.fw[0][0] = t.ch.fw[0][1] = 5000; t.ch.fw[0][2] = 3000; t.bus = 5000; t.rdo = fixedRdo(1, 3000);   // the source resets and offers 5 V alone
    start = t.writes.size();
    t.run(120);
    CHECK(t.bus == 5000 && t.enable && t.icl > 1600 && t.link.st.hv != PIANO_CHG_HV_ON && !t.wrote(PIANO_CHG_PD_FIXED, 9000, start));
    // the same while held: the system comes back to the charger at each step
    Tablet h(source, 99, true);
    h.run(60);
    CHECK(h.link.st.hold && h.path() == PIANO_CHG_PATH_PPS_9V);
    h.refuse.insert(key(PIANO_CHG_PPS, piano_charge_pps_word(9000, 3000)));
    h.run(60);
    h.mark(); h.run(300);
    CHECK(h.path() == PIANO_CHG_PATH_PD_9V && h.icl == 1600 && h.drains == 0 && !h.enable);
}

// The Xiaomi charger's PPS 9 V: more than 1600 mA is drawn on the request read back and an answer, and never more than either names.
static void listed()
{
    const uint32_t word = piano_charge_pps_word(9000, 3000);
    {   // the request read back names less than was asked
        Tablet t(xiaomiCharger(), 97, false);
        t.overridePpsMa = 2000;
        t.run(40);
        CHECK(t.path() == PIANO_CHG_PATH_PPS_9V && t.bus == 9000 && t.icl == 2000);
    }
    {   // 9 V on the bus, but the request is never answered: not a contract; the fixed object instead
        Tablet t(xiaomiCharger(), 97, false);
        t.mute = PIANO_CHG_PPS;
        for (unsigned s = 0; s < 60; ++s) {t.second(); CHECK(t.bus < 6000 || t.icl <= 1600);}
        CHECK(t.path() == PIANO_CHG_PATH_PD_9V && t.icl == 1600 && !t.barrierFails);
    }
    {   // the renewal is refused: the way down begins with that answer, not at the end of the lease
        Tablet t(xiaomiCharger(), 97, false);
        t.run(40);
        CHECK(t.icl == 2800);
        t.refuse.insert(key(PIANO_CHG_PPS, word));
        const auto start = t.writes.size();
        for (unsigned s = 0; s < 6 && !t.count(PIANO_CHG_PPS, start); ++s) t.second();
        CHECK(t.count(PIANO_CHG_PPS, start) == 1);
        t.run(1);
        CHECK(t.link.st.hv != PIANO_CHG_HV_ON);
    }
    {   // the renewals go unanswered: 8 s, then the same
        Tablet t(xiaomiCharger(), 97, false);
        t.run(40);
        t.mute = PIANO_CHG_PPS;
        const auto start = t.writes.size();
        t.run(14);
        CHECK(t.wrote(PIANO_CHG_PD_FIXED, 5000, start));
        t.run(40);
        CHECK(t.path() == PIANO_CHG_PATH_PD_9V && t.icl == 1600 && !t.barrierFails);
    }
}

static void detach(const Charger &source)
{
    for (bool limit : {false, true}) {
        Tablet t(source, 97, limit);
        t.run(60);
        CHECK(t.path() == PIANO_CHG_PATH_PPS_9V && t.shown == !limit);
        t.unplug();
        const auto start = t.writes.size();
        t.second();
        CHECK(!t.shown);                    // the status follows at once
        t.run(30);
        CHECK(!t.count(PIANO_CHG_PPS, start) && !t.wrote(PIANO_CHG_PD_FIXED, 9000, start) && t.link.st.hv != PIANO_CHG_HV_ON);
        CHECK(t.battMa < -1000 && !t.link.st.attached);
    }
}

// What else stops the charge still withdraws the voltage and the float: a rest is not a protection.
static void protections(const Charger &source)
{
    Tablet t(source, 99, true);
    t.run(60);
    CHECK(t.link.st.hold && t.bus == 9000 && t.fv == 4480);
    for (auto &g : t.packs) g.tempDeciC = 490;
    t.run(20);
    CHECK(t.fv == 4060 && !t.enable);
    for (auto &g : t.packs) g.tempDeciC = 551;
    t.run(20);
    CHECK(t.fv == 4060 && !t.enable && t.bus == 5000);
    for (auto &g : t.packs) g.tempDeciC = 300;
    t.run(60);
    CHECK(t.fv == 4480 && !t.enable && t.bus == 9000 && t.icl == 2800);
    for (auto &g : t.packs) g.tempDeciC = -120;
    t.run(20);
    CHECK(!t.enable && t.bus == 5000 && t.link.st.cold);
    for (auto &g : t.packs) g.tempDeciC = 300;
    t.run(60);
    CHECK(t.fv == 4480 && t.bus == 9000);
    t.link.cfg.pause = 1; t.run(20);
    CHECK(t.fv == 4480 && !t.enable && t.bus == 9000);   // a pause leaves the contract and the float as it finds them
    t.link.cfg.pause = 0; t.run(60);
    t.packsFresh = false; t.run(20);
    CHECK(t.fv == 4400 && !t.enable && t.bus == 5000);
}

// A cell above its ceiling rests the same way: no charge into it, and the charger still runs the tablet.
static void ceiling()
{
    Bench b(ppsCharger(), product());
    b.link.cfg.source_max = 1;
    b.link.syncPpsOption(b.m);
    CHECK(!piano_charge_config_limit(&b.link.cfg, 0, 80, 75));
    CHECK(b.untilOn());
    b.packs[0].voltageMv = 4485;
    b.ticks(20);
    CHECK(b.link.plan.why_off == PIANO_CHG_OFF_CELL_FV && !b.enable && b.bus == 9000 && b.fv == 4480 && b.icl == 2800);
    b.packs[0].voltageMv = 4460;
    b.ticks(2);
    CHECK(b.enable && b.bus == 9000 && b.raises == 1);
}

// No PPS, fixed 9 V. With 3 A it is the PPS case; at 1600 mA (13 W) loads of 9-14 W are carried but for the highest.
static void fixed()
{
    for (bool more : {true, false}) {
        Charger c = fixedOnly();
        c.fw[1][2] = 3000; c.fixed9RdoMa = 1600; c.moreCurrent = more;
        Tablet t(c, 94, false);
        t.run(60);
        CHECK(t.path() == PIANO_CHG_PATH_PD_9V && t.icl == (more ? 3000u : 1600u));
        t.mark();
        const double from = t.mah;
        for (unsigned s = 0; s < 1200; ++s) {t.loadMw = s / 20 % 3 == 2 ? 14000 : 9000; t.second();}
        CHECK(t.flips == 0 && t.mah > from && (more ? t.drains == 0 : t.drains > 0));
        CHECK(!piano_charge_config_limit(&t.link.cfg, 1, 80, 75));
        t.loadMw = 11000; t.run(20); t.mark(); t.run(600);
        CHECK(t.link.st.hold && t.drains == 0 && t.bus == 9000);
    }
}

static void shownWords()
{
    ChargingShown s;
    CHECK(!s.step(true, false, true, 98, 1000) && s.step(true, true, true, 98, 2000));
    CHECK(s.step(true, false, true, 98, 61999) && !s.step(true, false, true, 98, 62000) && !s.step(true, false, true, 98, 62001));
    CHECK(s.step(true, true, true, 98, 70000) && !s.step(false, true, true, 98, 70001) && !s.step(true, false, true, 98, 70002));   // not allowed: at once
    CHECK(s.step(true, true, true, 20, 80000) && !s.step(true, false, true, 20, 80001));                                         // low battery: at once
    CHECK(s.step(true, true, true, 98, 90000) && !s.step(true, false, false, 98, 90001) && !s.step(true, false, true, 98, 90002));   // the plug is gone, the firmware still says AC
}

int main()
{
    for (const Charger &source : {ppsCharger(), xiaomiCharger()}) {
        tail(source);
        held(source);
        peaks(source);
        dropped(source);
        detach(source);
        protections(source);
    }
    listed();
    ceiling();
    fixed();
    shownWords();
    std::printf("direct supply: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
