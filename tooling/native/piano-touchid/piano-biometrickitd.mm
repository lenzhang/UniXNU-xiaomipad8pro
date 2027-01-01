// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * piano-biometrickitd.mm
 * Native macOS Touch ID (Route 2) BiometricKit XPC daemon backed by the real
 * Xiaomi Pad 8 Pro (SM8750) Goodix GF3656 fingerprint sensor & Qualcomm
 * TrustZone (gfpia.elf) + AppleCredentialManager (acm_fastsim=1) bridge.
 *
 * Subclasses Apple's BiometricKitXPCServer at runtime (zero /System changes)
 * and serves the com.apple.biometrickitd Mach service so bioutil, LAContext,
 * coreauthd, pam_tid.so, Safari AutoFill, and System Settings natively use
 * Touch ID.
 */

#import <CommonCrypto/CommonDigest.h>
#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <dlfcn.h>
#import <mach/mach.h>
#import <notify.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <os/lock.h>
#import <signal.h>
#import <stdarg.h>
#import <stdio.h>
#import <stdlib.h>
#import <string.h>
#import <sys/stat.h>
#import <unistd.h>

#include <atomic>

extern "C" {
#include "PianoFingerprintABI.h"
#include "piano-goodix.h"
}

// ---- Logging ----

static FILE *gLogFile = nullptr;
static os_unfair_lock gLogLock = OS_UNFAIR_LOCK_INIT;

static void bklog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void bklog(const char *fmt, ...)
{
    va_list ap;
    char msg[2048];
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    char tbuf[32];
    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tm);

    os_unfair_lock_lock(&gLogLock);
    if (!gLogFile) {
        gLogFile = fopen("/var/log/piano-biometrickitd.log", "a");
        if (gLogFile)
            setvbuf(gLogFile, nullptr, _IOLBF, 0);
    }
    if (gLogFile)
        fprintf(gLogFile, "[%s.%03ld] %s\n", tbuf, ts.tv_nsec / 1000000L, msg);
    fprintf(stderr, "[piano-biometrickitd] %s\n", msg);
    os_unfair_lock_unlock(&gLogLock);
}

// ---- Kernel ACM bridge (via PianoFingerprint IOUserClient) ----

static kern_return_t acmOpenService(io_connect_t *outConn)
{
    io_service_t svc = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching(PIANO_FP_SERVICE_NAME));
    if (svc == IO_OBJECT_NULL)
        return kIOReturnNotFound;
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS)
        return kr;
    *outConn = conn;
    return KERN_SUCCESS;
}

static kern_return_t acmSetBiometry(uint8_t builtinType, uint8_t availMask)
{
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = acmOpenService(&conn);
    if (kr != KERN_SUCCESS) {
        bklog("acmSetBiometry: IOServiceOpen failed 0x%x", kr);
        return kr;
    }
    uint64_t in[2] = {builtinType, availMask};
    kr = IOConnectCallScalarMethod(conn, kPianoFpSelAcmSetBiometry, in, 2, nullptr, nullptr);
    IOServiceClose(conn);
    bklog("acmSetBiometry(builtin=%u, avail=0x%x) -> 0x%x", builtinType, availMask, kr);
    return kr;
}

static kern_return_t acmInjectBiometryMatch(const PianoFpAcmMatchReq *req)
{
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = acmOpenService(&conn);
    if (kr != KERN_SUCCESS) {
        bklog("acmInjectBiometryMatch: IOServiceOpen failed 0x%x", kr);
        return kr;
    }
    kr = IOConnectCallStructMethod(conn, kPianoFpSelAcmInjectMatch, req, sizeof(*req), nullptr, nullptr);
    IOServiceClose(conn);
    bklog("acmInjectBiometryMatch(scope=%u, flags=0x%x) -> 0x%x", req->scope, req->flags, kr);
    return kr;
}

// ---- Persistent Touch ID Metadata Store ----
// Syncs /private/var/db/piano-goodix/touchid.json with real TrustZone templates

static NSString *const kStorePath = @"/private/var/db/piano-goodix/touchid.json";
static constexpr int kMaxTemplatesPerUser = 5;
static const unsigned int kFingerOrder[10] = {6, 7, 1, 2, 8, 3, 9, 4, 10, 5};

static os_unfair_lock gStoreLock = OS_UNFAIR_LOCK_INIT;
static NSMutableDictionary *gStore = nil;  // { "systemConfig": {...}, "users": { "501": {...} } }

static void ensureStoreDirLocked(void)
{
    mkdir("/private/var/db/piano-goodix", 0700);
    chmod("/private/var/db/piano-goodix", 0700);
}

static NSMutableDictionary *defaultSystemConfig(void)
{
    return [@{
        @"biometry": @1,
        @"unlock": @1,
        @"identification": @1,
        @"login": @1,
    } mutableCopy];
}

static NSMutableDictionary *defaultUserConfig(void)
{
    return [@{
        @"unlock": @1,
        @"identification": @1,
        @"login": @1,
        @"applePay": @1,
    } mutableCopy];
}

static void saveStoreLocked(void)
{
    ensureStoreDirLocked();
    NSError *err = nil;
    NSData *data = [NSJSONSerialization dataWithJSONObject:gStore
                                                   options:NSJSONWritingPrettyPrinted
                                                     error:&err];
    if (!data) {
        bklog("saveStoreLocked: JSON encode failed: %s", [[err description] UTF8String]);
        return;
    }
    NSString *tmp = [kStorePath stringByAppendingString:@".tmp"];
    if ([data writeToFile:tmp atomically:NO]) {
        chmod([tmp UTF8String], 0600);
        rename([tmp UTF8String], [kStorePath UTF8String]);
    }
}

static void loadStoreLocked(void)
{
    if (gStore)
        return;
    NSData *data = [NSData dataWithContentsOfFile:kStorePath];
    if (data) {
        id obj = [NSJSONSerialization JSONObjectWithData:data
                                                 options:NSJSONReadingMutableContainers
                                                   error:nil];
        if ([obj isKindOfClass:[NSMutableDictionary class]]) {
            gStore = obj;
        }
    }
    if (!gStore) {
        gStore = [@{
            @"systemConfig": defaultSystemConfig(),
            @"users": [@{} mutableCopy],
        } mutableCopy];
    }
    if (![gStore[@"systemConfig"] isKindOfClass:[NSMutableDictionary class]])
        gStore[@"systemConfig"] = defaultSystemConfig();
    if (![gStore[@"users"] isKindOfClass:[NSMutableDictionary class]])
        gStore[@"users"] = [@{} mutableCopy];
}

static NSMutableDictionary *userRecordLocked(uint32_t uid)
{
    loadStoreLocked();
    NSString *key = [NSString stringWithFormat:@"%u", uid];
    NSMutableDictionary *users = gStore[@"users"];
    NSMutableDictionary *rec = users[key];
    if (![rec isKindOfClass:[NSMutableDictionary class]]) {
        rec = [@{
            @"catacombUUID": [[NSUUID UUID] UUIDString],
            @"userConfig": defaultUserConfig(),
            @"identities": [@[] mutableCopy],
        } mutableCopy];
        users[key] = rec;
        saveStoreLocked();
    }
    if (![rec[@"catacombUUID"] isKindOfClass:[NSString class]])
        rec[@"catacombUUID"] = [[NSUUID UUID] UUIDString];
    if (![rec[@"userConfig"] isKindOfClass:[NSMutableDictionary class]])
        rec[@"userConfig"] = defaultUserConfig();
    if (![rec[@"identities"] isKindOfClass:[NSMutableArray class]])
        rec[@"identities"] = [@[] mutableCopy];
    return rec;
}

static NSString *nextFingerNameLocked(NSArray *identities)
{
    NSMutableSet *used = [NSMutableSet set];
    for (NSDictionary *d in identities) {
        if ([d[@"name"] isKindOfClass:[NSString class]])
            [used addObject:d[@"name"]];
    }
    for (int i = 1; i <= 20; i++) {
        NSString *cand = [NSString stringWithFormat:@"Finger %d", i];
        if (![used containsObject:cand])
            return cand;
    }
    return @"Finger";
}

