// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// Shared macOS 27.3.1 system utilities for piano-unlockd and piano-unlock-ctl:
//   - OpenDirectory ODRecordVerifyPassword (live macOS account password verification)
//   - IOPlatformUUID hardware binding AAD
//   - CSPRNG salt/IV generation (SecRandomCopyBytes)
//   - Atomic 0600 root:wheel Vault & Lockout persistence under /private/var/db/piano-unlock
//   - AuthorizationDB pristine backup, enable, and disable with validation
//   - Built-in 3200x2136 NativeGopDisplay UUID resolution & WindowServer DisplaySets sync
//   - Login-window piano-osk (PianoTouchKeyboard) coordination on system-password fallback
//   - MobileKeyBag & com.apple.screensaver Lock Screen password grace-period queries
// Adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release OPDUnlockSystem.h (see NOTICE).

#pragma once

#import <Foundation/Foundation.h>
#import <OpenDirectory/OpenDirectory.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/hid/IOHIDKeys.h>
#import <Security/Security.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <notify.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "PianoUnlockClient.h"
#include "PianoUnlockCore.h"

namespace piano_unlock_sys {

static constexpr const char *kBaseDir             = "/private/var/db/piano-unlock";
static constexpr const char *kBackupDir           = "/private/var/db/piano-unlock/backup";
static constexpr const char *kVaultPath           = "/private/var/db/piano-unlock/vault.json";
static constexpr const char *kLockoutPath         = "/private/var/db/piano-unlock/lockout.json";
static constexpr const char *kDisplayStatePath    = "/private/var/db/piano-unlock/display_state.json";
static constexpr const char *kSockPath            = "/var/run/piano-unlock.sock";
static constexpr const char *kCompatSockPath      = "/var/run/com.unixnu.piano-unlock.sock";
static constexpr const char *kBootAutoLoginMarker = "/private/var/run/com.unixnu.piano-unlock.boot_autologin_done";
static constexpr const char *kKcPasswordPath      = "/private/etc/kcpassword";
static constexpr const char *kPluginBundle        = "/Library/Security/SecurityAgentPlugins/PianoUnlock.bundle";
static constexpr const char *kPluginProgram       = "/Library/Security/SecurityAgentPlugins/PianoUnlock.bundle/Contents/MacOS/PianoUnlock";
static constexpr const char *kPluginProgramDir    = "/Library/Security/SecurityAgentPlugins/PianoUnlock.bundle/Contents/MacOS";
static constexpr const char *kCtlProgram          = "/usr/local/bin/piano-unlock-ctl";
static constexpr const char *kUiGuardPath         = "/private/var/db/piano-unlock/ui_guard.json";
static constexpr const char *kPluginMechanism     = "PianoUnlock:pin";
static constexpr const char *kStockMechanism      = "loginwindow:login";
static constexpr const char *kNotifyStateName     = "com.unixnu.piano.unlock.state";
static constexpr const char *kChangedNotifyName   = "com.unixnu.piano-unlock.changed"; // PianoMonitor reads the status again
static constexpr const char *kPreferNativeKey     = "com.unixnu.piano.unlock.preferNativeAquaLockScreen";

// Login-window piano-osk Darwin notification names (matches tooling/native/piano-osk/OskPolicy.h)
static constexpr const char *kLoginOskModeNotify  = "user.uid.0.com.unixnu.piano.osk.mode";
static constexpr const char *kLoginOskSeenNotify  = "user.uid.0.com.unixnu.piano.osk.seen";
static constexpr uint64_t    kOskModeManual       = 0ULL;
static constexpr uint64_t    kOskModeAlways       = 2ULL;
static constexpr uint64_t    kOskModeBits         = 3ULL;

inline std::string defaultConsoleUsername() { return piano_unlock_client::defaultLoginUser(); }

inline std::string getHardwareUuid() {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching("IOPlatformExpertDevice"));
    if (!svc) return "";
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("IOPlatformUUID"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    if (!prop) return "";
    std::string out;
    if (CFGetTypeID(prop) == CFStringGetTypeID()) {
        const char *cstr = [(__bridge NSString *)prop UTF8String];
        if (cstr) out = cstr;
    }
    CFRelease(prop);
    return out;
}

inline bool randomBytes(uint8_t *buf, size_t len) {
    return SecRandomCopyBytes(kSecRandomDefault, len, buf) == errSecSuccess;
}

// Unavailable: OpenDirectory did not judge the password (no local record, a node that does not answer, a policy of its own).
// It is not a wrong password, and only builtin:authenticate can tell.
enum class PasswordCheck { Match, Mismatch, Unavailable };

inline PasswordCheck checkMacOSPassword(const std::string &username, const std::string &password) {
    if (username.empty()) return PasswordCheck::Unavailable;
    if (password.empty()) return PasswordCheck::Mismatch;
    @autoreleasepool {
        NSError *err = nil;
        ODNode *node = [ODNode nodeWithSession:[ODSession defaultSession] type:kODNodeTypeLocalNodes error:&err];
        NSString *u = [NSString stringWithUTF8String:username.c_str()];
        NSString *p = [NSString stringWithUTF8String:password.c_str()];
        if (!node || !u || !p) return PasswordCheck::Unavailable;
        ODRecord *rec = [node recordWithRecordType:kODRecordTypeUsers name:u attributes:nil error:&err];
        if (!rec) return PasswordCheck::Unavailable;
        err = nil;
        if ([rec verifyPassword:p error:&err]) return PasswordCheck::Match;
        return err.code == kODErrorCredentialsInvalid ? PasswordCheck::Mismatch : PasswordCheck::Unavailable;
    }
}

inline bool verifyMacOSPassword(const std::string &username, const std::string &password) {
    return checkMacOSPassword(username, password) == PasswordCheck::Match;
}

inline bool ensureBaseDir() {
    struct stat st = {};
    if (lstat(kBaseDir, &st) == 0) {
        if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return false;
    } else {
        if (mkdir(kBaseDir, 0700) != 0 && errno != EEXIST) return false;
    }
    (void)chmod(kBaseDir, 0700);
    (void)chown(kBaseDir, 0, 0);
    return true;
}

inline bool readTextFile(const char *path, std::string &out) {
    out.clear();
    struct stat st = {};
    if (lstat(path, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) return false;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return false;
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
        if (out.size() > 1024 * 1024) {
            piano_unlock::secureZero(buf, sizeof(buf));
            close(fd);
            piano_unlock::secureZeroString(out);
            return false;
        }
    }
    piano_unlock::secureZero(buf, sizeof(buf));
    close(fd);
    return n == 0;
}

inline bool writeTextFileAtomic(const char *path, const std::string &content, mode_t mode) {
    if (!ensureBaseDir()) return false;
    std::string tmpPath = std::string(path) + ".tmp.XXXXXX";
    int fd = mkstemp(tmpPath.data());
    if (fd < 0) return false;
    if (fchown(fd, 0, 0) != 0 || fchmod(fd, mode) != 0) {
        close(fd);
        unlink(tmpPath.c_str());
        return false;
    }
    size_t off = 0;
    while (off < content.size()) {
        ssize_t w = write(fd, content.data() + off, content.size() - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            close(fd);
            unlink(tmpPath.c_str());
            return false;
        }
        off += static_cast<size_t>(w);
    }
    const bool synced = (fsync(fd) == 0);
    if (close(fd) != 0 || !synced || rename(tmpPath.c_str(), path) != 0) {
        unlink(tmpPath.c_str());
        return false;
    }
    return true;
}

inline bool loadVault(piano_unlock::VaultEnvelope &out) {
    std::string json;
    if (!readTextFile(kVaultPath, json)) return false;
    bool ok = piano_unlock::parseVaultJson(json, out);
    piano_unlock::secureZeroString(json);
    return ok;
}

inline bool saveVault(const piano_unlock::VaultEnvelope &v) {
    return writeTextFileAtomic(kVaultPath, piano_unlock::serializeVaultJson(v), 0600);
}

inline piano_unlock::LockoutState loadLockout() {
    piano_unlock::LockoutState st;
    std::string json;
    if (readTextFile(kLockoutPath, json)) {
        piano_unlock::LockoutState parsed;
        if (piano_unlock::parseLockoutJson(json, parsed)) return parsed;
    }
    // A record that is there and cannot be read is not a clean one: the system password clears it.
    if (access(kLockoutPath, F_OK) == 0) st.forceNativePassword = true;
    return st;
}

inline bool saveLockout(const piano_unlock::LockoutState &st) {
    return writeTextFileAtomic(kLockoutPath, piano_unlock::serializeLockoutJson(st), 0600);
}

// Starts of the unlock UI since it last reported itself alive.
inline uint32_t loadUiGuard() {
    std::string json;
    uint64_t n = 0;
    if (!readTextFile(kUiGuardPath, json) || !piano_unlock::json_detail::findJsonU64(json, "unfinished", n)) return 0u;
    return static_cast<uint32_t>(std::min<uint64_t>(n, 1000u));
}

inline bool saveUiGuard(uint32_t unfinished) {
    return writeTextFileAtomic(kUiGuardPath, "{\n  \"unfinished\": " + std::to_string(unfinished) + "\n}\n", 0600);
}

inline bool loadDisplayState(piano_unlock::DisplayAlignState &out) {
    out = piano_unlock::DisplayAlignState{};
    std::string json;
    if (!readTextFile(kDisplayStatePath, json)) return false;
    return piano_unlock::parseDisplayStateJson(json, out);
}

inline bool saveDisplayState(const piano_unlock::DisplayAlignState &st) {
    return writeTextFileAtomic(kDisplayStatePath, piano_unlock::serializeDisplayStateJson(st), 0600);
}

// Resolve Xiaomi Pad 8 Pro built-in display IOMFBUUID from IORegistry (NativeGopDisplay / NativeLegacyDisplay
// without external=true), protecting external USB-C DP monitors in com.apple.windowserver.displays.plist.
inline std::string resolveBuiltinDisplayUuidFromIORegistry() {
    static const char *const kClasses[] = { "NativeGopDisplay", "NativeLegacyDisplay" };
    for (const char *cls : kClasses) {
        CFMutableDictionaryRef match = IOServiceMatching(cls);
        if (!match) continue;
        io_iterator_t iter = 0;
        if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) != KERN_SUCCESS) continue;
        std::string out;
        io_service_t svc = 0;
        while ((svc = IOIteratorNext(iter)) != 0) {
            CFTypeRef extRef = IORegistryEntryCreateCFProperty(svc, CFSTR("external"), kCFAllocatorDefault, 0);
            bool isExt = (extRef && CFGetTypeID(extRef) == CFBooleanGetTypeID() &&
                          CFBooleanGetValue(static_cast<CFBooleanRef>(extRef)));
            if (extRef) CFRelease(extRef);
            if (!isExt) {
                CFTypeRef uRef = IORegistryEntryCreateCFProperty(svc, CFSTR("IOMFBUUID"), kCFAllocatorDefault, 0);
                if (uRef && CFGetTypeID(uRef) == CFStringGetTypeID()) {
                    char buf[96] = {};
                    if (CFStringGetCString(static_cast<CFStringRef>(uRef), buf, sizeof(buf), kCFStringEncodingUTF8) &&
                        buf[0] != '\0') {
                        out = buf;
                    }
                }
                if (uRef) CFRelease(uRef);
                IOObjectRelease(svc);
                if (!out.empty()) break;
            } else {
                IOObjectRelease(svc);
            }
        }
        IOObjectRelease(iter);
        if (!out.empty()) return out;
    }
    return {};
}

