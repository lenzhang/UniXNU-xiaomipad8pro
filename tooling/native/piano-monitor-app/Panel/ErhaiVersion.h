/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* MAJOR.MINOR.PATCH[-dpN|-rc[N|.N]] version parser and comparator for GitHub release tags. */
#ifndef ERHAI_MENUBAR_VERSION_H
#define ERHAI_MENUBAR_VERSION_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

static inline bool erhai_version_parse_num(const char **sp, uint32_t max_val, uint32_t *out) {
    const char *s = *sp;
    if (*s < '0' || *s > '9') return false;
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + (uint64_t)(*s++ - '0');
        if (v > max_val) return false;
    }
    *sp = s;
    *out = (uint32_t)v;
    return true;
}

static inline bool erhai_version_parse(const char *s, uint32_t out[4]) {
    if (!s || !out) return false;
    if (*s == 'v' || *s == 'V') ++s;
    for (int i = 0; i < 3; ++i) {
        if (!erhai_version_parse_num(&s, UINT32_MAX, &out[i])) return false;
        if (i < 2 && *s++ != '.') return false;
    }
    // A final release follows previews (-dpN < -rc <= -rcN == -rc.N < final) of the same core version.
    if (!*s) { out[3] = UINT32_MAX; return true; }
    if (*s++ != '-') return false;
    if (s[0] == 'd' && s[1] == 'p') {
        s += 2;
        uint32_t n = 0;
        if (!erhai_version_parse_num(&s, 0xFFFFu, &n) || *s != '\0') return false;
        out[3] = (1u << 16) | n;
        return true;
    }
    if (s[0] == 'r' && s[1] == 'c') {
        s += 2;
        if (*s == '\0') { out[3] = (2u << 16); return true; }
        if (*s == '.') ++s;
        uint32_t n = 0;
        if (!erhai_version_parse_num(&s, 0xFFFFu, &n) || *s != '\0') return false;
        out[3] = (2u << 16) | n;
        return true;
    }
    return false;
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

/* The release in the running kernel's boot line: "piano-version=1.2.1-0a1b2c3d" is 1.2.1, the part after the last "-" being the
 * payload's mark (tooling/installer/assembly.py). The last such argument counts, as in piano-update. False without one, and for
 * a development build's "<commit>-<digest>", which names no release. */
static inline bool erhai_version_from_boot_args(const char *args, char *out, size_t size) {
    static const char key[] = "piano-version=";
    const char *found = NULL;
    for (const char *s = args; s && (s = strstr(s, key)); s += sizeof(key) - 1) {
        if (s == args || s[-1] == ' ') found = s + sizeof(key) - 1;
    }
    if (!found || !out) return false;
    size_t length = strcspn(found, " ");
    if (length == 0 || length >= size) return false;
    memcpy(out, found, length);
    out[length] = '\0';
    uint32_t v[4];
    if (erhai_version_parse(out, v)) return true;
    char *mark = strrchr(out, '-');
    if (!mark) return false;
    *mark = '\0';
    return erhai_version_parse(out, v);
}

/* The running kernel's release against the installed components': > 0 the components still wait for their update, < 0 an older
 * kernel runs (the restart is due, or a rollback), 0 the same or not known. */
static inline int erhai_version_skew(const char *kernel, const char *components) {
    bool ok = false;
    int order = erhai_version_compare_strings(kernel, components, &ok);
    return ok ? order : 0;
}

#endif /* ERHAI_MENUBAR_VERSION_H */
