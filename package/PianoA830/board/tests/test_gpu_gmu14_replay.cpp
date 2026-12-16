/* SPDX-License-Identifier: MIT */
// Run with fixtures/gmu14 from board/tests, or pass a directory extracted
// from the complete captures. See the fixture field list in the README.
#include "A830PowerFakes.h"
#include "A830Qualification.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <limits>
#include <string_view>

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

enum class Policy { Literal, Cap13, Slope, Budget };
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
    int peak = -400;
    unsigned hot = 0, other = 0, halt = 0, soft = 0;
    uint64_t firstHot = 0;
};

struct Predictor {
    // 4 samples, about 300 ms. Project 700 ms including +3 C/s of
    // 13->14 power headroom (about 9% of the ~30 C/s S43 final interval).
    std::array<int, 4> raw{};
    std::array<uint64_t, 4> us{};
    unsigned samples = 0;
    bool admit(uint64_t now, int die) {
        const unsigned slot = samples++ % raw.size();
        const bool warm = samples >= raw.size();
        raw[slot] = die;
        us[slot] = now;
        const unsigned first = samples % raw.size();
        if (!warm) return false;
        const double rise = std::max(0, die - raw[first]) * 1e6 / (now - us[first]);
        return die + .7 * (rise + 30.) < 950.;
    }
};

uint64_t lastHalt;
unsigned halts;
void halt(void *, A830ExitOrigin origin) {
    CHECK(origin == A830ExitOrigin::Raw105);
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
    if (policy == Policy::Literal) guard.setNoBandTop(14);
    if (policy == Policy::Budget) guard.thermal().enableGmu14Burst();
    // The captures begin mid-boot with the ladder already at 14. The actual
    // guard reacquires the daily permit from advancing recorded board rounds.
    guard.thermal().step = 14;
    guard.thermal().filterValid = true;
    guard.thermal().filter16 = initial.filtered * 16;

    Result result;
    Predictor predictor;
    lastHalt = 0;
    halts = 0;
    double offset = 0;
    int vote = 1;
    uint32_t trips = 0;
    for (size_t i = 0; i < points.size(); ++i) {
        const auto &p = points[i];
        const auto &b = *p.board;
        if (i) {
            const auto &prev = points[i - 1];
            const double dt = (p.us - prev.us) / 1e6;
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

        if (policy == Policy::Slope) guard.setNoBandTop(predictor.admit(p.us, raw) ? 14 : 13);
        gEnv.now = p.us * 1000;
        guard.sample(gEnv.now, gpu, A830ExitContext::Guard);
        guard.thermal().selectTable(&skin, 1);
        guard.tick(gEnv.now, gpu, board, true, false, &skin);
        if (guard.latchTrips() > trips) {
            trips = guard.latchTrips();
            if (guard.reason() == A830QualGpuHot) {
                ++result.hot;
                if (!result.firstHot) result.firstHot = p.us;
            } else {
                ++result.other;
            }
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

void print(const char *name, const Result &r, const Result &base) {
    std::printf("  %-7s hot=%u other=%u halt=%u first=%llu peak=%d l14=%.2f l13+=%.2f delta13+=%+.2f downs=%u\n",
                name, r.hot, r.other, r.halt, (unsigned long long)r.firstHot, r.peak, r.at14,
                r.at13plus, r.at13plus - base.at13plus, r.soft);
}
}

int main(int argc, char **argv) {
    CHECK(argc <= 2);
    const std::string directory = argc == 2 ? argv[1] : "fixtures/gmu14";
    const std::array names{"S43-GB1", "S43-GB2", "S44-GB1", "S44-GB2", "S46-GB1"};
    unsigned cells = 0;
    for (const char *name : names) {
        const auto frames = load(directory + "/" + name + ".txt");
        const auto &initial = frames.front();
        const bool tripped = std::string_view(name).starts_with("S43");
        Model model;
        const auto nominal = expand(frames, Shape::LatePeak, false);
        const auto literal = replay(nominal, initial, Policy::Literal, model);
        const auto base = replay(nominal, initial, Policy::Cap13, model);
        const auto slope = replay(nominal, initial, Policy::Slope, model);
        const auto budget = replay(nominal, initial, Policy::Budget, model);
        CHECK(literal.hot == unsigned(tripped));
        CHECK(!literal.halt && !literal.other);
        CHECK(!base.hot && !base.other && !base.halt && base.at14 == 0);
        CHECK(!budget.hot && !budget.other && !budget.halt && budget.at14 > 0);
        if (tripped) {
            const auto exit = std::find_if(frames.begin(), frames.end(), [](const Frame &f) { return f.raw >= 1000; });
            CHECK(exit != frames.end() && literal.firstHot == exit->us);
            CHECK(slope.hot);
        }
        std::printf("%s frames=%zu ticks=%zu seconds=%.2f\n", name, frames.size(), nominal.size(),
                    (frames.back().us - initial.us) / 1e6);
        print("literal", literal, base);
        print("cap13", base, base);
        print("slope", slope, base);
        print("budget", budget, base);
        std::array<unsigned, 3> trips{}, failing{}, other{}, haltCounts{};
        std::array<double, 3> minGain{0, 1e9, 1e9}, minDelta{0, 1e9, 1e9};
        std::array<int, 3> peak{};
        unsigned count = 0;
        for (const Shape shape : {Shape::Linear, Shape::EarlyPeak, Shape::LatePeak})
            for (const bool earlyDemand : {false, true}) {
                const auto series = expand(frames, shape, earlyDemand);
                for (double ambient : {300., 375., 450.})
                    for (double tau : {4., 10., 20.})
                        for (double ratio : {.908, .916, .924, .930}) {
                            model = {ambient, tau, ratio};
                            const auto ref = replay(series, initial, Policy::Cap13, model);
                            const std::array results{ref, replay(series, initial, Policy::Slope, model),
                                                     replay(series, initial, Policy::Budget, model)};
                            for (unsigned k = 0; k < results.size(); ++k) {
                                const Result &r = results[k];
                                trips[k] += r.hot;
                                other[k] += r.other;
                                haltCounts[k] += r.halt;
                                failing[k] += r.hot || r.other || r.halt;
                                peak[k] = std::max(peak[k], r.peak);
                                minGain[k] = std::min(minGain[k], r.at14);
                                minDelta[k] = std::min(minDelta[k], r.at13plus - ref.at13plus);
                            }
                            ++count;
                        }
            }
        cells += count;
        CHECK(!failing[0] && !failing[2] && minGain[2] > 0);
        const std::array labels{"cap13", "slope", "budget"};
        for (unsigned k = 0; k < labels.size(); ++k)
            std::printf("  grid %-6s fails=%u/%u hot=%u other=%u halt=%u worst-peak=%d min-l14=%.2f min-delta13+=%+.2f\n",
                        labels[k], failing[k], count, trips[k], other[k], haltCounts[k], peak[k], minGain[k], minDelta[k]);
    }
    std::printf("PASS: literal controls, cap-13 baseline and budget replay (%u checks, %u model cells)\n", gChecks, cells);
}