// Sync one user's metadata with real TrustZone template list from piano_goodix_list()
static void syncUserTemplates(uint32_t uid)
{
    unsigned int fingers[10] = {0};
    size_t count = 0;
    int rc = piano_goodix_list(uid, fingers, &count);
    if (rc != 0) {
        bklog("syncUserTemplates(uid=%u): piano_goodix_list rc=%d", uid, rc);
        return;
    }

    NSMutableSet<NSNumber *> *liveSet = [NSMutableSet set];
    for (size_t i = 0; i < count && i < 10; i++)
        [liveSet addObject:@(fingers[i])];

    os_unfair_lock_lock(&gStoreLock);
    NSMutableDictionary *rec = userRecordLocked(uid);
    NSMutableArray *idents = rec[@"identities"];
    BOOL changed = NO;

    // Remove entries no longer present in TrustZone
    NSMutableArray *kept = [NSMutableArray array];
    NSMutableSet<NSNumber *> *knownFingers = [NSMutableSet set];
    for (NSMutableDictionary *entry in idents) {
        NSNumber *f = entry[@"finger"];
        if (f && [liveSet containsObject:f] && ![knownFingers containsObject:f]) {
            [kept addObject:entry];
            [knownFingers addObject:f];
        } else {
            changed = YES;
        }
    }

    // Add newly discovered real TrustZone templates
    for (size_t i = 0; i < count && i < 10; i++) {
        NSNumber *f = @(fingers[i]);
        if (![knownFingers containsObject:f]) {
            NSMutableDictionary *entry = [@{
                @"finger": f,
                @"uuid": [[NSUUID UUID] UUIDString],
                @"name": nextFingerNameLocked(kept),
                @"creationTime": @([[NSDate date] timeIntervalSince1970]),
            } mutableCopy];
            [kept addObject:entry];
            [knownFingers addObject:f];
            changed = YES;
            bklog("syncUserTemplates(uid=%u): adopted TZ finger=%u as '%s' uuid=%s",
                  uid, fingers[i], [entry[@"name"] UTF8String], [entry[@"uuid"] UTF8String]);
        }
    }

    if (changed) {
        rec[@"identities"] = kept;
        saveStoreLocked();
    }
    os_unfair_lock_unlock(&gStoreLock);
}

static id pianoAccessory(void)
{
    static id sAcc = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        Class grpCls = objc_getClass("BiometricKitAccessoryGroup");
        Class accCls = objc_getClass("BiometricKitAccessory");
        if (!grpCls || !accCls)
            return;
        NSUUID *grpUUID = [[NSUUID alloc] initWithUUIDString:@"A1B2C3D4-5087-4F90-9001-5049414E4F01"];
        NSUUID *accUUID = [[NSUUID alloc] initWithUUIDString:@"A1B2C3D4-5087-4F90-9002-5049414E4F02"];
        id grp = [[grpCls alloc] init];
        ((void (*)(id, SEL, uint32_t))objc_msgSend)(grp, sel_registerName("setType:"), 1);
        ((void (*)(id, SEL, id))objc_msgSend)(grp, sel_registerName("setUuid:"), grpUUID);
        ((void (*)(id, SEL, id))objc_msgSend)(grp, sel_registerName("setName:"), @"Built-in Touch ID");

        id acc = [[accCls alloc] init];
        // type=2 (Touch ID accessory), flags: bit0=removable(0=builtin), bit1=connected(1), bit2=authorized(1)
        ((void (*)(id, SEL, uint32_t))objc_msgSend)(acc, sel_registerName("setType:"), 2);
        ((void (*)(id, SEL, uint32_t))objc_msgSend)(acc, sel_registerName("setFlags:"), 0x6u);
        ((void (*)(id, SEL, id))objc_msgSend)(acc, sel_registerName("setUuid:"), accUUID);
        ((void (*)(id, SEL, id))objc_msgSend)(acc, sel_registerName("setName:"), @"Piano Touch ID");
        ((void (*)(id, SEL, id))objc_msgSend)(acc, sel_registerName("setGroup:"), grp);
        sAcc = acc;
    });
    return sAcc;
}

static id makeBKIdentity(uint32_t uid, NSDictionary *entry)
{
    Class cls = objc_getClass("BiometricKitIdentity");
    if (!cls)
        return nil;
    id ident = [[cls alloc] init];
    NSUUID *uuid = [[NSUUID alloc] initWithUUIDString:entry[@"uuid"]];
    if (!uuid)
        uuid = [NSUUID UUID];
    NSString *name = entry[@"name"] ?: @"Finger 1";
    double ts = [entry[@"creationTime"] doubleValue];
    NSDate *ctime = ts > 0 ? [NSDate dateWithTimeIntervalSince1970:ts] : [NSDate date];

    ((void (*)(id, SEL, uint32_t))objc_msgSend)(ident, sel_registerName("setUserID:"), uid);
    ((void (*)(id, SEL, int))objc_msgSend)(ident, sel_registerName("setType:"), 1);  // Touch ID
    ((void (*)(id, SEL, int))objc_msgSend)(ident, sel_registerName("setAttribute:"), 0);
    ((void (*)(id, SEL, int))objc_msgSend)(ident, sel_registerName("setEntity:"), 0);
    ((void (*)(id, SEL, uint32_t))objc_msgSend)(ident, sel_registerName("setFlags:"), 0);
    ((void (*)(id, SEL, id))objc_msgSend)(ident, sel_registerName("setUuid:"), uuid);
    ((void (*)(id, SEL, id))objc_msgSend)(ident, sel_registerName("setName:"), name);
    ((void (*)(id, SEL, id))objc_msgSend)(ident, sel_registerName("setCreationTime:"), ctime);
    id acc = pianoAccessory();
    if (acc)
        ((void (*)(id, SEL, id))objc_msgSend)(ident, sel_registerName("setAccessory:"), acc);
    return ident;
}

static NSUUID *catacombUUIDForUser(uint32_t uid)
{
    os_unfair_lock_lock(&gStoreLock);
    NSMutableDictionary *rec = userRecordLocked(uid);
    NSString *s = rec[@"catacombUUID"];
    os_unfair_lock_unlock(&gStoreLock);
    NSUUID *u = [[NSUUID alloc] initWithUUIDString:s];
    return u ?: [NSUUID UUID];
}

static NSData *databaseHashForUser(uint32_t uid)
{
    os_unfair_lock_lock(&gStoreLock);
    NSMutableDictionary *rec = userRecordLocked(uid);
    NSString *cat = rec[@"catacombUUID"] ?: @"";
    NSMutableArray<NSString *> *uuids = [NSMutableArray array];
    for (NSDictionary *d in rec[@"identities"]) {
        if ([d[@"uuid"] isKindOfClass:[NSString class]])
            [uuids addObject:d[@"uuid"]];
    }
    os_unfair_lock_unlock(&gStoreLock);

    [uuids sortUsingSelector:@selector(compare:)];
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    const char *cs = [cat UTF8String];
    CC_SHA256_Update(&ctx, cs, (CC_LONG)strlen(cs));
    for (NSString *u in uuids) {
        const char *us = [u UTF8String];
        CC_SHA256_Update(&ctx, us, (CC_LONG)strlen(us));
    }
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &ctx);
    return [NSData dataWithBytes:digest length:sizeof(digest)];
}

static NSArray *bkIdentitiesForUser(uint32_t uid)
{
    os_unfair_lock_lock(&gStoreLock);
    NSMutableDictionary *rec = userRecordLocked(uid);
    NSArray *raw = [rec[@"identities"] copy];
    os_unfair_lock_unlock(&gStoreLock);

    NSMutableArray *out = [NSMutableArray arrayWithCapacity:raw.count];
    for (NSDictionary *d in raw) {
        id ident = makeBKIdentity(uid, d);
        if (ident)
            [out addObject:ident];
    }
    return out;
}

static uint32_t defaultActiveUID(void)
{
    os_unfair_lock_lock(&gStoreLock);
    loadStoreLocked();
    NSDictionary *users = gStore[@"users"];
    uint32_t found = 501;
    for (NSString *k in users) {
        NSDictionary *rec = users[k];
        if ([rec[@"identities"] count] > 0) {
            found = (uint32_t)[k longLongValue];
            break;
        }
    }
    os_unfair_lock_unlock(&gStoreLock);
    return found;
}

