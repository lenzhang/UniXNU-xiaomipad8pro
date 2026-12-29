// SPDX-License-Identifier: BSD-2-Clause-Patent
// Small readers for a property list whose content is not trusted: every value is checked for its type. Shared by the two
// readers of a compiler input graph (anegraph.c: its units; aneport.c: its ports).
#ifndef PIANO_ANEPLIST_H
#define PIANO_ANEPLIST_H
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { kPlistMaxBytes = 64 << 20 };

// A new C string, or NULL when s is not a string.
static inline char *cfstr(CFTypeRef s)
{
    if (!s || CFGetTypeID(s) != CFStringGetTypeID()) return NULL;
    CFIndex max = CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
    char *b = malloc((size_t)max);
    if (b && !CFStringGetCString(s, b, max, kCFStringEncodingUTF8)) { free(b); b = NULL; }
    return b;
}

static inline CFTypeRef dget(CFDictionaryRef d, const char *key)
{
    CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
    CFTypeRef v = d && k ? CFDictionaryGetValue(d, k) : NULL;
    if (k) CFRelease(k);
    return v;
}

static inline CFTypeRef dget_type(CFDictionaryRef d, const char *key, CFTypeID type)
{
    CFTypeRef v = dget(d, key);
    return v && CFGetTypeID(v) == type ? v : NULL;
}

static inline int dint(CFDictionaryRef d, const char *key, long long *out)
{
    CFTypeRef v = dget(d, key);
    if (!v || CFGetTypeID(v) != CFNumberGetTypeID()) return 0;
    return CFNumberGetValue(v, kCFNumberSInt64Type, out);
}

static inline int dstr_is(CFDictionaryRef d, const char *key, const char *want)
{
    char *s = cfstr(dget(d, key));
    const int eq = s && !strcmp(s, want);
    free(s);
    return eq;
}

// The property list in a file, or NULL. The caller releases it.
static inline CFPropertyListRef plist_read(const char *path)
{
    struct stat st;
    CFPropertyListRef list = NULL;
    const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    unsigned char *bytes = fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= kPlistMaxBytes ? malloc((size_t)st.st_size) : NULL;
    if (bytes && read(fd, bytes, (size_t)st.st_size) == (ssize_t)st.st_size) {
        CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, bytes, (CFIndex)st.st_size, kCFAllocatorNull);
        if (data) { list = CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL); CFRelease(data); }
    }
    free(bytes);
    if (fd >= 0) close(fd);
    return list;
}

#endif