inline bool syncSystemWindowServerDisplayRotation(uint32_t rotDeg,
                                                  uint32_t scaleMilli = 0u,
                                                  bool *outChanged = nullptr,
                                                  const std::string &builtinUuidHint = {}) {
    if (outChanged) *outChanged = false;
    const int targetRot = static_cast<int>(piano_unlock::normalizeDisplayRotationDeg(static_cast<int>(rotDeg)));
    const uint32_t targetScale = piano_unlock::clampDisplayScaleMilli(scaleMilli);
    const std::string builtinUuid = !builtinUuidHint.empty()
                                        ? builtinUuidHint
                                        : resolveBuiltinDisplayUuidFromIORegistry();
    @autoreleasepool {
        CFStringRef domain = CFSTR("com.apple.windowserver.displays");
        CFPreferencesSynchronize(domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost);

        auto copyMutableDict = [&](CFStringRef key) -> NSMutableDictionary * {
            CFPropertyListRef raw = CFPreferencesCopyValue(key, domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost);
            if (!raw) return nil;
            NSMutableDictionary *mut = nil;
            if (CFGetTypeID(raw) == CFDictionaryGetTypeID()) {
                mut = CFBridgingRelease(CFPropertyListCreateDeepCopy(
                    kCFAllocatorDefault, raw, kCFPropertyListMutableContainersAndLeaves));
            }
            CFRelease(raw);
            return [mut isKindOfClass:[NSMutableDictionary class]] ? mut : nil;
        };

        NSMutableDictionary *anyUserSets = copyMutableDict(CFSTR("DisplayAnyUserSets"));
        NSMutableDictionary *displaySets = copyMutableDict(CFSTR("DisplaySets"));
        if (!displaySets && anyUserSets) {
            displaySets = CFBridgingRelease(CFPropertyListCreateDeepCopy(
                kCFAllocatorDefault, (__bridge CFPropertyListRef)anyUserSets,
                kCFPropertyListMutableContainersAndLeaves));
        }
        if (!displaySets && !anyUserSets) return false;

        NSMutableDictionary<NSString *, NSDictionary *> *bestInfoByUuid = [NSMutableDictionary dictionary];
        if (anyUserSets) {
            NSArray *configs = anyUserSets[@"Configs"];
            if ([configs isKindOfClass:[NSArray class]]) {
                struct UuidPool {
                    std::vector<piano_unlock::DisplayConfigCandidate> metas;
                    std::vector<NSDictionary *> dicts;
                };
                std::map<std::string, UuidPool> pools;
                uint32_t cfgIdx = 0u;
                for (id cfgObj in configs) {
                    const uint32_t thisIdx = cfgIdx++;
                    if (![cfgObj isKindOfClass:[NSDictionary class]]) continue;
                    NSArray *dcs = cfgObj[@"DisplayConfig"];
                    if (![dcs isKindOfClass:[NSArray class]]) continue;
                    const uint32_t dispCount = static_cast<uint32_t>(dcs.count);
                    for (id dcObj in dcs) {
                        if (![dcObj isKindOfClass:[NSDictionary class]]) continue;
                        NSString *uuid = dcObj[@"UUID"];
                        NSDictionary *ci = dcObj[@"CurrentInfo"];
                        if (![uuid isKindOfClass:[NSString class]] || ![ci isKindOfClass:[NSDictionary class]]) continue;
                        const std::string uuidStr([uuid UTF8String] ?: "");
                        if (!piano_unlock::shouldPatchWindowServerDisplayEntry(uuidStr, builtinUuid, dispCount)) continue;
                        NSNumber *w = ci[@"Wide"];
                        NSNumber *h = ci[@"High"];
                        NSNumber *sc = ci[@"Scale"];
                        if (![w isKindOfClass:[NSNumber class]] || ![h isKindOfClass:[NSNumber class]]) continue;
                        if (w.intValue <= 100 || h.intValue <= 100) continue;
                        piano_unlock::DisplayConfigCandidate cand;
                        cand.wide         = static_cast<uint32_t>(w.intValue);
                        cand.high         = static_cast<uint32_t>(h.intValue);
                        cand.scale        = ([sc isKindOfClass:[NSNumber class]] && sc.intValue > 0)
                                                ? static_cast<uint32_t>(sc.intValue)
                                                : 1u;
                        cand.displayCount = dispCount;
                        cand.configIndex  = thisIdx;
                        auto &pool = pools[uuidStr];
                        pool.metas.push_back(cand);
                        pool.dicts.push_back(ci);
                    }
                }
                for (const auto &kv : pools) {
                    const int pick = piano_unlock::selectPreferredDisplayCandidateIndex(
                        kv.second.metas, targetScale, piano_unlock::kPianoNativeShortPx);
                    if (pick >= 0 && static_cast<size_t>(pick) < kv.second.dicts.size()) {
                        NSString *nsUuid = [NSString stringWithUTF8String:kv.first.c_str()];
                        if (nsUuid) bestInfoByUuid[nsUuid] = kv.second.dicts[static_cast<size_t>(pick)];
                    }
                }
            }
        }

        auto patchSet = [&](NSMutableDictionary *root, BOOL syncCurrentInfo) -> BOOL {
            if (!root) return NO;
            BOOL mutated = NO;
            NSMutableArray *configs = root[@"Configs"];
            if (![configs isKindOfClass:[NSMutableArray class]]) return NO;
            for (id cfgObj in configs) {
                if (![cfgObj isKindOfClass:[NSMutableDictionary class]]) continue;
                NSMutableArray *dcs = cfgObj[@"DisplayConfig"];
                if (![dcs isKindOfClass:[NSMutableArray class]]) continue;
                const uint32_t dispCount = static_cast<uint32_t>(dcs.count);
                for (id dcObj in dcs) {
                    if (![dcObj isKindOfClass:[NSMutableDictionary class]]) continue;
                    NSMutableDictionary *dc = (NSMutableDictionary *)dcObj;
                    NSString *uuid = dc[@"UUID"];
                    const std::string uuidStr([uuid isKindOfClass:[NSString class]] ? ([uuid UTF8String] ?: "") : "");
                    if (!piano_unlock::shouldPatchWindowServerDisplayEntry(uuidStr, builtinUuid, dispCount)) continue;
                    NSNumber *curRot = dc[@"Rotation"];
                    if (![curRot isKindOfClass:[NSNumber class]] || curRot.intValue != targetRot) {
                        dc[@"Rotation"] = @(targetRot);
                        mutated = YES;
                    }
                    if (syncCurrentInfo) {
                        NSDictionary *wantCi = ([uuid isKindOfClass:[NSString class]]) ? bestInfoByUuid[uuid] : nil;
                        if (wantCi) {
                            NSDictionary *curCi = dc[@"CurrentInfo"];
                            if (![curCi isEqual:wantCi]) {
                                dc[@"CurrentInfo"] = [wantCi mutableCopy];
                                mutated = YES;
                            }
                            NSDictionary *curUm = dc[@"UnmirrorInfo"];
                            if ([curUm isKindOfClass:[NSDictionary class]]) {
                                NSNumber *uw = curUm[@"Wide"];
                                if ([uw isKindOfClass:[NSNumber class]] && uw.intValue > 100 && ![curUm isEqual:wantCi]) {
                                    dc[@"UnmirrorInfo"] = [wantCi mutableCopy];
                                    mutated = YES;
                                }
                            }
                        }
                    }
                }
            }
            return mutated;
        };

        BOOL dsChanged = patchSet(displaySets, YES);
        BOOL auChanged = patchSet(anyUserSets, NO);
        if (!dsChanged && !auChanged) return true;
        if (displaySets && dsChanged) {
            CFPreferencesSetValue(CFSTR("DisplaySets"), (__bridge CFPropertyListRef)displaySets,
                                  domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost);
        }
        if (anyUserSets && auChanged) {
            CFPreferencesSetValue(CFSTR("DisplayAnyUserSets"), (__bridge CFPropertyListRef)anyUserSets,
                                  domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost);
        }
        bool syncOk = CFPreferencesSynchronize(domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost) ? true : false;
        if (outChanged) *outChanged = (dsChanged || auChanged);
        return syncOk;
    }
}

