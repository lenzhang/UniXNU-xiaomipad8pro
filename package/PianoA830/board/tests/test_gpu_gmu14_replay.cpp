/* SPDX-License-Identifier: MIT */
// Run with fixtures/gmu14 from board/tests, or pass a directory extracted
// from the complete captures. See the fixture field list in the README.
#include "A830PowerFakes.h"
#include "A830Qualification.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>

namespace {
struct Frame {
    uint64_t us, seq;
    int raw, filtered, peak, level, external, skin, skinOk, xo;
    uint32_t boardRound, boardPeriod;
    int msm, quiet;
    uint64_t boardUs[2];
};

std::vector<Frame> load(const std::string &path) {
    std::ifstream in(path);
    CHECK(in);
    std::vector<Frame> result;
    Frame f{};
    while (in >> f.us >> f.seq >> f.raw >> f.filtered >> f.peak >> f.level >> f.external
              >> f.skin >> f.skinOk >> f.xo >> f.boardRound >> f.boardPeriod >> f.msm >> f.quiet
              >> f.boardUs[0] >> f.boardUs[1]) {
        if (!result.empty()) {
            CHECK(f.us > result.back().us);
            CHECK(f.seq > result.back().seq);
        }
        CHECK(f.peak >= f.raw);
        result.push_back(f);
    }
    CHECK(in.eof() && result.size() > 1);
    return result;
}

enum class Policy { Literal, Battery, Ac };
enum class Shape { Linear, EarlyPeak, LatePeak };
struct Model {
    double ambient = 375;
    double tau = 10;
    double ratio = .916;
};

struct Point {
    uint64_t us;
    double raw;
    const Frame *board;
    const Frame *level;
};

std::vector<Point> expand(const std::vector<Frame> &frames, Shape shape, bool earlyDemand) {
    std::vector<Point> result{{frames[0].us, double(frames[0].raw), &frames[0], &frames[0]}};
    for (size_t i = 1; i < frames.size(); ++i) {
        const auto &a = frames[i - 1];
        const auto &b = frames[i];
        const auto n = b.seq - a.seq;
        for (unsigned k = 1; k <= n; ++k) {
            double raw = std::min(a.raw + (b.raw - a.raw) * (double(k) / n), double(b.peak));
            if (shape != Shape::Linear && k < n) {
                // Intra-window peak timing is unknown. An isolated peak and a
                // final-sample cliff both preserve the actual sample at b.
                if (shape == Shape::LatePeak && b.raw - a.raw >= 90 && b.raw >= 900)
                    raw = std::min(a.raw, b.peak);
                const unsigned slot = shape == Shape::EarlyPeak ? 1 : unsigned(n - 1);
                if (k == slot && (b.peak > b.raw || shape == Shape::EarlyPeak))
                    raw = b.peak;
            }
            const auto us = a.us + (b.us - a.us) * k / n;
            const bool earlyTop = earlyDemand && b.level >= 13 && a.level < 13 && a.external == 14;
            if (earlyTop && k == 1) result.back().level = &b;
            result.push_back({us, raw, k == n ? &b : &a, k == n || earlyTop ? &b : &a});
        }
    }
    return result;
}

struct Result {
    double at14 = 0;
    double at13plus = 0;
    std::array<double, 6> bandSeconds{};
    int peak = -400, filteredPeak = -400, xoPeak = -400;
    unsigned passive = 0, halReport = 0, dieCritical = 0, xoCritical = 0;
    unsigned hot = 0, other = 0, halt = 0, soft = 0;
};

uint64_t lastHalt;
unsigned halts;
void halt(void *, A830ExitOrigin origin) {
    CHECK(origin == A830ExitOrigin::Raw125);
    if (lastHalt != gEnv.now) ++halts;
    lastHalt = gEnv.now;
}

Result replay(const std::vector<Point> &points, const Frame &initial, Policy policy, const Model &model) {
    resetAll();
    A830PowerState power;
    A830Recovery recovery;
    A830Qualification guard;
    gQueuePower = &power;
    gEnv.now = points.front().us * 1000;
    CHECK(power.init({}, gIo, gPowerEnv, gPowerOps) == kIOReturnSuccess);
    CHECK(recovery.init({}, gIo, gPowerEnv, gPowerOps, gRecoveryOps, &power) == kIOReturnSuccess);
    power.start(1, 2);
    guard.init(&power, &recovery, true, halt);
    guard.fullopp();
    guard.daily();
    CHECK(guard.setTop(14));
    // The captures begin mid-boot with the ladder already at 14. The actual
    // guard reacquires the daily permit from advancing recorded board rounds.
    guard.thermal().step = 14;
    guard.thermal().filterValid = true;
    guard.thermal().filter16 = initial.filtered * 16;

    Result result;
    lastHalt = 0;
    halts = 0;
    double offset = 0;
    int vote = 1;
    uint32_t trips = 0;
    int priorRaw = -400, priorXo = -400;
    unsigned band = 0;
    for (size_t i = 0; i < points.size(); ++i) {
        const auto &p = points[i];
        const auto &b = *p.board;
        if (i) {
            const auto &prev = points[i - 1];
            const double dt = (p.us - prev.us) / 1e6;
            result.bandSeconds[band] += dt;
            if (vote == 14) result.at14 += dt;
            if (vote >= 13) result.at13plus += dt;
            if (policy != Policy::Literal) {
                const double e = std::exp(-dt / model.tau);
                const double heat = std::max(0., p.raw - model.ambient - (prev.raw - model.ambient) * e);
                // Both levels <=13 use P13. Give no extra cooling credit
                // for a modeled 12 or lower vote. Apply power on the preceding interval.
                const double scale = (vote == 14 ? 1. : model.ratio) /
                                     (prev.level->level == 14 ? 1. : model.ratio);
                offset = e * offset + heat * (scale - 1.);
            }
        }
        const int raw = int(std::lround(p.raw + offset));
        result.peak = std::max(result.peak, raw);
        result.xoPeak = std::max(result.xoPeak, b.xo);
        result.passive += priorRaw < 950 && raw >= 950;
        result.halReport += priorRaw < 1050 && raw >= 1050;
        result.dieCritical += priorRaw < 1250 && raw >= 1250;
        result.xoCritical += priorXo < 900 && b.xo >= 900;
        priorRaw = raw;
        priorXo = b.xo;
        Sm8750TsensSample gpu{};
        gpu.valid = 0xff;
        gpu.max_deci = raw;
        for (auto &deci : gpu.deci) deci = int16_t(raw);
        piano_gpu_temps board{};
        board.version = PIANO_GPU_TEMPS_VERSION;
        board.state = PIANO_BOARD_TEMPS_RUNNING;
        board.valid = 3;
        board.rounds = b.boardRound;
        board.period_ms = b.boardPeriod;
        board.milli_c[0] = b.msm;
        board.milli_c[1] = b.quiet;
        for (unsigned z = 0; z < 2; ++z) {
            board.sample_us[z] = b.boardUs[z];
            board.age_ms[z] = (p.us - b.boardUs[z]) / 1000;
        }
        piano_skin_temps skin{};
        constexpr uint32_t required = (1u << PIANO_SKIN_BATTERY) | (1u << PIANO_SKIN_QUIET)
                                      | (1u << PIANO_SKIN_WIFI) | (1u << PIANO_SKIN_MSM);
        skin.version = PIANO_SKIN_TEMPS_VERSION;
        skin.state = PIANO_BOARD_TEMPS_RUNNING;
        skin.skin_policy = 1;
        skin.valid = required | (1u << PIANO_SKIN_XO);
        skin.virtual_used = required;
        skin.virtual_valid = b.skinOk;
        skin.virtual_milli_c = b.skin * 100;
        skin.milli_c[PIANO_SKIN_XO] = b.xo * 100;

        gEnv.now = p.us * 1000;
        guard.sample(gEnv.now, gpu, A830ExitContext::Guard);
        guard.thermal().selectTable(&skin, 1, 0, policy == Policy::Ac);
        guard.tick(gEnv.now, gpu, board, true, false, &skin);
        band = guard.thermal().activeBand();
        result.filteredPeak = std::max(result.filteredPeak, guard.thermal().filter16 / 16);
        if (guard.latchTrips() > trips) {
            trips = guard.latchTrips();
            if (guard.reason() == A830QualGpuHot) ++result.hot;
            else ++result.other;
        }
        const int request = p.level->level >= 13 ? 14 : p.level->level;
        const int cap = power.qualificationEffectiveCap(A830ExitContext::Dcvs, 14);
        vote = std::min({request, p.level->external, cap});
        power.noteVoted(uint8_t(vote), A830Qualification::defaultBus(uint8_t(vote)));
    }
    result.halt = halts;
    result.soft = guard.thermal().downs;
    return result;
}

bool hardEvent(const Result &r) {
    return r.dieCritical || r.xoCritical || r.hot || r.other || r.halt;
}

void print(const char *name, const Result &r) {
    std::printf("  %-8s raw=%d filtered=%d xo=%d passive95=%u report105=%u critical125=%u xo90=%u "
                "hot=%u other=%u halt=%u l14=%.2f l13+=%.2f downs=%u skin-s=%.2f/%.2f/%.2f/%.2f/%.2f/%.2f\n",
                name, r.peak, r.filteredPeak, r.xoPeak, r.passive, r.halReport, r.dieCritical, r.xoCritical,
                r.hot, r.other, r.halt, r.at14, r.at13plus, r.soft, r.bandSeconds[0], r.bandSeconds[1],
                r.bandSeconds[2], r.bandSeconds[3], r.bandSeconds[4], r.bandSeconds[5]);
}

struct Grid {
    double min14 = 1e9, min13plus = 1e9;
    int maxRaw = -400, maxFiltered = -400;
    unsigned dieCritical = 0, xoCritical = 0, halReport = 0, failures = 0;

