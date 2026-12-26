// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests only: the LaunchServices calls of piano-store-apps.c on a text database in $FAKE_LS, and a sleep that takes no time.
//   db        IDENTIFIER<TAB>PATH, one record a line
//   down      the number of lookups lsd still leaves unanswered
//   refuse    present: a registration fails
//   on-sleep  a shell script that runs at each sleep with its seconds (what happens on the tablet in that time)
//   calls     written: register PATH, sleep SECONDS
#include <CoreFoundation/CoreFoundation.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { kLSApplicationNotFoundErr = -10814, kLSServerCommunicationErr = -10822 };

static FILE *fake_file(const char *name, const char *mode)
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", getenv("FAKE_LS"), name);
    return fopen(path, mode);
}

static void fake_call(const char *what, const char *value)
{
    FILE *calls = fake_file("calls", "a");
    fprintf(calls, "%s %s\n", what, value);
    fclose(calls);
}

static CFArrayRef LSCopyApplicationURLsForBundleIdentifier(CFStringRef identifier, CFErrorRef *error)
{
    int down = 0;
    FILE *file = fake_file("down", "r");
    if (file) {
        if (fscanf(file, "%d", &down) != 1)
            down = 0;
        fclose(file);
    }
    if (down > 0) {
        file = fake_file("down", "w");
        fprintf(file, "%d", down - 1);
        fclose(file);
        *error = CFErrorCreate(NULL, kCFErrorDomainOSStatus, kLSServerCommunicationErr, NULL);
        return NULL;
    }
    CFMutableArrayRef urls = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    char line[2 * PATH_MAX], wanted[1024];
    CFStringGetCString(identifier, wanted, sizeof(wanted), kCFStringEncodingUTF8);
    file = fake_file("db", "r");
    while (file && fgets(line, sizeof(line), file)) {
        line[strcspn(line, "\n")] = 0;
        char *path = strchr(line, '\t');
        *path++ = 0;
        if (strcmp(line, wanted) != 0)
            continue;
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, (CFIndex)strlen(path), true);
        CFArrayAppendValue(urls, url);
        CFRelease(url);
    }
    if (file)
        fclose(file);
    if (CFArrayGetCount(urls))
        return urls;
    CFRelease(urls);
    *error = CFErrorCreate(NULL, kCFErrorDomainOSStatus, kLSApplicationNotFoundErr, NULL);
    return NULL;
}

static OSStatus LSRegisterURL(CFURLRef url, Boolean update)
{
    char path[PATH_MAX], identifier[1024];
    CFURLGetFileSystemRepresentation(url, true, (UInt8 *)path, sizeof(path));
    fake_call(update ? "register" : "register-if-newer", path);
    FILE *file = fake_file("refuse", "r");
    if (file) {
        fclose(file);
        return kLSServerCommunicationErr;
    }
    CFDictionaryRef info = CFBundleCopyInfoDictionaryForURL(url);
    CFStringGetCString(CFDictionaryGetValue(info, kCFBundleIdentifierKey), identifier, sizeof(identifier), kCFStringEncodingUTF8);
    CFRelease(info);
    file = fake_file("db", "a");
    fprintf(file, "%s\t%s\n", identifier, path);
    fclose(file);
    return noErr;
}

static unsigned fake_sleep(unsigned seconds)
{
    char command[PATH_MAX + 32], value[16];
    snprintf(value, sizeof(value), "%u", seconds);
    fake_call("sleep", value);
    snprintf(command, sizeof(command), "[ ! -f '%s/on-sleep' ] || sh '%s/on-sleep' %u", getenv("FAKE_LS"), getenv("FAKE_LS"), seconds);
    return (unsigned)system(command);
}
#define sleep fake_sleep