// Run a program to its end, or stop it after timeoutSec.
inline bool runTask(NSString *launchPath, NSArray<NSString *> *args, NSData *stdinData, std::string *outStdout, int timeoutSec = 10) {
    @autoreleasepool {
        NSTask *task = [[NSTask alloc] init];
        task.executableURL = [NSURL fileURLWithPath:launchPath];
        task.arguments = args;
        NSPipe *outPipe = [NSPipe pipe];
        task.standardOutput = outPipe;
        task.standardError = [NSFileHandle fileHandleWithNullDevice];
        NSPipe *inPipe = stdinData ? [NSPipe pipe] : nil;
        task.standardInput = inPipe ?: [NSFileHandle fileHandleWithNullDevice];
        NSError *err = nil;
        if (![task launchAndReturnError:&err]) return false;
        dispatch_source_t limit = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                                         dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
        dispatch_source_set_timer(limit, dispatch_time(DISPATCH_TIME_NOW, timeoutSec * static_cast<int64_t>(NSEC_PER_SEC)),
                                  DISPATCH_TIME_FOREVER, NSEC_PER_SEC / 10);
        dispatch_source_set_event_handler(limit, ^{ if (task.running) kill(task.processIdentifier, SIGKILL); });
        dispatch_resume(limit);
        bool fed = true;
        if (inPipe) {
            fed = [[inPipe fileHandleForWriting] writeData:stdinData error:&err];
            [[inPipe fileHandleForWriting] closeAndReturnError:nil];
        }
        NSData *out = [[outPipe fileHandleForReading] readDataToEndOfFileAndReturnError:&err];
        [task waitUntilExit];
        dispatch_source_cancel(limit);
        if (outStdout) {
            outStdout->clear();
            if (out.length > 0) outStdout->assign(static_cast<const char *>(out.bytes), out.length);
        }
        return fed && task.terminationReason == NSTaskTerminationReasonExit && task.terminationStatus == 0;
    }
}

