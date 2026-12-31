// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// One run of piano-pen-pair, from the radio to the driver. It is driven by a timer and CoreBluetooth's callbacks, all on the main thread;
// it opens no window, runs no loop and never waits. Every phase has a limit, so every run ends.
// The pairing agent of CoreBluetooth is not public. Which calls pair a pen on macOS 27.3 was learnt from AloneAtWar/ShengPenDock,
// src/sheng-pen-dock.m (BSD-2-Clause-Patent, Copyright (c) 2026 AloneAtWar / ShengPenDock contributors; NOTICE.md).
#pragma once
#import <CoreBluetooth/CoreBluetooth.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include "PenLog.h"
#include "PenPair.h"

typedef enum { kStatus, kScan, kPair, kSystem } Verb;

typedef struct {
    NSTimeInterval radio, permission, ask, scanAgain, connect;
    NSTimeInterval agent;       // for any word of the pairing agent; without one macOS may be asking the user itself
    NSTimeInterval pairing;     // for the rest once it answered, longer than bluetoothd's own 30 s; and for the user to answer macOS
    NSTimeInterval reread, quiet, slowRead;
    NSTimeInterval hid, handover, driver, pause;
} PenTimes;

static PenTimes times = {
    .radio = 20, .permission = 120, .ask = 300, .scanAgain = 30, .connect = 15, .agent = 40, .pairing = 60,
    .reread = 5, .quiet = 10, .slowRead = 2, .hid = 45, .handover = 15, .driver = 10, .pause = 2,
};

static NSTimeInterval uptime(void) { return NSProcessInfo.processInfo.systemUptime; }

// ---- CoreBluetooth's private part ----

// SHAPE: the first letters of the return type and of every argument, self and _cmd included.
static bool shaped(Class class, NSString *selector, const char *shape) {
    const Method method = class_getInstanceMethod(class, NSSelectorFromString(selector));
    if (!method || method_getNumberOfArguments(method) + 1 != strlen(shape)) return false;
    char type[64];
    method_getReturnType(method, type, sizeof type);
    if (type[0] != shape[0]) return false;
    for (unsigned i = 0; shape[i + 1]; ++i) {
        method_getArgumentType(method, i, type, sizeof type);
        if (type[0] != shape[i + 1]) return false;
    }
    return true;
}

// Looks at the classes only: asking a central manager for its agent registers one with bluetoothd.
static bool agentUsable(CBCentralManager *central) {
    Class class = penAgentClass();
    return class && shaped(object_getClass(central), @"sharedPairingAgent", "@@:") && shaped(class, @"setDelegate:", "v@:@") &&
           shaped(class, @"pairPeer:", "v@:@") && shaped(class, @"isPeerPaired:", "B@:@") &&
           shaped(class, @"respondToPairingRequest:type:accept:data:", "v@:@qB@");
}

static void agentSend(id agent, NSString *selector, id argument) {
    ((void (*)(id, SEL, id))objc_msgSend)(agent, NSSelectorFromString(selector), argument);
}

// The peripheral's public address, which CoreBluetooth gives as six octets or as text, or not at all.
static bool addressOf(CBCentralManager *central, CBPeripheral *peripheral, uint8_t out[6]) {
    if (!shaped(object_getClass(central), @"retrieveAddressForPeripheral:", "@@:@")) return false;
    id raw = ((id (*)(id, SEL, id))objc_msgSend)(central, NSSelectorFromString(@"retrieveAddressForPeripheral:"), peripheral);
    if ([raw isKindOfClass:NSString.class]) return penAddress(((NSString *)raw).UTF8String, out);
    if (![raw isKindOfClass:NSData.class] || ((NSData *)raw).length != 6) return false;
    memcpy(out, ((NSData *)raw).bytes, 6);
    return true;
}

@interface PenRun : NSObject <CBCentralManagerDelegate, CBPeripheralDelegate>
@property (nonatomic, readonly) Verb verb;
@property (nonatomic, readonly) PenPhase phase;
@property (nonatomic, readonly) PenStages stages;
@property (nonatomic, readonly) PenEnd result;          // once phase is kPhaseEnd
@property (nonatomic, readonly) unsigned attempts;
@property (nonatomic, copy) void (^changed)(void);      // four times a second and at every change
- (instancetype)initWithVerb:(Verb)verb seconds:(NSTimeInterval)seconds;
- (void)start;          // and again after an end
- (void)confirm;        // the user's yes to kPhaseAsk
- (void)cancel;
- (NSTimeInterval)remaining;
@end