    void add(const Result &r) {
        min14 = std::min(min14, r.at14);
        min13plus = std::min(min13plus, r.at13plus);
        maxRaw = std::max(maxRaw, r.peak);
        maxFiltered = std::max(maxFiltered, r.filteredPeak);
        dieCritical += r.dieCritical;
        xoCritical += r.xoCritical;
        halReport += r.halReport;
        failures += hardEvent(r);
    }

    void print(const char *name, unsigned count) const {
        std::printf("  grid %-8s fails=%u/%u critical125=%u xo90=%u report105=%u worst-raw=%d worst-filtered=%d "
                    "min-l14=%.2f min-l13+=%.2f\n", name, failures, count, dieCritical, xoCritical,
                    halReport, maxRaw, maxFiltered, min14, min13plus);
    }
};
}

int main(int argc, char **argv) {
    CHECK(argc <= 2);
    const std::string directory = argc == 2 ? argv[1] : "fixtures/gmu14";
    const std::array names{"S43-GB1", "S43-GB2", "S44-GB1", "S44-GB2", "S46-GB1"};
    unsigned cells = 0;
    for (const char *name : names) {
        const auto frames = load(directory + "/" + name + ".txt");
        const auto &initial = frames.front();
        const auto nominal = expand(frames, Shape::LatePeak, false);
        const auto literal = replay(nominal, initial, Policy::Literal, {});
        const auto battery = replay(nominal, initial, Policy::Battery, {});
        const auto ac = replay(nominal, initial, Policy::Ac, {});
        std::printf("%s frames=%zu ticks=%zu seconds=%.2f\n", name, frames.size(), nominal.size(),
                    (frames.back().us - initial.us) / 1e6);
        print("literal", literal);
        print("battery", battery);
        print("AC", ac);
        CHECK(!hardEvent(literal) && !hardEvent(battery) && !hardEvent(ac));
        CHECK(battery.at14 > 0 && ac.at14 > 0);
        Grid gridBattery, gridAc;
        unsigned count = 0;
        for (const Shape shape : {Shape::Linear, Shape::EarlyPeak, Shape::LatePeak})
            for (const bool earlyDemand : {false, true}) {
                const auto series = expand(frames, shape, earlyDemand);
                for (double ambient : {300., 375., 450.})
                    for (double tau : {4., 10., 20.})
                        for (double ratio : {.908, .916, .924, .930}) {
                            const Model model{ambient, tau, ratio};
                            gridBattery.add(replay(series, initial, Policy::Battery, model));
                            gridAc.add(replay(series, initial, Policy::Ac, model));
                            ++count;
                        }
            }
        cells += count;
        gridBattery.print("battery", count);
        gridAc.print("AC", count);
        CHECK(!gridBattery.failures && !gridAc.failures);
    }
    std::printf("PASS: stock-trip replay (%u checks, %u model cells per power source)\n", gChecks, cells);
}