// Asked of authd directly: PianoMonitor waits 60 ms for a status, too little for a program run each time.
inline bool isAuthDbEnabled() {
    @autoreleasepool {
        CFDictionaryRef raw = nullptr;
        if (AuthorizationRightGet("system.login.console", &raw) != errAuthorizationSuccess || !raw) return false;
        NSDictionary *rule = CFBridgingRelease(raw);
        NSArray *mechs = rule[@"mechanisms"];
        return [mechs isKindOfClass:[NSArray class]] && [mechs containsObject:@(kPluginMechanism)];
    }
}

// Load the plugin as SecurityAgentHelper will, in a process of its own: a bundle this kernel does not trust, half of one, or one
// that misses a symbol must never become the only way through the login window.
inline bool pluginUsable(int timeoutSec = 20) {
    if (access(kPluginProgram, R_OK | X_OK) != 0) return false;
    if (access(kCtlProgram, X_OK) != 0) return true;
    return runTask(@(kCtlProgram), @[@"probe-plugin"], nil, nil, timeoutSec);
}

inline void publishUnlockNotifyState(bool authdbEnabled) {
    int tok = NOTIFY_TOKEN_INVALID;
    if (notify_register_check(kNotifyStateName, &tok) == NOTIFY_STATUS_OK && tok != NOTIFY_TOKEN_INVALID) {
        (void)notify_set_state(tok, authdbEnabled ? 1ULL : 0ULL);
        (void)notify_post(kNotifyStateName);
        (void)notify_cancel(tok);
    }
    (void)notify_post(kChangedNotifyName);
}

