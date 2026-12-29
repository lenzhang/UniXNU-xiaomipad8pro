// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build with -framework CoreFoundation -framework CoreGraphics -framework IOKit.
// Exercise only the size predicate. No display connection or configuration.
#define main bench_main
#include "../piano-bench.c"
#undef main
#include <assert.h>

int main(void) {
    const size_t modes[][4] = {
        {1800, 1202, 3600, 2403}, {1600, 1068, 3200, 2136}, {1400, 935, 2800, 1869},
        {1200, 801, 2400, 1602}, {1000, 668, 2000, 1335}, {1024, 684, 2048, 1368},
    };
    for (size_t i = 0; i < sizeof modes / sizeof *modes; ++i) {
        const size_t *m = modes[i];
        assert(is_hidpi_mode(m[0], m[1], m[2], m[3]));
        assert(is_hidpi_mode(m[1], m[0], m[3], m[2]));
        assert(!is_hidpi_mode(m[0], m[1], m[0], m[1]));
        assert(!is_hidpi_mode(m[0], m[1] - 1, m[2], m[3]));
    }
    puts("test_modes_host: OK");
    return 0;
}