@implementation PenRun {
    NSTimeInterval seconds, due, resume, hidSince, phaseSince;
    CBCentralManager *central;
    CBPeripheral *peer;
    id agent;
    PenWay way;
    bool consented, scanning, handed, named, reminded;
    uint8_t charger[6];
    unsigned long reports, addressed;
    NSString *dockPhase;
    NSMutableSet<NSUUID *> *heard;
    NSMutableSet<NSString *> *pictures;
    NSMutableSet<NSNumber *> *hids;
    NSTimer *clock;
    // the public way
    NSUInteger openServices, rereads;
    NSTimeInterval news, rereadAt, currentSince;
    CBCharacteristic *current;                          // the one read that is out
    NSMutableArray<CBCharacteristic *> *waiting, *locked;
    bool held;                                          // a value came late, as when macOS asks the user first
}

- (instancetype)initWithVerb:(Verb)v seconds:(NSTimeInterval)s {
    if (!(self = [super init])) return nil;
    _verb = v;
    seconds = s;
    _phase = kPhaseEnd;
    return self;
}

- (NSTimeInterval)remaining { return MAX(0, due - uptime()); }

- (void)tell {
    if (self.changed) self.changed();
}

- (void)enter:(PenPhase)next limit:(NSTimeInterval)limit {
    _phase = next;
    phaseSince = uptime();
    due = phaseSince + limit;
    say(@"phase: %s limit=%.0f attempt=%u way=%s", penPhaseName(next), limit, _attempts, way == kWayAgent ? "agent" : "public");
    [self tell];
}

// ---- the beginning and the end ----

- (void)start {
    if (_phase != kPhaseEnd) return;
    _stages = (PenStages){0};
    _attempts = 0;
    consented = scanning = handed = named = reminded = false;
    reports = addressed = 0;
    hidSince = resume = 0;
    dockPhase = nil;
    heard = [NSMutableSet set];
    pictures = [NSMutableSet set];
    hids = [NSMutableSet set];
    way = _verb == kPair ? kWayAgent : kWayPublic;
    const CBManagerAuthorization allowed = penAuthorization();
    say(@"start: verb=%d seconds=%.0f authorization=%ld", _verb, seconds, (long)allowed);
    const bool undecided = allowed == CBManagerAuthorizationNotDetermined;
    [self enter:kPhaseRadio limit:undecided ? times.permission : times.radio];
    if (allowed == CBManagerAuthorizationDenied || allowed == CBManagerAuthorizationRestricted || (undecided && !penCanAsk())) {
        if (undecided) say(@"radio: not decided for this program; open PianoPenPair.app instead (README.md)");
        [self end:kEndDenied];
        return;
    }
    // In the common modes: the clock goes on while the window is dragged or a menu is open.
    clock = [NSTimer timerWithTimeInterval:0.25 target:self selector:@selector(tick) userInfo:nil repeats:YES];
    [NSRunLoop.mainRunLoop addTimer:clock forMode:NSRunLoopCommonModes];
    central = penCentral(self);
    if (way == kWayAgent && !agentUsable(central)) {
        say(@"pairing: no agent of the known shape");
        way = kWayPublic;
    }
}

- (void)letGo {
    if (agent) agentSend(agent, @"setDelegate:", nil);
    agent = nil;
    if (central.state == CBManagerStatePoweredOn) {
        if (scanning) [central stopScan];
        // With a HID device the link is macOS's own.
        if (peer && !_stages.hid) [central cancelPeripheralConnection:peer];
    }
    scanning = false;
    peer.delegate = nil;
    peer = nil;
    central.delegate = nil;
    central = nil;
}

- (void)end:(PenEnd)end {
    if (_phase == kPhaseEnd) return;
    [clock invalidate];
    clock = nil;
    const PenPhase last = _phase;
    [self letGo];
    _result = end;
    const PenResult r = penResult(end);
    say(@"heard: reports=%lu devices=%lu with_address=%lu", reports, (unsigned long)heard.count, addressed);
    sayRadio();
    say(@"stages: dock=%d found=%d connected=%d paired=%d hid=%d reports=%d missing=%s", _stages.dock, _stages.found, _stages.connected,
        _stages.paired, _stages.hid, _stages.reports, penStage(_stages));
    say(@"end: result=%s code=%d in_phase=%s after=%.1f next: %s", r.name, r.code, penPhaseName(last), uptime() - phaseSince, r.text.en);
    _phase = kPhaseEnd;
    [self tell];
}