inline bool getAutoLoginUser(std::string &outUser) {
    outUser.clear();
    @autoreleasepool {
        NSDictionary *d = [NSDictionary dictionaryWithContentsOfFile:@"/Library/Preferences/com.apple.loginwindow.plist"];
        NSString *u = d[@"autoLoginUser"];
        if (![u isKindOfClass:[NSString class]] || u.length == 0) return false;
        const char *cs = [u UTF8String];
        if (!cs || !*cs) return false;
        outUser = cs;
        return true;
    }
}

inline bool isAutoLoginEnabled() {
    std::string u;
    return getAutoLoginUser(u);
}

inline std::string readBootArgs() {
    char buf[2048] = {};
    size_t len = sizeof(buf) - 1;
    if (sysctlbyname("kern.bootargs", buf, &len, nullptr, 0) != 0) return "";
    buf[len] = '\0';
    return std::string(buf);
}

inline bool isDevAutoLoginBootArgEnabled() {
    return piano_unlock::bootArgsHasFlag(readBootArgs(), "autologin", "1");
}

inline bool hasBootAutoLoginMarker() {
    return access(kBootAutoLoginMarker, F_OK) == 0;
}

inline bool markBootAutoLoginDone() {
    int fd = open(kBootAutoLoginMarker, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    (void)fchmod(fd, 0600);
    (void)fchown(fd, 0, 0);
    const char msg[] = "1\n";
    (void)write(fd, msg, sizeof(msg) - 1);
    close(fd);
    return true;
}

inline bool readKcPasswordFile(std::string &outPass) {
    outPass.clear();
    int fd = open(kKcPasswordPath, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return false;
    uint8_t buf[512] = {};
    ssize_t n = read(fd, buf, sizeof(buf));
    close(fd);
    if (n <= 0) {
        piano_unlock::secureZero(buf, sizeof(buf));
        return false;
    }
    bool ok = piano_unlock::decodeKcPassword(buf, static_cast<size_t>(n), outPass);
    piano_unlock::secureZero(buf, sizeof(buf));
    return ok;
}

inline bool setAutoLogin(bool enable, const std::string &username = "") {
    @autoreleasepool {
        if (enable) {
            std::string target = username.empty() ? defaultConsoleUsername() : username;
            return runTask(@"/usr/bin/defaults",
                           @[@"write", @"/Library/Preferences/com.apple.loginwindow",
                             @"autoLoginUser", @"-string", @(target.c_str())],
                           nil, nil);
        } else {
            (void)runTask(@"/usr/bin/defaults",
                          @[@"delete", @"/Library/Preferences/com.apple.loginwindow", @"autoLoginUser"],
                          nil, nil);
            return !isAutoLoginEnabled();
        }
    }
}

inline bool ensureAuthDbBackupDir(std::string &errMsg) {
    if (!ensureBaseDir()) {
        errMsg = std::string("ensure parent dir ") + kBaseDir + " failed";
        return false;
    }
    if (mkdir(kBackupDir, 0700) != 0) {
        if (errno != EEXIST) {
            errMsg = std::string("mkdir ") + kBackupDir + " failed: " + std::strerror(errno);
            return false;
        }
        struct stat st = {};
        if (lstat(kBackupDir, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
            errMsg = std::string(kBackupDir) + " exists and is not a regular directory";
            return false;
        }
    }
    (void)chmod(kBackupDir, 0700);
    (void)chown(kBackupDir, 0, 0);
    return true;
}

inline bool ensureAuthDbBackup(const char *right, const char *backupPath, std::string &errMsg) {
    @autoreleasepool {
        if (!right || !*right || !backupPath || !*backupPath) {
            errMsg = "ensureAuthDbBackup: bad arguments";
            return false;
        }
        std::string dirErr;
        if (!ensureAuthDbBackupDir(dirErr)) {
            errMsg = dirErr;
            return false;
        }
        struct stat bakSt = {};
        const bool haveBackup = lstat(backupPath, &bakSt) == 0;
        if (haveBackup && !(S_ISREG(bakSt.st_mode) && bakSt.st_size > 0)) {
            errMsg = std::string("backup path ") + backupPath +
                     " exists but is not a non-empty regular file; refusing to reuse";
            return false;
        } else if (!haveBackup && errno != ENOENT) {
            errMsg = std::string("lstat ") + backupPath + " failed: " + std::strerror(errno);
            return false;
        }

        std::string xml;
        if (!runTask(@"/usr/bin/security",
                     @[@"authorizationdb", @"read", [NSString stringWithUTF8String:right]],
                     nil, &xml) || xml.empty()) {
            errMsg = std::string("failed to read current ") + right + " for pristine backup";
            return false;
        }

        if (std::strcmp(right, "system.login.console") != 0) {
            if (haveBackup) return true;
        } else {
            piano_unlock::AuthDbBackupPlan plan = piano_unlock::planConsoleBackup(
                haveBackup, xml, kStockMechanism, kPluginMechanism);
            if (plan.action == piano_unlock::AuthDbBackupAction::UseExistingBackup) return true;
            if (plan.action != piano_unlock::AuthDbBackupAction::CreateFromCurrent &&
                plan.action != piano_unlock::AuthDbBackupAction::RefreshFromCurrent) {
                errMsg = std::string("refusing to snapshot ") + right + " as pristine backup: " +
                         (plan.reason ? plan.reason : "unrecognized authorizationdb");
                return false;
            }
        }

        NSData *data = [NSData dataWithBytes:xml.data() length:xml.size()];
        NSError *perr = nil;
        id plist = [NSPropertyListSerialization propertyListWithData:data options:0 format:nil error:&perr];
        if (!plist || ![plist isKindOfClass:[NSDictionary class]]) {
            errMsg = std::string("current ") + right + " is not a valid plist dictionary";
            return false;
        }
        if (std::strcmp(right, "system.login.console") == 0) {
            id mechanisms = [(NSDictionary *)plist objectForKey:@"mechanisms"];
            if (![mechanisms isKindOfClass:[NSArray class]]) {
                errMsg = "current system.login.console plist lacks an NSArray mechanisms";
                return false;
            }
        }

        if (!writeTextFileAtomic(backupPath, xml, 0600)) {
            errMsg = std::string("failed writing backup ") + backupPath;
            return false;
        }
        return true;
    }
}

inline bool enableAuthDb(std::string &errMsg, bool keepAutoLogin = false) {
    @autoreleasepool {
        if (!pluginUsable()) {
            errMsg = "PianoUnlock.bundle is not installed in /Library/Security/SecurityAgentPlugins/ or does not load";
            return false;
        }
        piano_unlock::VaultEnvelope env;
        if (!loadVault(env) || (!env.pinSlot.enabled && !env.patternSlot.enabled)) {
            errMsg = "No PIN or pattern configured in vault";
            return false;
        }

        std::string backupErr;
        const std::string consoleBak = std::string(kBackupDir) + "/system.login.console.plist";
        const std::string screensaverBak = std::string(kBackupDir) + "/system.login.screensaver.plist";
        if (!ensureAuthDbBackupDir(backupErr) ||
            !ensureAuthDbBackup("system.login.console", consoleBak.c_str(), backupErr) ||
            !ensureAuthDbBackup("system.login.screensaver", screensaverBak.c_str(), backupErr)) {
            errMsg = backupErr;
            return false;
        }

        NSString *bakPath = [NSString stringWithFormat:@"%s/system.login.console.plist", kBackupDir];
        NSData *bakData = [NSData dataWithContentsOfFile:bakPath];
        if (!bakData) {
            errMsg = "Missing backup system.login.console.plist after auto-backup";
            return false;
        }

        NSError *err = nil;
        NSMutableDictionary *plist = [NSPropertyListSerialization
            propertyListWithData:bakData
                         options:NSPropertyListMutableContainersAndLeaves
                          format:nil
                           error:&err];
        if (![plist isKindOfClass:[NSMutableDictionary class]]) {
            errMsg = "Failed to parse backup system.login.console.plist";
            return false;
        }
        NSMutableArray *mechs = plist[@"mechanisms"];
        if (![mechs isKindOfClass:[NSMutableArray class]]) {
            errMsg = "Invalid mechanisms array in backup";
            return false;
        }

        NSUInteger idx = [mechs indexOfObject:@(kStockMechanism)];
        if (idx == NSNotFound) {
            errMsg = "loginwindow:login not found in backup mechanisms";
            return false;
        }
        [mechs replaceObjectAtIndex:idx withObject:@(kPluginMechanism)];

        NSData *xml = [NSPropertyListSerialization dataWithPropertyList:plist
                                                                 format:NSPropertyListXMLFormat_v1_0
                                                                options:0
                                                                  error:&err];
        if (!xml) {
            errMsg = "Failed to serialize modified system.login.console plist";
            return false;
        }
        // Someone is logged in already: the cold-boot login of this boot is spent, or the first lock would open by itself.
        if (!markBootAutoLoginDone()) {
            errMsg = "could not record this boot's automatic login as used";
            return false;
        }
        (void)saveUiGuard(0u);
        if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"write", @"system.login.console"], xml, nil)) {
            errMsg = "security authorizationdb write system.login.console failed";
            return false;
        }
        if (!keepAutoLogin) {
            setAutoLogin(false);
        }
        bool enabled = isAuthDbEnabled();
        publishUnlockNotifyState(enabled);
        return enabled;
    }
}