static uint32_t extractUIDFromFilterOrOptions(id filter, NSDictionary *options)
{
    if ([filter isKindOfClass:[NSNumber class]]) {
        uint32_t u = [(NSNumber *)filter unsignedIntValue];
        if (u != 0 && u != 0xffffffffu)
            return u;
    }
    if ([filter isKindOfClass:[NSDictionary class]]) {
        for (NSString *k in (NSDictionary *)filter) {
            id v = filter[k];
            if ([v isKindOfClass:[NSNumber class]] &&
                ([k rangeOfString:@"User" options:NSCaseInsensitiveSearch].location != NSNotFound)) {
                uint32_t u = [(NSNumber *)v unsignedIntValue];
                if (u != 0 && u != 0xffffffffu)
                    return u;
            }
        }
    }
    if ([options isKindOfClass:[NSDictionary class]]) {
        for (NSString *k in options) {
            id v = options[k];
            if ([v isKindOfClass:[NSNumber class]] &&
                ([k rangeOfString:@"User" options:NSCaseInsensitiveSearch].location != NSNotFound)) {
                uint32_t u = [(NSNumber *)v unsignedIntValue];
                if (u != 0 && u != 0xffffffffu)
                    return u;
            }
        }
    }
    return defaultActiveUID();
}

static NSData *extractAcmContextFromOptions(NSDictionary *options)
{
    if (![options isKindOfClass:[NSDictionary class]])
        return nil;
    // Known Apple BiometricKit option keys for ACM externalized context (16-byte ACMHandle)
    NSArray<NSString *> *preferredKeys = @[
        @"BKOptionMatchCredentialSet",
        @"BKMatchOptionCredentialSet",
        @"BKOptionCredentialSet",
        @"BKOptionACMContext",
        @"BKMatchOptionACMContext",
        @"ACMContext",
    ];
    for (NSString *k in preferredKeys) {
        id v = options[k];
        if ([v isKindOfClass:[NSData class]] && [(NSData *)v length] == 16) {
            bklog("extractAcmContext: found 16B handle under key '%s'", [k UTF8String]);
            return v;
        }
    }
    // Fallback: look for any 16-byte NSData whose key mentions Credential/ACM/Context
    for (NSString *k in options) {
        id v = options[k];
        if ([v isKindOfClass:[NSData class]] && [(NSData *)v length] == 16) {
            bklog("extractAcmContext: found 16B NSData under key '%s'", [k UTF8String]);
            return v;
        }
    }
    return nil;
}

// ---- Active Biometric Operation Serialization & Cancellation ----

static dispatch_queue_t gGoodixQueue = nullptr;
static std::atomic<uint64_t> gOpGeneration{0};
static std::atomic<bool> gCancelRequested{false};
static std::atomic<bool> gFingerOn{false};
static std::atomic<uintptr_t> gActiveOpOwner{0};
static std::atomic<bool> gOpRunning{false};

struct OpRunningGuard {
    uint64_t gen;
    ~OpRunningGuard() {
        if (gOpGeneration.load() == gen) {
            gOpRunning.store(false);
            gActiveOpOwner.store(0);
        }
    }
};

struct GoodixOpCtx {
    uint64_t gen;
    __unsafe_unretained id client;
    int initialRemaining;
    bool isEnroll;
};

static int opShouldCancel(void *ctx)
{
    auto *c = static_cast<GoodixOpCtx *>(ctx);
    return (gCancelRequested.load() || gOpGeneration.load() != c->gen) ? 1 : 0;
}

static void sendClientStatus(id client, uint32_t msg)
{
    if (!client)
        return;
    @try {
        SEL s = sel_registerName("statusMessage:");
        if ([client respondsToSelector:s]) {
            ((void (*)(id, SEL, uint32_t))objc_msgSend)(client, s, msg);
        }
    } @catch (NSException *ex) {
        bklog("sendClientStatus(%u) exception: %s", msg, [[ex description] UTF8String]);
    }
}

static void opProgressCallback(enum piano_goodix_progress event, unsigned int remaining, void *ctx)
{
    auto *c = static_cast<GoodixOpCtx *>(ctx);
    id client = c->client;
    if (opShouldCancel(ctx))
        return;

    switch (event) {
    case PIANO_GOODIX_FINGER_DOWN:
        gFingerOn.store(true);
        bklog("goodix event: FINGER_DOWN (remaining=%u)", remaining);
        sendClientStatus(client, 63);  // BKStatusFingerOn
        break;
    case PIANO_GOODIX_FINGER_UP:
        gFingerOn.store(false);
        bklog("goodix event: FINGER_UP");
        sendClientStatus(client, 64);  // BKStatusFingerOff
        break;
    case PIANO_GOODIX_ENROLL_PROGRESS: {
        if (c->initialRemaining <= 0)
            c->initialRemaining = (int)(remaining > 0 ? remaining + 1 : 26);
        int total = c->initialRemaining > 0 ? c->initialRemaining : 26;
        int done = total - (int)remaining;
        if (done < 1) done = 1;
        // Apple BKEnrollOperation::statusMessage:details:client: computes:
        //   percentCompleted = ((statusMessage - 100) * 100) / 255   (valid range: 100..355)
        // Sending 100..200 previously capped the macOS UI at 39%!
        int raw255 = (done * 255) / total;
        if (raw255 < 10) raw255 = 10;
        if (raw255 > 252) raw255 = 252;
        int pct = (raw255 * 100) / 255;
        bklog("goodix event: ENROLL_PROGRESS remaining=%u -> %d%% (status=%u)",
              remaining, pct, 100u + (uint32_t)raw255);
        sendClientStatus(client, 100u + (uint32_t)raw255);
        break;
    }
    case PIANO_GOODIX_RETRY:
        bklog("goodix event: RETRY (remaining=%u, isEnroll=%d) - continuing capture", remaining, c->isEnroll);
        // Do NOT send statusMessage:51 during enrollment — 51 is BKStatusEnrollFailed (fatal abort)!
        break;
    case PIANO_GOODIX_NOT_MATCH:
        bklog("goodix event: NOT_MATCH");
        break;
    }
}

static bool cancelActiveOp(const char *reason, id requestingClient)
{
    uintptr_t reqPtr = (uintptr_t)(__bridge void *)requestingClient;
    uintptr_t curOwner = gActiveOpOwner.load();
    if (requestingClient != nil && (!gOpRunning.load() || curOwner == 0 || curOwner != reqPtr)) {
        // Ignore cancel from unrelated clients (e.g. temporary BKDevice instances polling listAccessories/identities)
        return false;
    }
    uint64_t gen = gOpGeneration.fetch_add(1) + 1;
    gCancelRequested.store(true);
    gActiveOpOwner.store(0);
    bklog("cancelActiveOp(%s, ownerMatch=%d) -> gen=%llu",
          reason, requestingClient == nil ? -1 : 1, (unsigned long long)gen);
    return true;
}

// ---- BiometricKitXPCServer Subclass Method Implementations ----

static uint32_t imp_serviceConnect(id self, SEL _cmd) { return 0; }
static int imp_retZeroInt(id self, SEL _cmd) { return 0; }
static int imp_retZeroInt1(id self, SEL _cmd, id a1) { return 0; }
static int imp_retZeroIntU32(id self, SEL _cmd, uint32_t a1) { return 0; }
static void imp_noopVoid(id self, SEL _cmd) {}
static BOOL imp_retYES(id self, SEL _cmd) { return YES; }
static BOOL imp_retNOClient(id self, SEL _cmd, id client) { return NO; }
static BOOL imp_isFingerOn(id self, SEL _cmd, id client) { return gFingerOn.load() ? YES : NO; }

static BOOL imp_templatesExistAtBoot(id self, SEL _cmd)
{
    return bkIdentitiesForUser(defaultActiveUID()).count > 0;
}

static BOOL imp_listenerShouldAccept(id self, SEL _cmd, NSXPCListener *listener, NSXPCConnection *conn)
{
    bklog("XPC incoming connection from pid=%d uid=%u", conn.processIdentifier, conn.effectiveUserIdentifier);
    struct objc_super sup = {self, class_getSuperclass(object_getClass(self))};
    BOOL ok = ((BOOL (*)(struct objc_super *, SEL, id, id))objc_msgSendSuper)(
        &sup, _cmd, listener, conn);
    bklog("XPC connection pid=%d accepted=%d", conn.processIdentifier, ok);
    return ok;
}

static NSArray *imp_identities(id self, SEL _cmd, id filter, id client)
{
    uint32_t uid = extractUIDFromFilterOrOptions(filter, nil);
    NSArray *ids = bkIdentitiesForUser(uid);
    bklog("identities(filter=%s) uid=%u -> %lu templates",
          filter ? [[filter description] UTF8String] : "nil",
          uid, (unsigned long)ids.count);
    return ids;
}