- (void)cancel { [self end:kEndCancelled]; }

- (void)confirm {
    if (_phase != kPhaseAsk) return;
    say(@"user: agreed to the pen on the charger");
    consented = true;
    [self look:seconds];
}

// ---- the clock ----

- (void)tick {
    if (_phase == kPhaseEnd) return;
    const NSTimeInterval now = uptime();
    [self readDock];
    _stages.hid = penHid(hids);
    _stages.reports = penTaken();
    if (_verb != kScan) {
        if (_stages.reports) {
            [self end:kEndDone];
            return;
        }
        if (!_stages.hid) hidSince = 0;
        else if (!hidSince) hidSince = now;
        else if (now - hidSince > times.driver) {
            [self end:kEndDriver];
            return;
        }
    }
    switch (_phase) {
    case kPhaseRadio:
        if (central.state == CBManagerStatePoweredOn) [self ready];
        else if (now > due) [self end:penAuthorization() == CBManagerAuthorizationNotDetermined ? kEndDenied : kEndRadio];
        break;
    case kPhaseDock:
        if (_stages.dock) [self ready];
        else if (now > due) [self end:kEndNoDock];
        break;
    case kPhaseAsk:
        if (now > due) [self end:kEndDeclined];
        break;
    case kPhaseScan:
        if (now > due) {
            const bool seen = _verb == kScan && _stages.found;
            [self end:seen ? kEndSeen : !_stages.dock ? kEndNoDock : named ? kEndNoAddress : kEndNoPen];
        } else if (!scanning && now >= resume) [self scan];
        else if (!reminded && !_stages.found && now - phaseSince > 10) {
            reminded = true;
            say(@"scan: nothing of the pen yet; lift it and put it back");
        }
        break;
    case kPhaseConnect:
        if (now > due) [self trouble:kLost error:nil what:@"connection: no answer"];
        break;
    case kPhasePair:
        if (now > due) [self trouble:kSilent error:nil what:@"pairing: no answer"];
        else if (way == kWayPublic) [self readAgain:now];
        break;
    case kPhaseHid:
        if (now > due) [self end:kEndHid];
        else if (!handed && !_stages.hid && now - phaseSince > times.handover) {
            // The bond is bluetoothd's; it takes the pen's next connection by itself.
            handed = true;
            say(@"hid: none yet, this program lets go of the link");
            if (peer) [central cancelPeripheralConnection:peer];
        }
        break;
    case kPhaseEnd:
        break;
    }
    [self tell];
}

- (void)readDock {
    NSString *state = nil;
    const Dock dock = readDock(&state);
    if (state && ![state isEqualToString:dockPhase]) {
        dockPhase = state;
        say(@"dock: phase=%@ docked=%d attached=%d address=%s", state, dock.docked, dock.attached, dock.known ? "read" : "none");
    }
    // Kept once read: the charger forgets the pen when it is lifted, and the pairing goes on.
    if (!dock.known || _phase > kPhaseScan || (_stages.dock && !memcmp(charger, dock.address, 6))) return;
    const bool another = _stages.dock;
    memcpy(charger, dock.address, 6);
    _stages.dock = true;
    if (!another) return;
    say(@"dock: another pen");
    _stages.found = false;
    consented = false;      // the yes was for the other one
    if (_verb == kScan || _phase < kPhaseAsk) return;
    if (scanning) [central stopScan];
    scanning = false;
    [self enter:kPhaseAsk limit:times.ask];
}

// ---- finding ----

- (void)ready {
    [self readDock];    // Bluetooth may be there before the clock's first tick
    if (_verb == kScan || consented) [self look:seconds];
    else if (!_stages.dock) [self enter:kPhaseDock limit:seconds];
    else [self enter:kPhaseAsk limit:times.ask];
}

- (void)look:(NSTimeInterval)limit {
    [self enter:kPhaseScan limit:limit];
    if (uptime() >= resume) [self scan];
}

