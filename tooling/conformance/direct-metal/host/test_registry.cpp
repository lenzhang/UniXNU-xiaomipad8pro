// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../Registry.h"
#include <cassert>

CASE("failure.too-large") {}
CASE("fault.endless-kernel", 60) {}

int main() {
    assert(cases().size() == 1);
    assert(selectCase("failure.too-large")->seconds == 30);
    for (const char *name : {"", "fault", "fault.", "fault.*", "*", "failure", "failure.too-large:fault.wild-pointer",
                             "fault.endless-kernel", "fault.bystanders-live-on", "fault.wild-pointer", "fault.metal4-feedback"})
        assert(!selectCase(name));
}