static id imp_getIdentityFromUUID(id self, SEL _cmd, NSUUID *uuid, id client)
{
    if (!uuid)
        return nil;
    NSString *target = [uuid UUIDString];
    os_unfair_lock_lock(&gStoreLock);
    loadStoreLocked();
    NSDictionary *users = gStore[@"users"];
    for (NSString *k in users) {
        uint32_t uid = (uint32_t)[k longLongValue];
        for (NSDictionary *d in users[k][@"identities"]) {
            if ([d[@"uuid"] isEqualToString:target]) {
                id ident = makeBKIdentity(uid, d);
                os_unfair_lock_unlock(&gStoreLock);
                return ident;
            }
        }
    }
    os_unfair_lock_unlock(&gStoreLock);
    return nil;
}

static NSUUID *imp_getIdentitiesDatabaseUUID(id self, SEL _cmd, uint32_t uid, id client)
{
    if (uid == 0 || uid == 0xffffffffu)
        uid = defaultActiveUID();
    NSUUID *u = catacombUUIDForUser(uid);
    bklog("getIdentitiesDatabaseUUIDForUser(%u) -> %s", uid, [[u UUIDString] UTF8String]);
    return u;
}

static NSData *imp_getIdentitiesDatabaseHash(id self, SEL _cmd, uint32_t uid, id client)
{
    if (uid == 0 || uid == 0xffffffffu)
        uid = defaultActiveUID();
    NSData *h = databaseHashForUser(uid);
    bklog("getIdentitiesDatabaseHashForUser(%u) -> %lu bytes", uid, (unsigned long)h.length);
    return h;
}

static int64_t imp_getMaxIdentityCount(id self, SEL _cmd, int type, id client)
{
    return kMaxTemplatesPerUser;
}

static int64_t imp_getFreeIdentityCount(id self, SEL _cmd, int type, uint32_t uid, id client)
{
    if (uid == 0 || uid == 0xffffffffu)
        uid = defaultActiveUID();
    NSUInteger used = bkIdentitiesForUser(uid).count;
    int64_t freeCnt = (int64_t)kMaxTemplatesPerUser - (int64_t)used;
    return freeCnt > 0 ? freeCnt : 0;
}

static int imp_getFreeIdentityCountAccessory(id self, SEL _cmd, uint64_t *outCount,
                                             uint32_t uid, id grp, id client)
{
    if (outCount)
        *outCount = (uint64_t)imp_getFreeIdentityCount(self, _cmd, 1, uid, client);
    return 0;
}

static int imp_getBiometryAvailability(id self, SEL _cmd, int64_t *outAvail,
                                       uint32_t uid, id client)
{
    // BKBiometryAvailability: 1 = built-in Touch ID available
    if (outAvail)
        *outAvail = 1;
    bklog("getBiometryAvailability(uid=%u) -> avail=1", uid);
    return 0;
}

static int imp_getBioLockoutState(id self, SEL _cmd, int64_t *outState,
                                  uint32_t uid, id client)
{
    // Raw device lockout bitmask:
    //   bit 3 (0x008) = unlock token valid (clears extended bit 0x10)
    //   bit 9 (0x200) = bio match valid    (clears extended bit 0x20)
    // -> BKDevice lockoutState = 1 (Unlocked), extendedBioLockoutState = 0 (Unlocked)
    if (outState)
        *outState = 0x208;
    bklog("getBioLockoutState(uid=%u) -> raw=0x208 (Unlocked + UnlockTokenValid)", uid);
    return 0;
}

static int64_t imp_getDeviceState(id self, SEL _cmd, id client)
{
    return 1;  // Ready / Idle
}

static int imp_getDeviceHardwareState(id self, SEL _cmd, uint32_t *outState, id client)
{
    if (outState)
        *outState = 1;
    return 0;
}

static int64_t imp_getProvisioningState(id self, SEL _cmd, id client)
{
    return 1;  // Provisioned
}

static int64_t imp_getSensorCalibrationStatus(id self, SEL _cmd, id client)
{
    return 0;  // Calibrated
}

static NSDictionary *imp_getSensorInfo(id self, SEL _cmd, id client)
{
    return @{@"BKDeviceSensorType": @1};
}

static int imp_getDeviceProperties(id self, SEL _cmd, NSDictionary *__autoreleasing *outProps, id client)
{
    bklog("getDeviceProperties called");
    if (outProps)
        *outProps = @{};
    return 0;
}

static int imp_listAccessories(id self, SEL _cmd, NSArray *__autoreleasing *outAccs, id client)
{
    id acc = pianoAccessory();
    NSArray *arr = acc ? @[acc] : @[];
    bklog("listAccessories -> %lu accessory(ies): %s",
          (unsigned long)arr.count, [[arr description] UTF8String]);
    if (outAccs)
        *outAccs = arr;
    return 0;
}

static NSSet *imp_accessorySet(id self, SEL _cmd)
{
    id acc = pianoAccessory();
    return acc ? [NSSet setWithObject:acc] : [NSSet set];
}

static NSDictionary *imp_getProtectedConfig(id self, SEL _cmd, uint32_t uid, id client)
{
    if (uid == 0 || uid == 0xffffffffu)
        uid = defaultActiveUID();
    os_unfair_lock_lock(&gStoreLock);
    NSMutableDictionary *rec = userRecordLocked(uid);
    NSDictionary *uc = [rec[@"userConfig"] copy];
    os_unfair_lock_unlock(&gStoreLock);

    NSNumber *unlock = uc[@"unlock"] ?: @1;
    NSNumber *ident = uc[@"identification"] ?: @1;
    NSNumber *login = uc[@"login"] ?: @1;
    NSNumber *pay = uc[@"applePay"] ?: @1;

    NSDictionary *cfg = @{
        @"BKUserCfgTouchIDUnlockEnabled": unlock,
        @"BKUserCfgTouchIDIdentificationEnabled": ident,
        @"BKUserCfgTouchIDLoginEnabled": login,
        @"BKUserCfgTouchIDApplePayEnabled": pay,
        @"BKUserCfgEffectiveTouchIDUnlockEnabled": unlock,
        @"BKUserCfgEffectiveTouchIDIdentificationEnabled": ident,
        @"BKUserCfgEffectiveTouchIDLoginEnabled": login,
        @"BKUserCfgEffectiveTouchIDApplePayEnabled": pay,
    };
    bklog("getProtectedConfigurationForUser(%u) -> unlock=%d ident=%d login=%d pay=%d",
          uid, [unlock intValue], [ident intValue], [login intValue], [pay intValue]);
    return cfg;
}

static int imp_setProtectedConfig(id self, SEL _cmd, NSDictionary *cfg, uint32_t uid,
                                  NSDictionary *opts, id client)
{
    if (uid == 0 || uid == 0xffffffffu)
        uid = defaultActiveUID();
    bklog("setProtectedConfigurationForUser(%u): %s", uid, [[cfg description] UTF8String]);
    os_unfair_lock_lock(&gStoreLock);
    NSMutableDictionary *rec = userRecordLocked(uid);
    NSMutableDictionary *uc = rec[@"userConfig"];
    if (cfg[@"BKUserCfgTouchIDUnlockEnabled"])
        uc[@"unlock"] = cfg[@"BKUserCfgTouchIDUnlockEnabled"];
    if (cfg[@"BKUserCfgTouchIDIdentificationEnabled"])
        uc[@"identification"] = cfg[@"BKUserCfgTouchIDIdentificationEnabled"];
    if (cfg[@"BKUserCfgTouchIDLoginEnabled"])
        uc[@"login"] = cfg[@"BKUserCfgTouchIDLoginEnabled"];
    if (cfg[@"BKUserCfgTouchIDApplePayEnabled"])
        uc[@"applePay"] = cfg[@"BKUserCfgTouchIDApplePayEnabled"];
    saveStoreLocked();
    os_unfair_lock_unlock(&gStoreLock);
    return 0;
}