// The copy of the console rule, only if it can log someone in: a damaged one must not be written back.
inline NSData *stockConsoleBackup() {
    NSData *data = [NSData dataWithContentsOfFile:[NSString stringWithFormat:@"%s/system.login.console.plist", kBackupDir]];
    if (!data) return nil;
    NSDictionary *plist = [NSPropertyListSerialization propertyListWithData:data options:0 format:nil error:nil];
    NSArray *mechs = [plist isKindOfClass:[NSDictionary class]] ? plist[@"mechanisms"] : nil;
    const bool stock = [mechs isKindOfClass:[NSArray class]] && [mechs containsObject:@(kStockMechanism)] &&
                       ![mechs containsObject:@(kPluginMechanism)];
    return stock ? data : nil;
}

inline bool disableAuthDb(bool reenableAutoLogin, std::string &errMsg, const std::string &autoLoginUser = "") {
    @autoreleasepool {
        NSString *bakSS = [NSString stringWithFormat:@"%s/system.login.screensaver.plist", kBackupDir];
        NSData *cData = stockConsoleBackup();
        NSData *sData = [NSData dataWithContentsOfFile:bakSS];

        if (!cData) {
            // Clean synthesized fallback if the pristine backup plist was removed or damaged
            std::string liveXml;
            if (runTask(@"/usr/bin/security", @[@"authorizationdb", @"read", @"system.login.console"], nil, &liveXml) &&
                !liveXml.empty()) {
                NSData *raw = [NSData dataWithBytes:liveXml.data() length:liveXml.size()];
                NSMutableDictionary *plist = [NSPropertyListSerialization
                    propertyListWithData:raw
                                 options:NSPropertyListMutableContainersAndLeaves
                                  format:nil
                                   error:nil];
                if ([plist isKindOfClass:[NSMutableDictionary class]]) {
                    NSMutableArray *mechs = plist[@"mechanisms"];
                    if ([mechs isKindOfClass:[NSMutableArray class]]) {
                        for (NSUInteger i = 0; i < mechs.count; ++i) {
                            if ([mechs[i] isEqual:@(kPluginMechanism)]) {
                                mechs[i] = @(kStockMechanism);
                            }
                        }
                        if ([mechs containsObject:@(kStockMechanism)]) {
                            cData = [NSPropertyListSerialization dataWithPropertyList:plist
                                                                               format:NSPropertyListXMLFormat_v1_0
                                                                              options:0
                                                                                error:nil];
                        }
                    }
                }
            }
        }
        if (!cData) {
            errMsg = "Unable to read backup or synthesize stock system.login.console";
            return false;
        }
        if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"write", @"system.login.console"], cData, nil)) {
            errMsg = "Failed to restore system.login.console";
            return false;
        }
        // Piano never writes the screensaver rule, so a failure here leaves login as it should be.
        if (sData && !runTask(@"/usr/bin/security", @[@"authorizationdb", @"write", @"system.login.screensaver"], sData, nil)) {
            errMsg = "system.login.screensaver could not be written back";
        }
        if (reenableAutoLogin) {
            setAutoLogin(true, autoLoginUser);
        }
        bool stillEnabled = isAuthDbEnabled();
        publishUnlockNotifyState(stillEnabled);
        return !stillEnabled;
    }
}

