/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* MAJOR.MINOR.PATCH[-dpN] version parser (Piano CHANGELOG.en.md) and comparator for GitHub release tags. */
#ifndef ERHAI_MENUBAR_VERSION_H
#define ERHAI_MENUBAR_VERSION_H

#include <stdbool.h>
#include <stdint.h>

static inline bool erhai_version_parse(const char *s, uint32_t out[4]) {
    if (!s || !out) return false;
    if (*s == 'v' || *s == 'V') ++s;
    for (int i = 0; i < 4; ++i) {
        if (i == 3) {
            // A final release follows previews of the same core version.
            if (!*s) { out[i] = UINT32_MAX; return true; }
            if (*s++ != '-' || *s++ != 'd' || *s++ != 'p') return false;
        }
        if (*s < '0' || *s > '9') return false;
        uint64_t v = 0;
        while (*s >= '0' && *s <= '9') {
            v = v * 10u + (uint64_t)(*s++ - '0');
            if (v > UINT32_MAX) return false;
        }
        out[i] = (uint32_t)v;
        if (i < 2 && *s++ != '.') return false;
    }
    return *s == '\0';
}

static inline int erhai_version_compare_strings(const char *a, const char *b, bool *ok) {
    uint32_t va[4], vb[4];
    if (!erhai_version_parse(a, va) || !erhai_version_parse(b, vb)) {
        if (ok) *ok = false;
        return 0;
    }
    if (ok) *ok = true;
    for (int i = 0; i < 4; ++i) {
        if (va[i] != vb[i]) return va[i] < vb[i] ? -1 : 1;
    }
    return 0;
}

#endif /* ERHAI_MENUBAR_VERSION_H */