static NSDictionary *imp_getSystemProtectedConfig(id self, SEL _cmd, id client)
{
    os_unfair_lock_lock(&gStoreLock);
    loadStoreLocked();
    NSDictionary *sc = [gStore[@"systemConfig"] copy];
    os_unfair_lock_unlock(&gStoreLock);

    return @{
        @"BKSysCfgTouchIDEnabled": sc[@"biometry"] ?: @1,
        @"BKSysCfgTouchIDUnlockEnabled": sc[@"unlock"] ?: @1,
        @"BKSysCfgTouchIDIdentificationEnabled": sc[@"identification"] ?: @1,
        @"BKSysCfgTouchIDLoginEnabled": sc[@"login"] ?: @1,
    };
}

static int imp_setSystemProtectedConfig(id self, SEL _cmd, NSDictionary *cfg,
                                        NSDictionary *opts, id client)
{
    bklog("setSystemProtectedConfiguration: %s", [[cfg description] UTF8String]);
    os_unfair_lock_lock(&gStoreLock);
    loadStoreLocked();
    NSMutableDictionary *sc = gStore[@"systemConfig"];
    if (cfg[@"BKSysCfgTouchIDEnabled"])
        sc[@"biometry"] = cfg[@"BKSysCfgTouchIDEnabled"];
    if (cfg[@"BKSysCfgTouchIDUnlockEnabled"])
        sc[@"unlock"] = cfg[@"BKSysCfgTouchIDUnlockEnabled"];
    if (cfg[@"BKSysCfgTouchIDIdentificationEnabled"])
        sc[@"identification"] = cfg[@"BKSysCfgTouchIDIdentificationEnabled"];
    if (cfg[@"BKSysCfgTouchIDLoginEnabled"])
        sc[@"login"] = cfg[@"BKSysCfgTouchIDLoginEnabled"];
    saveStoreLocked();
    os_unfair_lock_unlock(&gStoreLock);
    return 0;
}

static int imp_cancelWithClient(id self, SEL _cmd, id client)
{
    if (cancelActiveOp("cancelWithClient", client) && client) {
        // BKOperation::statusMessage:client: maps 0x63 (99) -> operationEndsWithReason:2
        // (BKOperationEndReasonCancelled), which BKUIFingerprintEnrollViewController requires
        // in operation:finishedWithReason: to invoke _finishEnrollmentPhaseTwo and show "Done"!
        id retainedClient = client;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            bklog("cancelWithClient: delivering statusMessage:99 (BKOperationEndReasonCancelled)");
            sendClientStatus(retainedClient, 99u);
        });
    }
    return 0;
}

static void imp_disconnectingClient(id self, SEL _cmd, id client)
{
    bklog("disconnectingClient: %s", [[client description] UTF8String]);
    cancelActiveOp("disconnectingClient", client);
    struct objc_super sup = {self, class_getSuperclass(object_getClass(self))};
    ((void (*)(struct objc_super *, SEL, id))objc_msgSendSuper)(&sup, _cmd, client);
}

static int imp_detectPresence(id self, SEL _cmd, NSDictionary *opts, id client)
{
    bklog("detectPresenceWithOptions: %s", opts ? [[opts description] UTF8String] : "nil");
    return 0;
}