- (void)scan {
    scanning = true;
    say(@"scan: begins");
    [central scanForPeripheralsWithServices:nil options:@{CBCentralManagerScanOptionAllowDuplicatesKey: @YES}];
    // A pen that is connected already does not advertise.
    NSArray<CBUUID *> *services = @[[CBUUID UUIDWithString:@"1812"], [CBUUID UUIDWithString:@"180F"]];
    for (CBPeripheral *known in [central retrieveConnectedPeripheralsWithServices:services]) [self heard:known data:@{} rssi:nil];
}

- (void)centralManagerDidUpdateState:(CBCentralManager *)manager {
    if (manager != central) return;
    const CBManagerAuthorization allowed = penAuthorization();
    say(@"radio: state=%ld authorization=%ld", (long)manager.state, (long)allowed);
    switch (manager.state) {
    case CBManagerStatePoweredOn:
        if (_phase == kPhaseRadio) [self ready];
        break;
    case CBManagerStateUnauthorized:
        if (allowed != CBManagerAuthorizationNotDetermined) [self end:kEndDenied];
        break;
    case CBManagerStatePoweredOff:
    case CBManagerStateUnsupported:
        [self end:kEndRadio];
        break;
    default:
        // bluetoothd went; what it knew of the pen's link went with it.
        if (_phase == kPhaseRadio) break;
        scanning = false;
        peer.delegate = nil;
        peer = nil;
        agent = nil;
        _stages.connected = false;
        [self enter:kPhaseRadio limit:times.radio];
    }
}

- (PenMatch)match:(CBPeripheral *)p name:(NSString *)name {
    uint8_t address[6];
    const bool known = addressOf(central, p, address);
    return penMatch(_stages.dock ? charger : NULL, known ? address : NULL, name.UTF8String);
}

- (void)heard:(CBPeripheral *)p data:(NSDictionary<NSString *, id> *)data rssi:(NSNumber *)rssi {
    if (_phase != kPhaseScan) return;
    if (rssi) ++reports;
    if (p.identifier && ![heard containsObject:p.identifier]) {
        uint8_t address[6];
        [heard addObject:p.identifier];
        addressed += addressOf(central, p, address);
    }
    NSString *advertised = data[CBAdvertisementDataLocalNameKey];
    const PenMatch m = [self match:p name:advertised ?: p.name];
    if (m == kPenNotIt) return;
    static const char *const by[] = {"", "address", "name", "name, with another address than the charger's"};
    // What System Settings may be missing: the fields of the advertisement, by name only.
    NSArray<CBUUID *> *services = data[CBAdvertisementDataServiceUUIDsKey];
    NSString *picture = [NSString stringWithFormat:@"found: by=%s live=%d connectable=%@ name_in_advertisement=%d name_known=%d hid_service=%d fields=%@",
        by[m], rssi != nil, data[CBAdvertisementDataIsConnectable] ?: @"?", advertised != nil, p.name != nil,
        [services containsObject:[CBUUID UUIDWithString:@"1812"]],
        [[data.allKeys sortedArrayUsingSelector:@selector(compare:)] componentsJoinedByString:@","]];
    if (![pictures containsObject:picture]) {   // the advertisement and its scan response take turns
        [pictures addObject:picture];
        say(@"%@ rssi=%@", picture, rssi ?: @"?");
    }
    if (m == kPenByName && _stages.dock) named = true;
    if (m != kPenByAddress) return;
    _stages.found = true;
    if (_verb != kScan && penMayConnect(m, consented)) [self connect:p];
}

- (void)centralManager:(CBCentralManager *)manager didDiscoverPeripheral:(CBPeripheral *)p
     advertisementData:(NSDictionary<NSString *, id> *)data RSSI:(NSNumber *)rssi {
    if (manager == central) [self heard:p data:data rssi:rssi];
}

// ---- connecting ----

- (void)connect:(CBPeripheral *)p {
    [central stopScan];
    scanning = false;
    peer = p;       // CoreBluetooth drops a connection nobody holds the peripheral of
    p.delegate = self;
    ++_attempts;
    [self enter:kPhaseConnect limit:times.connect];
    [central connectPeripheral:p options:nil];
}