// -----------------------------------------------------------------------------
// Login-Window piano-osk (PianoTouchKeyboard) Coordination
// -----------------------------------------------------------------------------
inline bool isKeyboardCoverAttached() {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoKeyboard"));
    if (!svc) return false;
    CFTypeRef val = IORegistryEntryCreateCFProperty(svc, CFSTR("piano-keyboard-attached"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    if (!val) return false;
    bool attached = false;
    if (CFGetTypeID(val) == CFBooleanGetTypeID()) {
        attached = CFBooleanGetValue(static_cast<CFBooleanRef>(val)) != false;
    } else if (CFGetTypeID(val) == CFNumberGetTypeID()) {
        long n = 0;
        if (CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberLongType, &n)) {
            attached = (n != 0);
        }
    }
    CFRelease(val);
    return attached;
}

inline bool isLoginTouchKeyboardPresent() {
    CFMutableDictionaryRef match = IOServiceMatching("IOHIDDevice");
    if (!match) return false;
    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) != KERN_SUCCESS) return false;
    bool found = false;
    io_service_t svc = 0;
    while ((svc = IOIteratorNext(iter)) != 0) {
        CFTypeRef prod = IORegistryEntryCreateCFProperty(svc, CFSTR(kIOHIDProductKey), kCFAllocatorDefault, 0);
        CFTypeRef ser  = IORegistryEntryCreateCFProperty(svc, CFSTR(kIOHIDSerialNumberKey), kCFAllocatorDefault, 0);
        if (prod && ser &&
            CFGetTypeID(prod) == CFStringGetTypeID() &&
            CFGetTypeID(ser) == CFStringGetTypeID() &&
            CFEqual(prod, CFSTR("PianoTouchKeyboard")) &&
            CFEqual(ser, CFSTR("0"))) {
            found = true;
        }
        if (prod) CFRelease(prod);
        if (ser) CFRelease(ser);
        IOObjectRelease(svc);
        if (found) break;
    }
    IOObjectRelease(iter);
    return found;
}