static int imp_match(id self, SEL _cmd, id filter, NSDictionary *opts, id client)
{
    uint32_t uid = extractUIDFromFilterOrOptions(filter, opts);
    NSData *acmCtx = extractAcmContextFromOptions(opts);
    bklog("match START: uid=%u acmCtxLen=%lu filter=%s opts=%s",
          uid, (unsigned long)acmCtx.length,
          filter ? [[filter description] UTF8String] : "nil",
          opts ? [[opts description] UTF8String] : "nil");

    uint64_t myGen = gOpGeneration.fetch_add(1) + 1;
    gCancelRequested.store(false);
    gActiveOpOwner.store((uintptr_t)(__bridge void *)client);
    gOpRunning.store(true);

    // Resolve user keybag UUID on caller context if BiometricKitXPCServer knows it
    NSUUID *keybagUUID = nil;
    SEL kbSel = sel_registerName("getUserKeybagUUIDForUID:");
    if ([self respondsToSelector:kbSel]) {
        keybagUUID = ((id (*)(id, SEL, uint32_t))objc_msgSend)(self, kbSel, uid);
    }
    bklog("match: uid=%u keybagUUID=%s", uid, keybagUUID ? [[keybagUUID UUIDString] UTF8String] : "nil");

    BOOL isExtendEnroll = [opts[@"BKOptionMatchForExtendEnrollment"] boolValue];
    BOOL stopOnSuccess = opts[@"BKOptionMatchStopOnSuccess"]
                             ? [opts[@"BKOptionMatchStopOnSuccess"] boolValue]
                             : !isExtendEnroll;
    BOOL forUnlock = [opts[@"BKOptionMatchForUnlock"] boolValue];

    // If BKFilterIdentity is specified (e.g. Stage 2 extend-enrollment), capture its UUID
    NSString *filterIdentUUID = nil;
    if ([filter isKindOfClass:[NSDictionary class]]) {
        id fi = filter[@"BKFilterIdentity"];
        if (fi && [fi respondsToSelector:sel_registerName("uuid")]) {
            NSUUID *u = ((id (*)(id, SEL))objc_msgSend)(fi, sel_registerName("uuid"));
            if (u) filterIdentUUID = [[u UUIDString] copy];
        }
    }

    dispatch_async(gGoodixQueue, ^{
        @autoreleasepool {
            OpRunningGuard guard{myGen};
            if (gOpGeneration.load() != myGen || gCancelRequested.load()) {
                bklog("match(gen=%llu): cancelled before start", (unsigned long long)myGen);
                return;
            }

            GoodixOpCtx ctx = {myGen, client, 0, false};
            struct piano_goodix_options gopts;
            memset(&gopts, 0, sizeof(gopts));
            gopts.timeout_seconds = isExtendEnroll ? 60 : 30;
            gopts.should_cancel = opShouldCancel;
            gopts.progress = opProgressCallback;
            gopts.context = &ctx;

            int maxIterations = stopOnSuccess ? 5 : 40;
            int extendUpdates = 0;

            for (int attempt = 1; attempt <= maxIterations; attempt++) {
                if (opShouldCancel(&ctx)) {
                    bklog("match(gen=%llu): ended due to cancel", (unsigned long long)myGen);
                    return;
                }
                unsigned int matchedFinger = 0;
                int rc = piano_goodix_verify(uid, 0, &matchedFinger, &gopts);
                bklog("match(gen=%llu) attempt=%d (stopOnSuccess=%d extend=%d): piano_goodix_verify rc=%d finger=%u",
                      (unsigned long long)myGen, attempt, stopOnSuccess, isExtendEnroll, rc, matchedFinger);

                if (opShouldCancel(&ctx) || rc == -ECANCELED) {
                    bklog("match(gen=%llu): ended due to cancel", (unsigned long long)myGen);
                    return;
                }

                if (rc != 0 || matchedFinger == 0) {
                    if (rc == -ETIMEDOUT) {
                        bklog("match(gen=%llu): timed out", (unsigned long long)myGen);
                        sendClientStatus(client, 51);
                        return;
                    }
                    // Non-match: inform client and allow retry
                    @try {
                        SEL mrSel = sel_registerName("matchResult:details:");
                        if ([client respondsToSelector:mrSel]) {
                            NSDictionary *noMatchDetails = @{
                                @"BKMatchDetailNoMatchReason": @1,
                                @"BKMatchDetailLockoutState": @(0x208),
                            };
                            ((void (*)(id, SEL, id, id))objc_msgSend)(client, mrSel, nil, noMatchDetails);
                        }
                    } @catch (NSException *ex) {
                        bklog("noMatch exception: %s", [[ex description] UTF8String]);
                    }
                    if (gFingerOn.exchange(false))
                        sendClientStatus(client, 64);  // BKStatusFingerOff
                    usleep(200000);
                    continue;
                }

                // Look up (or sync) the matched identity
                NSDictionary *foundEntry = nil;
                os_unfair_lock_lock(&gStoreLock);
                NSMutableDictionary *rec = userRecordLocked(uid);
                for (NSDictionary *d in rec[@"identities"]) {
                    if ([d[@"finger"] unsignedIntValue] == matchedFinger) {
                        foundEntry = [d copy];
                        break;
                    }
                }
                os_unfair_lock_unlock(&gStoreLock);

                if (!foundEntry) {
                    syncUserTemplates(uid);
                    os_unfair_lock_lock(&gStoreLock);
                    rec = userRecordLocked(uid);
                    for (NSDictionary *d in rec[@"identities"]) {
                        if ([d[@"finger"] unsignedIntValue] == matchedFinger) {
                            foundEntry = [d copy];
                            break;
                        }
                    }
                    os_unfair_lock_unlock(&gStoreLock);
                }

                id bkIdent = foundEntry ? makeBKIdentity(uid, foundEntry) : nil;
                if (!bkIdent) {
                    bklog("match(gen=%llu): could not construct BiometricKitIdentity", (unsigned long long)myGen);
                    if (stopOnSuccess) return;
                    continue;
                }

                // Enforce BKFilterIdentity (e.g. Stage 2 extend-enroll must match the finger being enrolled)
                if (filterIdentUUID && ![filterIdentUUID isEqualToString:foundEntry[@"uuid"]]) {
                    bklog("match(gen=%llu): matched finger=%u uuid=%s != filter uuid=%s -> delivering non-match",
                          (unsigned long long)myGen, matchedFinger,
                          [foundEntry[@"uuid"] UTF8String], [filterIdentUUID UTF8String]);
                    @try {
                        SEL mrSel = sel_registerName("matchResult:details:");
                        if ([client respondsToSelector:mrSel]) {
                            NSDictionary *noMatchDetails = @{
                                @"BKMatchDetailNoMatchReason": @1,
                                @"BKMatchDetailLockoutState": @(0x208),
                            };
                            ((void (*)(id, SEL, id, id))objc_msgSend)(client, mrSel, nil, noMatchDetails);
                        }
                    } @catch (NSException *ex) {
                        bklog("filterMismatch exception: %s", [[ex description] UTF8String]);
                    }
                    if (gFingerOn.exchange(false))
                        sendClientStatus(client, 64);
                    usleep(200000);
                    continue;
                }

                BOOL credAdded = NO;
                if (!isExtendEnroll) {
                    // Inject kACMCredentialTypeBiometryMatched into AppleCredentialManager!
                    NSUUID *catUUID = catacombUUIDForUser(uid);
                    NSData *dbHash = databaseHashForUser(uid);
                    NSUUID *identUUID = ((id (*)(id, SEL))objc_msgSend)(bkIdent, sel_registerName("uuid"));

                    struct PianoFpAcmMatchReq areq;
                    memset(&areq, 0, sizeof(areq));
                    if (acmCtx && acmCtx.length == 16) {
                        memcpy(areq.acm_handle, acmCtx.bytes, 16);
                        areq.scope = 1;  // context scope
                    } else {
                        areq.scope = 2;  // global scope
                    }
                    if (keybagUUID) {
                        [keybagUUID getUUIDBytes:areq.keybag_uuid];
                    } else {
                        [catUUID getUUIDBytes:areq.keybag_uuid];
                    }
                    [catUUID getUUIDBytes:areq.catacomb_uuid];
                    if (dbHash.length == 32)
                        memcpy(areq.db_hash, dbHash.bytes, 32);
                    [identUUID getUUIDBytes:areq.template_uuid];
                    [identUUID getUUIDBytes:areq.identity_uuid];
                    areq.flags = 0x4u;  // Touch ID
                    if (forUnlock)
                        areq.unlock_uid = uid;

                    kern_return_t acmKr = acmInjectBiometryMatch(&areq);
                    credAdded = (acmKr == KERN_SUCCESS);
                } else {
                    extendUpdates++;
                    ((void (*)(id, SEL, int64_t))objc_msgSend)(
                        bkIdent, sel_registerName("setUpdateCount:"), (int64_t)extendUpdates);
                }

                // BKMatchDetailLockoutState=0x208 -> BKMatchResultInfo.lockoutState=1 (Unlocked),
                // preventing TouchIDLockoutError="Unknown lockout state" in loginwindow!
                NSDictionary *details = @{
                    @"BKMatchDetailUnlocked": @YES,
                    @"BKMatchDetailCredentialAdded": @(credAdded),
                    @"BKMatchDetailLockoutState": @(0x208),
                };

                // Stage 1 already captured 26 full Goodix samples; in Stage 2 (extend-enroll),
                // advance 3/6 per real verified tap so Stage 2 finishes smoothly in 2 taps.
                int repeatDeliver = isExtendEnroll ? 3 : 1;
                for (int r = 0; r < repeatDeliver; r++) {
                    if (r > 0) {
                        usleep(120000);
                        if (opShouldCancel(&ctx))
                            return;
                        extendUpdates++;
                        ((void (*)(id, SEL, int64_t))objc_msgSend)(
                            bkIdent, sel_registerName("setUpdateCount:"), (int64_t)extendUpdates);
                    }
                    bklog("match(gen=%llu): DELIVERING matchResult identity='%s' finger=%u credAdded=%d extend=%d(%d)",
                          (unsigned long long)myGen,
                          [foundEntry[@"name"] UTF8String], matchedFinger, credAdded,
                          isExtendEnroll, extendUpdates);
                    @try {
                        SEL mrSel = sel_registerName("matchResult:details:");
                        if ([client respondsToSelector:mrSel]) {
                            ((void (*)(id, SEL, id, id))objc_msgSend)(client, mrSel, bkIdent, details);
                        }
                    } @catch (NSException *ex) {
                        bklog("matchResult exception: %s", [[ex description] UTF8String]);
                    }
                }

                if (stopOnSuccess) {
                    return;
                }
                // Reset finger-presence state and keep capturing outer edges until System Settings cancels
                if (gFingerOn.exchange(false))
                    sendClientStatus(client, 64);  // BKStatusFingerOff
                usleep(250000);
            }

            if (!opShouldCancel(&ctx) && stopOnSuccess) {
                bklog("match(gen=%llu): failed / exhausted attempts", (unsigned long long)myGen);
                sendClientStatus(client, 51);
            }
        }
    });

    return 0;
}

static int imp_enroll(id self, SEL _cmd, int type, uint32_t uid, NSDictionary *opts, id client)
{
    if (uid == 0 || uid == 0xffffffffu)
        uid = defaultActiveUID();
    bklog("enroll START: type=%d uid=%u opts=%s",
          type, uid, opts ? [[opts description] UTF8String] : "nil");

    // Pick an available finger slot
    unsigned int slot = 0;
    os_unfair_lock_lock(&gStoreLock);
    NSMutableDictionary *rec = userRecordLocked(uid);
    NSArray *idents = rec[@"identities"];
    if ((int)idents.count >= kMaxTemplatesPerUser) {
        os_unfair_lock_unlock(&gStoreLock);
        bklog("enroll: max templates (%d) reached for uid=%u", kMaxTemplatesPerUser, uid);
        return -ENOSPC;
    }
    NSMutableSet<NSNumber *> *usedFingers = [NSMutableSet set];
    for (NSDictionary *d in idents) {
        if (d[@"finger"])
            [usedFingers addObject:d[@"finger"]];
    }
    for (int i = 0; i < 10; i++) {
        if (![usedFingers containsObject:@(kFingerOrder[i])]) {
            slot = kFingerOrder[i];
            break;
        }
    }
    os_unfair_lock_unlock(&gStoreLock);

    if (slot == 0)
        return -ENOSPC;

    uint64_t myGen = gOpGeneration.fetch_add(1) + 1;
    gCancelRequested.store(false);
    gActiveOpOwner.store((uintptr_t)(__bridge void *)client);
    gOpRunning.store(true);

    dispatch_async(gGoodixQueue, ^{
        @autoreleasepool {
            OpRunningGuard guard{myGen};
            if (gOpGeneration.load() != myGen || gCancelRequested.load())
                return;

            GoodixOpCtx ctx = {myGen, client, 0, true};
            struct piano_goodix_options gopts;
            memset(&gopts, 0, sizeof(gopts));
            gopts.timeout_seconds = 120;
            gopts.should_cancel = opShouldCancel;
            gopts.progress = opProgressCallback;
            gopts.context = &ctx;

            bklog("enroll(gen=%llu): running piano_goodix_enroll(uid=%u, slot=%u)",
                  (unsigned long long)myGen, uid, slot);
            int rc = piano_goodix_enroll(uid, slot, &gopts);
            bklog("enroll(gen=%llu): piano_goodix_enroll rc=%d", (unsigned long long)myGen, rc);

            if (opShouldCancel(&ctx))
                return;

            if (rc != 0) {
                SEL erSel = sel_registerName("enrollResult:details:");
                if ([client respondsToSelector:erSel])
                    ((void (*)(id, SEL, id, id))objc_msgSend)(client, erSel, nil, @{});
                return;
            }

            // Persist new identity
            NSMutableDictionary *newEntry = nil;
            os_unfair_lock_lock(&gStoreLock);
            NSMutableDictionary *urec = userRecordLocked(uid);
            NSMutableArray *list = urec[@"identities"];
            newEntry = [@{
                @"finger": @(slot),
                @"uuid": [[NSUUID UUID] UUIDString],
                @"name": nextFingerNameLocked(list),
                @"creationTime": @([[NSDate date] timeIntervalSince1970]),
            } mutableCopy];
            [list addObject:newEntry];
            saveStoreLocked();
            os_unfair_lock_unlock(&gStoreLock);

            // Send 100% Touch ID progress via statusMessage:(100 + 255 = 355)
            // BKEnrollOperation computes ((355 - 100) * 100) / 255 == 100%
            sendClientStatus(client, 355u);

            id bkIdent = makeBKIdentity(uid, newEntry);
            bklog("enroll(gen=%llu): DELIVERING enrollResult '%s' slot=%u uuid=%s",
                  (unsigned long long)myGen,
                  [newEntry[@"name"] UTF8String], slot, [newEntry[@"uuid"] UTF8String]);

            if (gOpGeneration.load() == myGen) {
                gOpRunning.store(false);
                gActiveOpOwner.store(0);
            }
            @try {
                SEL erSel = sel_registerName("enrollResult:details:");
                if ([client respondsToSelector:erSel]) {
                    ((void (*)(id, SEL, id, id))objc_msgSend)(client, erSel, bkIdent, @{});
                } else {
                    SEL er1 = sel_registerName("enrollResult:");
                    if ([client respondsToSelector:er1])
                        ((void (*)(id, SEL, id))objc_msgSend)(client, er1, bkIdent);
                }
            } @catch (NSException *ex) {
                bklog("enrollResult exception: %s", [[ex description] UTF8String]);
            }
            notify_post("com.apple.BiometricKit.enrollmentChanged");
        }
    });

    return 0;
}