- (void)centralManager:(CBCentralManager *)manager didConnectPeripheral:(CBPeripheral *)p {
    if (manager != central || p != peer || _phase != kPhaseConnect) return;
    if (!penMayConnect([self match:p name:p.name], consented)) {
        say(@"connection: not the pen on the charger");
        [self end:kEndNoAddress];
        return;
    }
    _stages.connected = true;
    if (way == kWayPublic) {
        [self read];
        return;
    }
    [self enter:kPhasePair limit:times.agent];
    agent = ((id (*)(id, SEL))objc_msgSend)(central, NSSelectorFromString(@"sharedPairingAgent"));
    if (![agent isKindOfClass:penAgentClass()]) {
        agent = nil;
        [self trouble:kRefused error:nil what:@"pairing: no agent"];
        return;
    }
    if (((BOOL (*)(id, SEL, id))objc_msgSend)(agent, NSSelectorFromString(@"isPeerPaired:"), p)) {
        say(@"pairing: macOS has a bond with this pen already");
        [self bonded];
        return;
    }
    agentSend(agent, @"setDelegate:", self);
    say(@"pairing: requested");
    agentSend(agent, @"pairPeer:", p);
}

- (void)centralManager:(CBCentralManager *)manager didFailToConnectPeripheral:(CBPeripheral *)p error:(NSError *)error {
    if (manager == central && p == peer && _phase == kPhaseConnect) [self trouble:kLost error:error what:@"connection: failed"];
}

- (void)centralManager:(CBCentralManager *)manager didDisconnectPeripheral:(CBPeripheral *)p error:(NSError *)error {
    if (manager != central || p != peer) return;
    // Lost while macOS had its question open, or after a value wanted a bond: that was the answer, and it is not asked again.
    const bool reading = [self reading:p], asking = current && uptime() - currentSince > times.slowRead;
    if (reading && (locked.count || asking)) [self trouble:kRefused error:error what:@"pairing: the link ended with it open"];
    else if (reading && held) [self waited];
    else if (_phase == kPhaseConnect || _phase == kPhasePair) [self trouble:kLost error:error what:@"connection: lost"];
    else say(@"connection: down in phase %s error=%@/%ld", penPhaseName(_phase), error.domain ?: @"none", (long)error.code);
}

- (void)trouble:(PenTrouble)trouble error:(NSError *)error what:(NSString *)what {
    static const char *const names[] = {"again", "public way", "give up"};
    const PenNext next = penNext(way, trouble, _attempts);
    say(@"%@: error=%@/%ld attempt=%u then: %s", what, error.domain ?: @"none", (long)error.code, _attempts, names[next]);
    if (next == kGiveUp) {
        [self end:trouble == kNoQuestion ? kEndNoQuestion : _stages.connected ? kEndPairing : kEndConnection];
        return;
    }
    _stages.connected = false;
    resume = uptime() + times.pause;    // the pen advertises again after a moment
    if (next == kTryAgain) {
        if (peer) [central cancelPeripheralConnection:peer];
        peer.delegate = nil;
        peer = nil;
        [self look:times.scanAgain];
        return;
    }
    // A new central manager: with an agent registered, macOS may leave its own question to that agent.
    [self letGo];
    way = kWayPublic;
    _attempts = 0;
    [self enter:kPhaseRadio limit:times.radio];
    central = penCentral(self);
}

- (void)bonded {
    _stages.paired = true;
    say(@"pairing: bonded");
    [self enter:kPhaseHid limit:times.hid];
}

// ---- the agent's delegate ----

- (bool)isPeer:(id)other {
    return peer && [other respondsToSelector:@selector(identifier)] && [[other valueForKey:@"identifier"] isEqual:peer.identifier];
}

- (void)pairingAgent:(id)a peerDidRequestPairing:(id)other type:(NSInteger)type passkey:(id)passkey {
    (void)passkey;
    if (a != agent || _phase != kPhasePair) return;
    const bool same = [self isPeer:other], accept = penMayAccept(type, same, consented);
    say(@"pairing: macOS asks type=%ld this_pen=%d answer=%s", (long)type, same, !same ? "none" : accept ? "yes" : "no");
    if (!same) return;
    // The rest of the pairing after a yes; the agent's word that it failed after a no.
    due = uptime() + (accept ? times.pairing : times.reread);
    ((void (*)(id, SEL, id, NSInteger, BOOL, id))objc_msgSend)(a, NSSelectorFromString(@"respondToPairingRequest:type:accept:data:"), other,
                                                               type, accept, @{});
}