// Coordinate with uid-0 PianoTouchKeyboard at loginwindow:
//   - visible == false (PIN / Pattern mode): hide PianoTouchKeyboard (OSK_MANUAL) and ack seenToken
//     so piano-osk does not spawn UniversalAccess AssistiveControl over the PIN/Pattern UI.
//   - visible == true ("使用系统密码" fallback): raise PianoTouchKeyboard (OSK_ALWAYS) when no
//     physical keyboard cover is attached. Returns true if PianoTouchKeyboard is running.
inline bool setLoginWindowOskVisible(bool visible) {
    const bool coverAttached = isKeyboardCoverAttached();
    const bool touchKbdPresent = isLoginTouchKeyboardPresent();
    if (!touchKbdPresent) return false;

    int modeTok = NOTIFY_TOKEN_INVALID;
    int seenTok = NOTIFY_TOKEN_INVALID;
    if (notify_register_check(kLoginOskModeNotify, &modeTok) != NOTIFY_STATUS_OK || modeTok == NOTIFY_TOKEN_INVALID) {
        return false;
    }
    (void)notify_register_check(kLoginOskSeenNotify, &seenTok);

    uint64_t prev = 0ULL;
    (void)notify_get_state(modeTok, &prev);
    if (!visible && seenTok != NOTIFY_TOKEN_INVALID && prev != 0ULL) {
        // Acknowledge existing OSK_ALWAYS token first so piano-osk's 5s fallback timer clears cleanly.
        (void)notify_set_state(seenTok, prev);
        (void)notify_post(kLoginOskSeenNotify);
    }

    uint64_t stamp = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) & ~kOskModeBits;
    if (stamp == 0ULL || stamp <= (prev & ~kOskModeBits)) {
        stamp = (prev & ~kOskModeBits) + 4ULL;
    }
    const uint64_t wantMode = (visible && !coverAttached) ? kOskModeAlways : kOskModeManual;
    const uint64_t nextState = stamp | wantMode;
    (void)notify_set_state(modeTok, nextState);
    (void)notify_post(kLoginOskModeNotify);
    if (seenTok != NOTIFY_TOKEN_INVALID) {
        (void)notify_set_state(seenTok, nextState);
        (void)notify_post(kLoginOskSeenNotify);
        (void)notify_cancel(seenTok);
    }
    (void)notify_cancel(modeTok);
    return !coverAttached;
}

// -----------------------------------------------------------------------------
// MobileKeyBag & Screensaver Lock Screen Password Grace Period Readers
// -----------------------------------------------------------------------------
inline piano_unlock::KeybagLockState readKeybagLockState() {
    typedef int (*MKBGetDeviceLockStateFn)(CFDictionaryRef);
    static MKBGetDeviceLockStateFn fn = []() -> MKBGetDeviceLockStateFn {
        void *h = dlopen("/System/Library/PrivateFrameworks/MobileKeyBag.framework/MobileKeyBag",
                         RTLD_LAZY | RTLD_LOCAL);
        return h ? reinterpret_cast<MKBGetDeviceLockStateFn>(dlsym(h, "MKBGetDeviceLockState")) : nullptr;
    }();
    if (!fn) return piano_unlock::KeybagLockState::Unknown;
    return piano_unlock::classifyKeybagState(fn(nullptr));
}

inline bool readMobileKeyBagGracePeriodSec(uint64_t &outSec) {
    typedef CFDictionaryRef (*MKBDeviceGetGracePeriodFn)(CFDictionaryRef);
    static MKBDeviceGetGracePeriodFn fn = []() -> MKBDeviceGetGracePeriodFn {
        void *h = dlopen("/System/Library/PrivateFrameworks/MobileKeyBag.framework/MobileKeyBag",
                         RTLD_LAZY | RTLD_LOCAL);
        return h ? reinterpret_cast<MKBDeviceGetGracePeriodFn>(dlsym(h, "MKBDeviceGetGracePeriod")) : nullptr;
    }();
    if (!fn) return false;
    @autoreleasepool {
        NSDictionary *dict = CFBridgingRelease(fn(nullptr));
        if (![dict isKindOfClass:[NSDictionary class]]) return false;
        NSNumber *val = dict[@"GracePeriod"];
        if (![val isKindOfClass:[NSNumber class]]) return false;
        long long sec = [val longLongValue];
        if (sec < 0) return false;
        outSec = static_cast<uint64_t>(sec);
        return true;
    }
}

inline void readScreensaverPasswordPolicy(bool &outAskForPassword, uint64_t &outGracePeriodSec) {
    outAskForPassword = true;
    outGracePeriodSec = 0ULL;
    @autoreleasepool {
        CFPreferencesAppSynchronize(CFSTR("com.apple.screensaver"));
        Boolean keyExists = false;
        Boolean ask = CFPreferencesGetAppBooleanValue(CFSTR("askForPassword"),
                                                      CFSTR("com.apple.screensaver"),
                                                      &keyExists);
        if (keyExists) {
            outAskForPassword = (ask != false);
        }
        uint64_t mkbGrace = 0ULL;
        if (readMobileKeyBagGracePeriodSec(mkbGrace)) {
            outGracePeriodSec = mkbGrace;
            return;
        }
        Boolean delayExists = false;
        CFIndex delay = CFPreferencesGetAppIntegerValue(CFSTR("askForPasswordDelay"),
                                                        CFSTR("com.apple.screensaver"),
                                                        &delayExists);
        if (delayExists && delay > 0) {
            outGracePeriodSec = static_cast<uint64_t>(delay);
        }
    }
}

} // namespace piano_unlock_sys