static int imp_removeIdentity(id self, SEL _cmd, id ident, NSDictionary *opts, id client)
{
    NSUUID *uuid = ident ? ((id (*)(id, SEL))objc_msgSend)(ident, sel_registerName("uuid")) : nil;
    uint32_t uid = ident ? ((uint32_t (*)(id, SEL))objc_msgSend)(ident, sel_registerName("userID")) : defaultActiveUID();
    if (uid == 0 || uid == 0xffffffffu)
        uid = defaultActiveUID();
    NSString *target = [uuid UUIDString];
    bklog("removeIdentity: uid=%u uuid=%s", uid, target ? [target UTF8String] : "nil");

    unsigned int fingerToDelete = 0;
    os_unfair_lock_lock(&gStoreLock);
    NSMutableDictionary *rec = userRecordLocked(uid);
    NSMutableArray *list = rec[@"identities"];
    NSUInteger idxToRemove = NSNotFound;
    for (NSUInteger i = 0; i < list.count; i++) {
        if ([list[i][@"uuid"] isEqualToString:target]) {
            fingerToDelete = [list[i][@"finger"] unsignedIntValue];
            idxToRemove = i;
            break;
        }
    }
    if (idxToRemove != NSNotFound) {
        [list removeObjectAtIndex:idxToRemove];
        saveStoreLocked();
    }
    os_unfair_lock_unlock(&gStoreLock);

    if (fingerToDelete != 0) {
        dispatch_sync(gGoodixQueue, ^{
            int rc = piano_goodix_delete(uid, fingerToDelete);
            bklog("removeIdentity: piano_goodix_delete(uid=%u, finger=%u) rc=%d", uid, fingerToDelete, rc);
        });
        notify_post("com.apple.BiometricKit.enrollmentChanged");
    }
    return 0;
}

static int imp_removeAllIdentities(id self, SEL _cmd, uint32_t uid, NSDictionary *opts, id client)
{
    if (uid == 0 || uid == 0xffffffffu)
        uid = defaultActiveUID();
    bklog("removeAllIdentitiesForUser(%u)", uid);
    NSMutableArray<NSNumber *> *toDelete = [NSMutableArray array];
    os_unfair_lock_lock(&gStoreLock);
    NSMutableDictionary *rec = userRecordLocked(uid);
    for (NSDictionary *d in rec[@"identities"]) {
        if (d[@"finger"])
            [toDelete addObject:d[@"finger"]];
    }
    [rec[@"identities"] removeAllObjects];
    saveStoreLocked();
    os_unfair_lock_unlock(&gStoreLock);

    dispatch_sync(gGoodixQueue, ^{
        for (NSNumber *f in toDelete) {
            int rc = piano_goodix_delete(uid, [f unsignedIntValue]);
            bklog("removeAllIdentities: delete finger=%u rc=%d", [f unsignedIntValue], rc);
        }
    });
    notify_post("com.apple.BiometricKit.enrollmentChanged");
    return 0;
}

static int imp_updateIdentity(id self, SEL _cmd, id ident, NSDictionary *opts, id client)
{
    if (!ident)
        return -EINVAL;
    NSUUID *uuid = ((id (*)(id, SEL))objc_msgSend)(ident, sel_registerName("uuid"));
    NSString *newName = ((id (*)(id, SEL))objc_msgSend)(ident, sel_registerName("name"));
    uint32_t uid = ((uint32_t (*)(id, SEL))objc_msgSend)(ident, sel_registerName("userID"));
    if (uid == 0 || uid == 0xffffffffu)
        uid = defaultActiveUID();
    bklog("updateIdentity: uid=%u uuid=%s newName='%s'",
          uid, [[uuid UUIDString] UTF8String], newName ? [newName UTF8String] : "");

    os_unfair_lock_lock(&gStoreLock);
    NSMutableDictionary *rec = userRecordLocked(uid);
    for (NSMutableDictionary *d in rec[@"identities"]) {
        if ([d[@"uuid"] isEqualToString:[uuid UUIDString]]) {
            if (newName)
                d[@"name"] = [newName copy];
            saveStoreLocked();
            break;
        }
    }
    os_unfair_lock_unlock(&gStoreLock);
    return 0;
}

// ---- Dynamic Subclass Registration ----

static void addMethod(Class cls, const char *selName, IMP imp, const char *types)
{
    SEL s = sel_registerName(selName);
    if (!class_addMethod(cls, s, imp, types)) {
        bklog("WARNING: class_addMethod failed for %s", selName);
    }
}

