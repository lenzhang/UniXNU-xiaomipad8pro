/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for userland/menubar/ErhaiVersion.h. */
#include "ErhaiVersion.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    bool ok = false;
    assert(erhai_version_compare_strings("v0.6.0", "0.6.0", &ok) == 0 && ok);
    assert(erhai_version_compare_strings("v0.6.1", "0.6.0", &ok) > 0 && ok);
    assert(erhai_version_compare_strings("0.6.0", "v0.6.1", &ok) < 0 && ok);
    assert(erhai_version_compare_strings("v0.10.0", "0.6.1", &ok) > 0 && ok);
    assert(erhai_version_compare_strings("1.0.0", "v0.9.9", &ok) > 0 && ok);

    assert(erhai_version_compare_strings("v0.2.0-dp2", "0.2.0-dp2", &ok) == 0 && ok);
    assert(erhai_version_compare_strings("v0.2.0-dp10", "0.2.0-dp2", &ok) > 0 && ok);
    assert(erhai_version_compare_strings("v0.2.0", "0.2.0-dp2", &ok) > 0 && ok);
    assert(erhai_version_compare_strings("v0.2.0-dp2", "0.3.0-dp1", &ok) < 0 && ok);
    assert(erhai_version_compare_strings("1.0.0-rc", "v0.2.2", &ok) > 0 && ok);
    assert(erhai_version_compare_strings("1.0.0-rc", "1.0.0-dp2", &ok) > 0 && ok);
    assert(erhai_version_compare_strings("v1.0.0-rc", "1.0.0-rc", &ok) == 0 && ok);
    assert(erhai_version_compare_strings("1.0.0-rc1", "v1.0.0-rc.1", &ok) == 0 && ok);
    assert(erhai_version_compare_strings("1.0.0-rc2", "1.0.0-rc1", &ok) > 0 && ok);
    assert(erhai_version_compare_strings("v1.0.0", "1.0.0-rc2", &ok) > 0 && ok);
    assert(erhai_version_compare_strings("v1.0.0", "1.0.0-rc", &ok) > 0 && ok);
    const char *bad[] = { NULL, "", "v0.6", "0.6.0-rc.", "0.6.0-alpha1", "0.6.0.1", " 0.6.0", "999999999999.0.0" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        assert(erhai_version_compare_strings(bad[i], "0.6.0", &ok) == 0 && !ok);
    }

    /* The boot line's release (kern.bootargs) */
    char v[64];
    assert(erhai_version_from_boot_args("a=1 piano-version=1.2.1-0a1b2c3d piano-userland=ff", v, sizeof v) && !strcmp(v, "1.2.1"));
    assert(erhai_version_from_boot_args("piano-version=1.0.0-rc-deadbeef", v, sizeof v) && !strcmp(v, "1.0.0-rc"));
    assert(erhai_version_from_boot_args("piano-version=1.2.1", v, sizeof v) && !strcmp(v, "1.2.1"));
    assert(erhai_version_from_boot_args("piano-version=1.2.0-aaaaaaaa x piano-version=1.2.1-bbbbbbbb", v, sizeof v) &&
           !strcmp(v, "1.2.1"));
    const char *none[] = { NULL, "", "piano-userland=1.2.1", "piano-version=", "piano-version=39fbefab5-0a1b2c", "piano-version=mac-1",
                           "xpiano-version=1.2.1-0a1b2c3d" };
    for (size_t i = 0; i < sizeof(none) / sizeof(none[0]); ++i) assert(!erhai_version_from_boot_args(none[i], v, sizeof v));
    char tiny[4];
    assert(!erhai_version_from_boot_args("piano-version=1.2.1-0a1b2c3d", tiny, sizeof tiny));
    assert(erhai_version_skew("1.2.1", "1.2.0") > 0);
    assert(erhai_version_skew("1.2.0", "1.2.1") < 0);
    assert(erhai_version_skew("1.2.1", "v1.2.1") == 0);
    assert(erhai_version_skew(NULL, "1.2.0") == 0 && erhai_version_skew("1.2.1", NULL) == 0);
    puts("version_test: passed");
    return 0;
}
