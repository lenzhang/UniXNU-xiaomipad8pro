// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// piano-store-apps: every app in /Applications has a LaunchServices record at that path.
//
//   piano-store-apps [DIR]            at login: register what has no record there (DIR: another folder than /Applications)
//   piano-store-apps --check [DIR]    read only
//
// The App Store offers Open, not Get, for the apps LaunchServices records on the volume of "/". A record made before the
// kernel paired the root and Data volumes (k27 0079, 0081, 0083) names /System/Volumes/Data/Applications instead, and nothing in the
// kit replaced it: on 2026-11-29 it was done by hand (docs/results-2026-11-29.md). This does it with LSRegisterURL.
//
// macOS goes first: a record missing at the first look gets time to appear, and lsd gets time to answer. A bundle without its
// Info.plist, identifier or program is an install that was cut: it is counted and left to the App Store. No file is changed.
// Output is counts only, no app names.
#include <CoreServices/CoreServices.h>
#include <dirent.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/stat.h>
#include <sysexits.h>
#include <syslog.h>
#include <unistd.h>

#define DATA_VOLUME "/System/Volumes/Data"

struct Tally {
    unsigned apps, store, recorded, data_path, absent, incomplete, unanswered;
};

enum Record { RECORDED, DATA_PATH, ABSENT, UNANSWERED };

static bool file_at(const char *app, const char *relative, struct stat *item)
{
    char path[PATH_MAX];
    int length = snprintf(path, sizeof(path), "%s/%s", app, relative);
    return length > 0 && (size_t)length < sizeof(path) && lstat(path, item) == 0;
}

// The identifier (retained) of a bundle whose program is in place, else NULL.
static CFStringRef complete_app(CFURLRef url, const char *app)
{
    CFDictionaryRef info = CFBundleCopyInfoDictionaryForURL(url);
    if (!info)
        return NULL;
    CFStringRef identifier = CFDictionaryGetValue(info, kCFBundleIdentifierKey);
    CFStringRef program = CFDictionaryGetValue(info, kCFBundleExecutableKey);
    char name[NAME_MAX * 4 + 1], relative[sizeof(name) + 16];
    struct stat item;
    bool complete = identifier && CFGetTypeID(identifier) == CFStringGetTypeID() && CFStringGetLength(identifier) > 0 &&
        program && CFGetTypeID(program) == CFStringGetTypeID() &&
        CFStringGetCString(program, name, sizeof(name), kCFStringEncodingUTF8) && name[0] &&
        snprintf(relative, sizeof(relative), "Contents/MacOS/%s", name) > 0 && file_at(app, relative, &item) &&
        !S_ISDIR(item.st_mode);
    if (complete)
        CFRetain(identifier);
    CFRelease(info);
    return complete ? identifier : NULL;
}

static enum Record record_of(CFStringRef identifier, CFStringRef path)
{
    CFErrorRef error = NULL;
    CFArrayRef urls = LSCopyApplicationURLsForBundleIdentifier(identifier, &error);
    if (!urls) {
        bool none = error && CFErrorGetCode(error) == kLSApplicationNotFoundErr;
        if (error)
            CFRelease(error);
        return none ? ABSENT : UNANSWERED;
    }
    CFStringRef data = CFStringCreateWithFormat(NULL, NULL, CFSTR(DATA_VOLUME "%@"), path);
    enum Record found = ABSENT;
    for (CFIndex i = 0; i < CFArrayGetCount(urls) && found != RECORDED; i++) {
        CFStringRef recorded = CFURLCopyFileSystemPath(CFArrayGetValueAtIndex(urls, i), kCFURLPOSIXPathStyle);
        if (!recorded)
            continue;
        // Nonliteral: a composed and a decomposed name are the same file.
        if (CFStringCompare(recorded, path, kCFCompareNonliteral) == kCFCompareEqualTo)
            found = RECORDED;
        else if (CFStringCompare(recorded, data, kCFCompareNonliteral) == kCFCompareEqualTo)
            found = DATA_PATH;
        CFRelease(recorded);
    }
    CFRelease(data);
    CFRelease(urls);
    return found;
}