static Class createPianoServerClass(void)
{
    Class superCls = objc_getClass("BiometricKitXPCServer");
    if (!superCls) {
        bklog("FATAL: BiometricKitXPCServer class not found!");
        return Nil;
    }
    Class cls = objc_allocateClassPair(superCls, "PianoBiometricKitXPCServer", 0);
    if (!cls) {
        bklog("FATAL: objc_allocateClassPair failed!");
        return Nil;
    }

    // Init-time Mesa / SEP / catacomb bypasses so [super init] never touches absent SEP hardware
    addMethod(cls, "serviceConnect", (IMP)imp_serviceConnect, "I16@0:8");
    addMethod(cls, "loadCatacomb", (IMP)imp_retZeroInt, "i16@0:8");
    addMethod(cls, "loadCatacombAfterFirstUnlock", (IMP)imp_retZeroInt, "i16@0:8");
    addMethod(cls, "loadCatacombForUser:", (IMP)imp_retZeroIntU32, "i20@0:8I16");
    addMethod(cls, "loadCatacombForComponent:", (IMP)imp_retZeroInt1, "i24@0:8@16");
    addMethod(cls, "readCatacombState", (IMP)imp_retZeroInt, "i16@0:8");
    addMethod(cls, "restoreAndSyncTemplates", (IMP)imp_retZeroInt, "i16@0:8");
    addMethod(cls, "loadBioLockoutRecord", (IMP)imp_retZeroInt, "i16@0:8");
    addMethod(cls, "saveBioLockoutRecord", (IMP)imp_retZeroInt, "i16@0:8");
    addMethod(cls, "saveCatacomb", (IMP)imp_retZeroInt, "i16@0:8");
    addMethod(cls, "saveCatacombForComponents:", (IMP)imp_retZeroInt1, "i24@0:8@16");
    addMethod(cls, "saveCatacombForIdentity:", (IMP)imp_retZeroInt1, "i24@0:8@16");
    addMethod(cls, "cacheCatacombInfo", (IMP)imp_retZeroInt, "i16@0:8");
    addMethod(cls, "cacheAccessories", (IMP)imp_retZeroInt, "i16@0:8");
    addMethod(cls, "deleteUnusedCatacombFiles", (IMP)imp_noopVoid, "v16@0:8");
    addMethod(cls, "validateUsersKeybagUUIDs", (IMP)imp_noopVoid, "v16@0:8");
    addMethod(cls, "setAppleMesaSEPLoggingLevel", (IMP)imp_retZeroInt, "i16@0:8");
    addMethod(cls, "initAutoBugCapture", (IMP)imp_retZeroInt, "i16@0:8");
    addMethod(cls, "isCatacombAccessible", (IMP)imp_retYES, "B16@0:8");
    addMethod(cls, "isClassCFileAccessible", (IMP)imp_retYES, "B16@0:8");
    addMethod(cls, "templatesExistAtBoot", (IMP)imp_templatesExistAtBoot, "B16@0:8");
    addMethod(cls, "templatesAtBoot", (IMP)imp_templatesExistAtBoot, "B16@0:8");

    // XPC listener & client lifecycle
    addMethod(cls, "listener:shouldAcceptNewConnection:", (IMP)imp_listenerShouldAccept, "B32@0:8@16@24");
    addMethod(cls, "disconnectingClient:", (IMP)imp_disconnectingClient, "v24@0:8@16");

    // Identity queries & database UUID/hash
    addMethod(cls, "identities:withClient:", (IMP)imp_identities, "@32@0:8@16@24");
    addMethod(cls, "getIdentityFromUUID:withClient:", (IMP)imp_getIdentityFromUUID, "@32@0:8@16@24");
    addMethod(cls, "getIdentitiesDatabaseUUIDForUser:withClient:", (IMP)imp_getIdentitiesDatabaseUUID, "@28@0:8I16@20");
    addMethod(cls, "getIdentitiesDatabaseHashForUser:withClient:", (IMP)imp_getIdentitiesDatabaseHash, "@28@0:8I16@20");
    addMethod(cls, "getMaxIdentityCount:withClient:", (IMP)imp_getMaxIdentityCount, "q28@0:8i16@20");
    addMethod(cls, "getFreeIdentityCount:forUser:withClient:", (IMP)imp_getFreeIdentityCount, "q32@0:8i16I20@24");
    addMethod(cls, "getFreeIdentityCount:forUser:accessoryGroup:client:", (IMP)imp_getFreeIdentityCountAccessory, "i44@0:8^Q16I24@28@36");

    // Availability, lockout, device & sensor state
    addMethod(cls, "getBiometryAvailability:forUser:withClient:", (IMP)imp_getBiometryAvailability, "i36@0:8^q16I24@28");
    addMethod(cls, "getBioLockoutState:forUser:withClient:", (IMP)imp_getBioLockoutState, "i36@0:8^q16I24@28");
    addMethod(cls, "getDeviceStateWithClient:", (IMP)imp_getDeviceState, "q24@0:8@16");
    addMethod(cls, "getDeviceHardwareState:withClient:", (IMP)imp_getDeviceHardwareState, "i32@0:8^I16@24");
    addMethod(cls, "getProvisioningStateWithClient:", (IMP)imp_getProvisioningState, "q24@0:8@16");
    addMethod(cls, "getSensorCalibrationStatusWithClient:", (IMP)imp_getSensorCalibrationStatus, "q24@0:8@16");
    addMethod(cls, "getSensorInfoWithClient:", (IMP)imp_getSensorInfo, "@24@0:8@16");
    addMethod(cls, "getDeviceProperties:withClient:", (IMP)imp_getDeviceProperties, "i32@0:8^@16@24");
    addMethod(cls, "listAccessories:client:", (IMP)imp_listAccessories, "i32@0:8^@16@24");
    addMethod(cls, "accessories", (IMP)imp_accessorySet, "@16@0:8");
    addMethod(cls, "connectedAccessories", (IMP)imp_accessorySet, "@16@0:8");
    addMethod(cls, "pairedAccessories", (IMP)imp_accessorySet, "@16@0:8");
    addMethod(cls, "isFingerOnWithClient:", (IMP)imp_isFingerOn, "B24@0:8@16");
    addMethod(cls, "isXARTAvailableWithClient:", (IMP)imp_retNOClient, "B24@0:8@16");

    // Protected configuration
    addMethod(cls, "getProtectedConfigurationForUser:withClient:", (IMP)imp_getProtectedConfig, "@28@0:8I16@20");
    addMethod(cls, "setProtectedConfiguration:forUser:withOptions:withClient:", (IMP)imp_setProtectedConfig, "i44@0:8@16I24@28@36");
    addMethod(cls, "getSystemProtectedConfigurationWithClient:", (IMP)imp_getSystemProtectedConfig, "@24@0:8@16");
    addMethod(cls, "setSystemProtectedConfiguration:withOptions:withClient:", (IMP)imp_setSystemProtectedConfig, "i40@0:8@16@24@32");

    // Core biometric operations
    addMethod(cls, "match:withOptions:withClient:", (IMP)imp_match, "i40@0:8@16@24@32");
    addMethod(cls, "enroll:forUser:withOptions:withClient:", (IMP)imp_enroll, "i40@0:8i16I20@24@32");
    addMethod(cls, "detectPresenceWithOptions:withClient:", (IMP)imp_detectPresence, "i32@0:8@16@24");
    addMethod(cls, "removeIdentity:withOptions:withClient:", (IMP)imp_removeIdentity, "i40@0:8@16@24@32");
    addMethod(cls, "removeAllIdentitiesForUser:withOptions:withClient:", (IMP)imp_removeAllIdentities, "i36@0:8I16@20@28");
    addMethod(cls, "updateIdentity:withOptions:withClient:", (IMP)imp_updateIdentity, "i40@0:8@16@24@32");
    addMethod(cls, "cancelWithClient:", (IMP)imp_cancelWithClient, "i24@0:8@16");

    objc_registerClassPair(cls);
    return cls;
}

static void handleSignal(int sig)
{
    bklog("received signal %d, exiting cleanly", sig);
    cancelActiveOp("signal", nil);
    _exit(0);
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        signal(SIGINT, handleSignal);
        signal(SIGTERM, handleSignal);
        signal(SIGPIPE, SIG_IGN);

        bklog("=== piano-biometrickitd starting (pid=%d uid=%u) ===", getpid(), getuid());

        gGoodixQueue = dispatch_queue_create("com.unixnu.piano-biometrickitd.goodix",
                                             DISPATCH_QUEUE_SERIAL);

        // 1. Register built-in Touch ID with AppleCredentialManager (acm_fastsim=1)
        acmSetBiometry(1 /* Touch ID */, 1 /* Touch ID available */);

        // 2. Sync existing TrustZone templates for default console user (501)
        syncUserTemplates(501);

        // 3. Load Apple BiometricKit & BiometricSupport private frameworks
        void *hBK = dlopen("/System/Library/PrivateFrameworks/BiometricKit.framework/BiometricKit", RTLD_NOW);
        void *hBS = dlopen("/System/Library/PrivateFrameworks/BiometricSupport.framework/BiometricSupport", RTLD_NOW);
        if (!hBK || !hBS) {
            bklog("FATAL: dlopen failed: BK=%p BS=%p err=%s", hBK, hBS, dlerror());
            return 1;
        }

        // 4. Instantiate PianoBiometricKitXPCServer
        Class serverCls = createPianoServerClass();
        if (!serverCls)
            return 1;

        id server = [[serverCls alloc] init];
        if (!server) {
            bklog("FATAL: [[PianoBiometricKitXPCServer alloc] init] returned nil!");
            return 1;
        }
        bklog("PianoBiometricKitXPCServer initialized: %s", [[server description] UTF8String]);

        // 5. Claim Mach service com.apple.biometrickitd and serve XPC requests
        NSXPCListener *listener = [[NSXPCListener alloc] initWithMachServiceName:@"com.apple.biometrickitd"];
        listener.delegate = server;
        [listener resume];
        bklog("Listening on Mach service com.apple.biometrickitd (ready for Touch ID!)");

        [[NSRunLoop mainRunLoop] run];
    }
    return 0;
}
