// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
#import "PianoTouchLockClient.h"
#include "../../piano-unlock/PianoUnlockClient.h"

using piano_unlock::secureZeroString;

static NSString *const kNativeKey = @"preferNativeAquaLockScreen";
static NSString *const kNativeDomain = @"com.unixnu.piano";

// The string's final size is reserved first, so growing it leaves no copy behind.
static void addMember(std::string &request, const char *key, const char *value) {
    if (!value) return;
    std::string plain(value), quoted = piano_unlock::json_detail::escape(plain);
    request.append(",\"").append(key).append("\":\"").append(quoted).push_back('"');
    secureZeroString(plain);
    secureZeroString(quoted);
}

PianoTouchLockAnswer PianoTouchLockAsk(const char *command, const char *password, const char *secret, const char *options,
                                       int timeoutSeconds, NSString **reply) {
    *reply = nil;
    const char *user = NSUserName().UTF8String;
    std::string request, line;
    request.reserve(256u + 6u * (strlen(command) + strlen(user) + (password ? strlen(password) : 0u) + (secret ? strlen(secret) : 0u)) +
                    (options ? strlen(options) : 0u));
    request.append("{\"cmd\":\"").append(command).push_back('"');
    addMember(request, "username", user);
    addMember(request, "password", password);
    addMember(request, "secret", secret);
    if (options) request.append(",").append(options);
    request.push_back('}');
    const bool answered = piano_unlock_client::rpc(request, line, timeoutSeconds);
    secureZeroString(request);
    if (answered) {
        *reply = [[NSString alloc] initWithBytes:line.data() length:line.size() encoding:NSUTF8StringEncoding];
        return PianoTouchLockAnswered;
    }
    const int fd = piano_unlock_client::connectDaemon(2);
    if (fd < 0) return PianoTouchLockNoService;
    close(fd);
    return PianoTouchLockNoReply;
}

void PianoTouchLockWipe(void *bytes, size_t count) { piano_unlock::secureZero(bytes, count); }

BOOL PianoTouchLockPrefersNative(void) {
    CFPreferencesAppSynchronize((__bridge CFStringRef)kNativeDomain);
    return CFPreferencesGetAppBooleanValue((__bridge CFStringRef)kNativeKey, (__bridge CFStringRef)kNativeDomain, NULL);
}

BOOL PianoTouchLockSetPrefersNative(BOOL native) {
    CFPreferencesSetAppValue((__bridge CFStringRef)kNativeKey, native ? kCFBooleanTrue : kCFBooleanFalse, (__bridge CFStringRef)kNativeDomain);
    return CFPreferencesAppSynchronize((__bridge CFStringRef)kNativeDomain);
}
