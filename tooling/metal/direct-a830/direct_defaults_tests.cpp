/* SPDX-License-Identifier: MIT */
// Host test for the shipped Direct defaults (direct_defaults.h and the compute
// default in NativeAdrenoDirectShared.h, rows 2 and 3 there too). No device, no library: pure resolvers.
#include "NativeAdrenoDirectShared.h"
#include "direct_defaults.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/sysctl.h>

namespace d = piano::a830::direct_defaults;
using std::nullopt;

static int failures;
#define REQUIRE(expr)                                                                                  \
    do {                                                                                               \
        if (!(expr)) {                                                                                 \
            std::fprintf(stderr, "%s:%d: REQUIRE failed: %s\n", __FILE__, __LINE__, #expr);            \
            ++failures;                                                                                \
        }                                                                                              \
    } while (0)

// (a) Every shipped default with the environment unset.
static void shipped_defaults()
{
    REQUIRE(d::uche_turnip);
    REQUIRE(d::pipeline_dispatches);
    REQUIRE(d::pipeline_passes);
    REQUIRE(d::compute_depth == 4);
    REQUIRE(d::max_dispatches == 64);
    REQUIRE(d::max_encoder_dispatches == 64);
    REQUIRE(PIANO_DIRECT_DEFAULT_COMPUTE == 1);

    REQUIRE(native_adreno_direct_compute_enabled(nullopt, "", "Safari"));
    REQUIRE(native_adreno_direct_compute_enabled(nullopt, "debug=0x14e", "geekbench_aarch64"));
    REQUIRE(d::resolve_uche_turnip(nullptr));
    REQUIRE(d::resolve_pipeline_dispatches(nullptr, nullptr));
    REQUIRE(d::resolve_pipeline_passes(nullptr, nullptr, true));
    REQUIRE(d::resolve_compute_depth(nullptr) == 4);
    REQUIRE(d::resolve_max_dispatches(nullptr) == 64);
    REQUIRE(d::resolve_encoder_dispatches(nullptr, false, d::resolve_max_dispatches(nullptr)) == 64);
    // Pass pipelining still needs merged passes.
    REQUIRE(!d::resolve_pipeline_passes(nullptr, nullptr, false));
    // The encoder capacity is an array bound, not a default.
    REQUIRE(d::encoder_capacity == 320);
}

// (b) Each override restores the previous behaviour.
static void overrides()
{
    REQUIRE(!native_adreno_direct_compute_enabled("0", "", "Safari"));
    REQUIRE(!native_adreno_direct_compute_enabled("", "", "Safari"));
    REQUIRE(native_adreno_direct_compute_enabled("1", "PIANO_METAL_DIRECT_COMPUTE=0", "Safari"));
    REQUIRE(!native_adreno_direct_compute_enabled("0", "PIANO_METAL_DIRECT_COMPUTE=1", "Safari"));
    REQUIRE(!native_adreno_direct_compute_enabled(nullopt, "debug=0x14e PIANO_METAL_DIRECT_COMPUTE=0", "Safari"));
    REQUIRE(native_adreno_direct_compute_enabled(nullopt, "PIANO_METAL_DIRECT_COMPUTE=1", "Safari"));
    // The last token wins; a token that only ends in the knob name says nothing.
    REQUIRE(!native_adreno_direct_compute_enabled(nullopt, "PIANO_METAL_DIRECT_COMPUTE=1 PIANO_METAL_DIRECT_COMPUTE=0",
                                                  "Safari"));
    REQUIRE(native_adreno_direct_compute_enabled(nullopt, "PIANO_METAL_DIRECT_COMPUTE=0 PIANO_METAL_DIRECT_COMPUTE=1",
                                                 "Safari"));
    REQUIRE(native_adreno_direct_compute_enabled(nullopt, "PREFIX_PIANO_METAL_DIRECT_COMPUTE=0", "Safari"));
    REQUIRE(!native_adreno_direct_compute_enabled(nullopt, "PIANO_METAL_DIRECT_COMPUTE=2", "Safari"));
    REQUIRE(!native_adreno_direct_compute_enabled(nullopt, "PIANO_METAL_DIRECT_COMPUTE=", "Safari"));

    REQUIRE(!d::resolve_uche_turnip("full"));
    REQUIRE(d::resolve_uche_turnip("turnip"));
    REQUIRE(d::resolve_uche_turnip("junk"));
    REQUIRE(!d::resolve_pipeline_dispatches("0", nullptr));
    REQUIRE(d::resolve_pipeline_dispatches("1", ""));
    // Kernel isolation always forces pipelining off.
    REQUIRE(!d::resolve_pipeline_dispatches(nullptr, "other"));
    REQUIRE(!d::resolve_pipeline_dispatches("1", "other,spill"));
    REQUIRE(!d::resolve_pipeline_passes("0", nullptr, true));
    REQUIRE(!d::resolve_pipeline_passes(nullptr, "0", true));
    REQUIRE(!d::resolve_pipeline_passes("0", "0", true));
    REQUIRE(d::resolve_pipeline_passes("1", "1", true));
    REQUIRE(!d::resolve_pipeline_passes("1", "1", false));

    REQUIRE(d::resolve_compute_depth("2") == 2);
    REQUIRE(d::resolve_compute_depth("1") == 1);
    REQUIRE(d::resolve_compute_depth("6") == 6);
    REQUIRE(d::resolve_compute_depth("9") == 6);
    REQUIRE(d::resolve_compute_depth("0") == 1);
    REQUIRE(d::resolve_compute_depth("junk") == 1);
    REQUIRE(d::resolve_compute_depth("") == 1);

    REQUIRE(d::resolve_max_dispatches("16") == 16);
    REQUIRE(d::resolve_max_dispatches("1") == 1);
    REQUIRE(d::resolve_max_dispatches("256") == 256);
    REQUIRE(d::resolve_max_dispatches("0") == 64);
    REQUIRE(d::resolve_max_dispatches("257") == 64);
    REQUIRE(d::resolve_max_dispatches("junk") == 64);

    // An explicit ordinary limit still controls every batch.
    REQUIRE(d::resolve_encoder_dispatches(nullptr, true, 16) == 16);
    REQUIRE(d::resolve_encoder_dispatches(nullptr, true, 128) == 128);
    REQUIRE(d::resolve_encoder_dispatches("320", false, 64) == 320);
    REQUIRE(d::resolve_encoder_dispatches("320", true, 16) == 320);
    REQUIRE(d::resolve_encoder_dispatches("1", false, 64) == 1);
    REQUIRE(d::resolve_encoder_dispatches("0", false, 64) == 64);
    REQUIRE(d::resolve_encoder_dispatches("321", true, 16) == 16);
    REQUIRE(d::resolve_encoder_dispatches("junk", false, 64) == 64);
}

// (c) WindowServer keeps compute off unless the environment or boot arg says 1.
static void window_server()
{
    constexpr auto compositor = "WindowServer";
    REQUIRE(!native_adreno_direct_compute_enabled(nullopt, "", compositor));
    REQUIRE(!native_adreno_direct_compute_enabled(nullopt, "debug=0x14e", compositor));
    REQUIRE(!native_adreno_direct_compute_enabled(nullopt, "PIANO_METAL_DIRECT_COMPUTE=0", compositor));
    REQUIRE(native_adreno_direct_compute_enabled(nullopt, "PIANO_METAL_DIRECT_COMPUTE=1", compositor));
    REQUIRE(native_adreno_direct_compute_enabled("1", "", compositor));
    REQUIRE(native_adreno_direct_compute_enabled("1", "PIANO_METAL_DIRECT_COMPUTE=0", compositor));
    REQUIRE(!native_adreno_direct_compute_enabled("0", "PIANO_METAL_DIRECT_COMPUTE=1", compositor));
    // Only the exact name is exempt.
    REQUIRE(native_adreno_direct_compute_enabled(nullopt, "", "WindowServerX"));
    REQUIRE(native_adreno_direct_compute_enabled(nullopt, "", "windowserver"));
    REQUIRE(native_adreno_direct_compute_enabled(nullopt, "", ""));
}

static bool host_boot_args_name(const char *knob)
{
    return native_adreno_direct_boot_args().find(knob) != std::string::npos;
}

static bool host_boot_args_name_the_knob()
{
    return host_boot_args_name(native_adreno_direct_compute_knob);
}

// The process-level reader follows the same order: master off, environment, boot arg, default.
static void process_reader()
{
    unsetenv("PIANO_METAL_DIRECT");
    unsetenv(native_adreno_direct_compute_knob);
    REQUIRE(std::string(native_adreno_direct_program_name()) != "WindowServer");
    if (!host_boot_args_name_the_knob())
        REQUIRE(native_adreno_direct_compute_requested());
    setenv(native_adreno_direct_compute_knob, "0", 1);
    REQUIRE(!native_adreno_direct_compute_requested());
    setenv(native_adreno_direct_compute_knob, "1", 1);
    REQUIRE(native_adreno_direct_compute_requested());
    // The master switch still wins over everything.
    setenv("PIANO_METAL_DIRECT", "0", 1);
    REQUIRE(!native_adreno_direct_compute_requested());
    REQUIRE(!native_adreno_direct_requested());
    unsetenv("PIANO_METAL_DIRECT");
    unsetenv(native_adreno_direct_compute_knob);
    // Rows 2 and 3: RT and the Direct device ship on (this test is not WindowServer).
    unsetenv(native_adreno_direct_rt_knob);
    unsetenv(native_adreno_direct_render_knob);
    if (!host_boot_args_name(native_adreno_direct_rt_knob))
        REQUIRE(native_adreno_direct_rt_requested());
    if (!host_boot_args_name(native_adreno_direct_render_knob))
        REQUIRE(native_adreno_direct_render_requested());
    setenv(native_adreno_direct_rt_knob, "0", 1);
    REQUIRE(!native_adreno_direct_rt_requested());
    setenv(native_adreno_direct_rt_knob, "1", 1);
    REQUIRE(native_adreno_direct_rt_requested());
    setenv(native_adreno_direct_render_knob, "0", 1);
    REQUIRE(!native_adreno_direct_render_requested());
    setenv(native_adreno_direct_render_knob, "1", 1);
    REQUIRE(native_adreno_direct_render_requested());
    // The master switch still wins over both.
    setenv("PIANO_METAL_DIRECT", "0", 1);
    REQUIRE(!native_adreno_direct_rt_requested());
    REQUIRE(!native_adreno_direct_render_requested());
    // PIANO_METAL_DIRECT=1 is an explicit request for the Direct device; an explicit render value still decides.
    setenv("PIANO_METAL_DIRECT", "1", 1);
    unsetenv(native_adreno_direct_render_knob);
    REQUIRE(native_adreno_direct_render_requested());
    setenv(native_adreno_direct_render_knob, "0", 1);
    REQUIRE(!native_adreno_direct_render_requested());
    unsetenv("PIANO_METAL_DIRECT");
    unsetenv(native_adreno_direct_rt_knob);
    unsetenv(native_adreno_direct_render_knob);
}

// (d) The compositor render default is independent of compute ray queries.
static void render_and_rt()
{
    REQUIRE(PIANO_DIRECT_DEFAULT_RENDER == 1);
    REQUIRE(PIANO_DIRECT_DEFAULT_RT == 1);
    for (const char *program : {"Safari", "geekbench_aarch64", "Finder", "WindowServerX", ""}) {
        REQUIRE(native_adreno_direct_rt_enabled(nullopt, "", program));
        REQUIRE(native_adreno_direct_render_enabled(nullopt, nullopt, "debug=0x14e", program));
    }
    constexpr auto compositor = "WindowServer";
    REQUIRE(native_adreno_direct_rt_enabled(nullopt, "", compositor));
    REQUIRE(!native_adreno_direct_rt_enabled(nullopt, "PIANO_METAL_DIRECT_RT=0", compositor));
    REQUIRE(!native_adreno_direct_render_enabled(nullopt, nullopt, "", compositor));
    REQUIRE(native_adreno_direct_rt_enabled("1", "", compositor));
    REQUIRE(native_adreno_direct_render_enabled(nullopt, "1", "", compositor));
    REQUIRE(native_adreno_direct_rt_enabled(nullopt, "PIANO_METAL_DIRECT_RT=1", compositor));
    REQUIRE(native_adreno_direct_render_enabled(nullopt, nullopt, "PIANO_METAL_DIRECT_RENDER=1", compositor));
    REQUIRE(native_adreno_direct_render_enabled("1", nullopt, "", compositor));

    // A set environment value decides alone: "1" on, anything else off.
    REQUIRE(!native_adreno_direct_rt_enabled("0", "PIANO_METAL_DIRECT_RT=1", "Safari"));
    REQUIRE(!native_adreno_direct_rt_enabled("", "", "Safari"));
    REQUIRE(!native_adreno_direct_rt_enabled("yes", "", "Safari"));
    REQUIRE(native_adreno_direct_rt_enabled("1", "PIANO_METAL_DIRECT_RT=0", "Safari"));
    REQUIRE(!native_adreno_direct_render_enabled(nullopt, "0", "PIANO_METAL_DIRECT_RENDER=1", "Safari"));
    REQUIRE(!native_adreno_direct_render_enabled(nullopt, "junk", "", "Safari"));
    REQUIRE(native_adreno_direct_render_enabled(nullopt, "1", "PIANO_METAL_DIRECT_RENDER=0", "Safari"));

    // Boot arg: the last token of the exact knob wins; other knobs and prefixes say nothing.
    REQUIRE(!native_adreno_direct_rt_enabled(nullopt, "PIANO_METAL_DIRECT_RT=0", "Safari"));
    REQUIRE(!native_adreno_direct_rt_enabled(nullopt, "PIANO_METAL_DIRECT_RT=1 PIANO_METAL_DIRECT_RT=0", "Safari"));
    REQUIRE(native_adreno_direct_rt_enabled(nullopt, "PIANO_METAL_DIRECT_RT=0 PIANO_METAL_DIRECT_RT=1", "Safari"));
    REQUIRE(native_adreno_direct_rt_enabled(nullopt, "X_PIANO_METAL_DIRECT_RT=0", "Safari"));
    REQUIRE(!native_adreno_direct_rt_enabled(nullopt, "PIANO_METAL_DIRECT_RT=", "Safari"));
    REQUIRE(native_adreno_direct_rt_enabled(nullopt, "PIANO_METAL_DIRECT_RENDER=0", "Safari"));
    REQUIRE(!native_adreno_direct_render_enabled(nullopt, nullopt, "PIANO_METAL_DIRECT_RENDER=0", "Safari"));
    REQUIRE(native_adreno_direct_render_enabled(nullopt, nullopt, "PIANO_METAL_DIRECT_RT=0", "Safari"));
    REQUIRE(!native_adreno_direct_render_enabled(nullopt, nullopt, "PIANO_METAL_DIRECT_RENDER=2", "Safari"));

    // The master switch: "0" off before anything else, "1" an explicit Direct-device request.
    REQUIRE(!native_adreno_direct_render_enabled("0", "1", "PIANO_METAL_DIRECT_RENDER=1", "Safari"));
    REQUIRE(native_adreno_direct_render_enabled("1", nullopt, "PIANO_METAL_DIRECT_RENDER=0", "Safari"));
    REQUIRE(!native_adreno_direct_render_enabled("1", "0", "", "Safari"));
    REQUIRE(native_adreno_direct_render_enabled("2", nullopt, "", "Safari"));
    REQUIRE(!native_adreno_direct_render_enabled("2", nullopt, "", compositor));
}

int main()
{
    shipped_defaults();
    overrides();
    window_server();
    process_reader();
    render_and_rt();
    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::puts("direct defaults ok");
    return 0;
}