- (void)pairingAgent:(id)a peerDidCompletePairing:(id)other {
    if (a == agent && _phase == kPhasePair && [self isPeer:other]) [self bonded];
}

- (void)pairingAgent:(id)a peerDidFailToCompletePairing:(id)other error:(NSError *)error {
    if (a == agent && _phase == kPhasePair && [self isPeer:other]) [self trouble:kRefused error:error what:@"pairing: failed"];
}

// ---- the public way: a characteristic that wants a bond makes macOS ask the user for one ----

- (void)read {
    openServices = 1;       // the list of services
    rereads = 0;
    current = nil;
    held = false;
    waiting = [NSMutableArray array];
    locked = [NSMutableArray array];
    news = uptime();
    [self enter:kPhasePair limit:times.pairing];
    say(@"pairing: reading the pen; macOS asks if a value needs a pairing");
    [peer discoverServices:nil];
}

- (bool)reading:(CBPeripheral *)p { return p == peer && way == kWayPublic && _phase == kPhasePair; }

- (void)readValue:(CBCharacteristic *)c {
    current = c;
    currentSince = uptime();
    [peer readValueForCharacteristic:c];
}

// One value at a time, and none before the services are known: a peripheral answers one request after the other, and a read that waits in
// line would look like one that macOS holds back.
- (void)readNext {
    if (openServices || current) return;
    CBCharacteristic *next = waiting.firstObject;
    if (next) {
        [waiting removeObjectAtIndex:0];
        [self readValue:next];
    } else if (held && !locked.count) [self waited];
}

// macOS held a value back while it asked, or the value was a long one. Whether there is a bond now, the HID device tells.
- (void)waited {
    say(@"pairing: a read waited, macOS probably asked");
    [self enter:kPhaseHid limit:times.hid];
}

- (void)peripheral:(CBPeripheral *)p didDiscoverServices:(NSError *)error {
    if (![self reading:p]) return;
    news = uptime();
    openServices = p.services.count;
    say(@"services: %@ error=%@/%ld", [[p.services valueForKeyPath:@"UUID.UUIDString"] componentsJoinedByString:@","] ?: @"none",
        error.domain ?: @"none", (long)error.code);
    for (CBService *service in p.services) [p discoverCharacteristics:nil forService:service];
}

- (void)peripheral:(CBPeripheral *)p didDiscoverCharacteristicsForService:(CBService *)service error:(NSError *)error {
    if (![self reading:p]) return;
    news = uptime();
    if (openServices) --openServices;
    say(@"service: %@ characteristics=%lu error=%@/%ld", service.UUID.UUIDString, (unsigned long)service.characteristics.count,
        error.domain ?: @"none", (long)error.code);
    for (CBCharacteristic *c in service.characteristics)
        if (c.properties & CBCharacteristicPropertyRead) [waiting addObject:c];
    [self readNext];
}

- (void)peripheral:(CBPeripheral *)p didUpdateValueForCharacteristic:(CBCharacteristic *)c error:(NSError *)error {
    if (![self reading:p] || c != current) return;
    news = uptime();
    current = nil;
    const NSTimeInterval took = news - currentSince;
    const bool wants = [error.domain isEqualToString:CBATTErrorDomain] && penWantsBond(error.code), was = [locked containsObject:c];
    say(@"read: %@ error=%@/%ld wants_bond=%d took=%.1f", c.UUID.UUIDString, error.domain ?: @"none", (long)error.code, wants, took);
    if (wants) {
        if (!was) [locked addObject:c];
        rereadAt = news + times.reread;
    } else if (!error && was) {
        [self bonded];
        return;
    } else if (!error && took > times.slowRead) held = true;    // the values after it may still want a bond
    [self readNext];
}

// Until the phase's limit: the user may take that long to answer macOS.
- (void)readAgain:(NSTimeInterval)now {
    if (openServices || current || waiting.count) return;
    if (!locked.count) {
        if (now - news > times.quiet) [self trouble:kNoQuestion error:nil what:@"pairing: no value of the pen needs one"];
        return;
    }
    if (now >= rereadAt) [self readValue:locked[rereads++ % locked.count]];
}
@end