static void look_at(const char *app, bool add, struct Tally *tally)
{
    struct stat item;
    // A link (Safari) is recorded where it points. An iPad app's wrapper has no Info.plist of its own and is macOS's to record.
    if (lstat(app, &item) != 0 || !S_ISDIR(item.st_mode) || file_at(app, "WrappedBundle", &item))
        return;
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)app, (CFIndex)strlen(app), true);
    if (!url)
        return;
    tally->apps++;
    if (file_at(app, "Contents/_MASReceipt/receipt", &item) && S_ISREG(item.st_mode) && item.st_size > 0)
        tally->store++;
    CFStringRef identifier = complete_app(url, app);
    CFStringRef path = CFURLCopyFileSystemPath(url, kCFURLPOSIXPathStyle);
    if (!identifier || !path) {
        tally->incomplete++;
    } else {
        enum Record record = record_of(identifier, path);
        // true: also when a record of the same date exists under the other path.
        if (add && (record == DATA_PATH || record == ABSENT) && LSRegisterURL(url, true) == noErr)
            record = record_of(identifier, path);
        unsigned *const count[] = {&tally->recorded, &tally->data_path, &tally->absent, &tally->unanswered};
        ++*count[record];
    }
    if (path)
        CFRelease(path);
    if (identifier)
        CFRelease(identifier);
    CFRelease(url);
}

static bool look(const char *folder, bool add, struct Tally *tally)
{
    *tally = (struct Tally){0};
    DIR *directory = opendir(folder);
    if (!directory)
        return false;
    for (struct dirent *entry; (entry = readdir(directory));) {
        char app[PATH_MAX];
        size_t length = strlen(entry->d_name);
        if (length <= 4 || strcmp(entry->d_name + length - 4, ".app") != 0)
            continue;
        if ((size_t)snprintf(app, sizeof(app), "%s/%s", folder, entry->d_name) < sizeof(app))
            look_at(app, add, tally);
    }
    closedir(directory);
    return true;
}

// CarbonCore folds the Data volume into "/" only when "/" has this capability (k27 0081).
static bool paired_volumes(void)
{
    struct attrlist wanted = {.bitmapcount = ATTR_BIT_MAP_COUNT, .volattr = ATTR_VOL_INFO | ATTR_VOL_CAPABILITIES};
    struct { u_int32_t length; vol_capabilities_attr_t can; } __attribute__((aligned(4), packed)) reply;
    return getattrlist("/", &wanted, &reply, sizeof(reply), 0) == 0 &&
        (reply.can.capabilities[VOL_CAPABILITIES_FORMAT] & reply.can.valid[VOL_CAPABILITIES_FORMAT] & VOL_CAP_FMT_VOL_GROUPS);
}

int main(int argc, char **argv)
{
    bool check = argc > 1 && strcmp(argv[1], "--check") == 0;
    const char *folder = argc > 1 + check ? argv[1 + check] : "/Applications";
    if (argc > 2 + check || folder[0] != '/') {
        fprintf(stderr, "usage: piano-store-apps [--check] [DIR]\n");
        return EX_USAGE;
    }
    // The first look adds nothing: macOS records an app itself, and at a first login lsd is still reading the disk.
    static const unsigned waits[] = {15, 30, 60, 120, 240};
    const size_t looks = check ? 1 : sizeof(waits) / sizeof(waits[0]) + 1;
    struct Tally now;
    for (size_t i = 0; i < looks; i++) {
        if (i)
            sleep(waits[i - 1]);
        if (!look(folder, i > 0, &now)) {
            fprintf(stderr, "piano-store-apps: cannot read the folder\n");
            return EX_NOINPUT;
        }
        if (!now.data_path && !now.absent && !now.unanswered)
            break;
    }
    char line[256];
    snprintf(line, sizeof(line), "apps=%u store=%u recorded=%u data_path=%u absent=%u incomplete=%u unanswered=%u paired_volumes=%d",
             now.apps, now.store, now.recorded, now.data_path, now.absent, now.incomplete, now.unanswered, paired_volumes());
    printf("piano-store-apps: %s\n", line);
    int status = now.unanswered ? EX_TEMPFAIL : now.data_path || now.absent ? 1 : 0;
    if (!check)
        syslog(status ? LOG_WARNING : LOG_NOTICE, "%s", line);
    return status;
}
