// SPDX-License-Identifier: MIT
// Link this test translation unit into the upstream test executable.
// Selection happens in that process, before its framework invokes the case.
#include <mlx/device.h>
#include <mlx/random.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
struct Selection {
    Selection() {
        using namespace mlx::core;
        const char *backend = std::getenv("DIRECT_ML_BACKEND");
        if (!backend || std::strcmp(backend, "host") == 0) return;
        unsigned seed = std::strtoul(std::getenv("DIRECT_ML_SEED"), nullptr, 10);
        Device requested(std::strcmp(backend, "gpu") == 0 ? Device::gpu : Device::cpu);
        set_default_device(requested);
        random::seed(seed);
        if (default_device() == requested)
            std::fprintf(stderr, "direct-ml selected %s %u\n", backend, seed);
    }
} selection;
}
