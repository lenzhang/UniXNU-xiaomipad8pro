// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The whole program, its window and its run loop with a made-up Bluetooth and registry: pen_pair_app SCENARIO. Nothing here reaches the
// Bluetooth or the pen of the Mac it runs on. The buttons are clicked as a user clicks them. The program's own exit code and log are the
// result; run-tests.sh compares them. A broken rule of the fakes aborts.
#import <AppKit/AppKit.h>
#import <CoreBluetooth/CoreBluetooth.h>
#include <signal.h>
#include <util.h>
#define PEN_TEST 1
#include "../PenLog.h"
#include "../PenPair.h"

typedef struct {
    bool driver, docked, attached, known;
    uint8_t address[6];
} Dock;

static const uint8_t kMine[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0xab}, kOther[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0xac};
static const char *scenario;
static bool is(const char *name) { return !strcmp(scenario, name); }
static bool inTerminal(void) { return !strncmp(scenario, "terminal", 8); }
// The scenarios about reading the pen go there at once.
static bool publicWay(void) {
    return is("system") || is("many-values") || is("long-value") || is("held-read") || is("late-bond") || is("never-bonds");
}
static bool hid, taken, clicked;
static unsigned centrals, scans;

static void rule(bool kept, const char *text) {
    if (kept) return;
    fprintf(stderr, "BROKEN RULE: %s\n", text);
    abort();
}
static void after(double seconds, dispatch_block_t what) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(seconds * NSEC_PER_SEC)), dispatch_get_main_queue(), what);
}
static void attachHid(void) {
    if (is("no-hid")) return;
    after(0.3, ^{ hid = true; });
    if (!is("no-driver")) after(0.6, ^{ taken = true; });
}

@interface FakeCharacteristic : NSObject
@property (nonatomic) CBUUID *UUID;
@property (nonatomic) CBCharacteristicProperties properties;
@property (nonatomic) double takes;     // seconds to answer a read
@property (nonatomic) bool locked;      // wants a bond
@end
@implementation FakeCharacteristic
@end
static FakeCharacteristic *value(NSString *uuid, double takes, bool locked) {
    FakeCharacteristic *c = [FakeCharacteristic new];
    c.UUID = [CBUUID UUIDWithString:uuid];
    c.properties = CBCharacteristicPropertyRead | CBCharacteristicPropertyNotify;
    c.takes = takes;
    c.locked = locked;
    return c;
}
@interface FakeService : NSObject
@property (nonatomic) CBUUID *UUID;
@property (nonatomic) NSArray *characteristics;
@end
@implementation FakeService
@end
static FakeService *service(NSString *uuid, NSArray *characteristics) {
    FakeService *s = [FakeService new];
    s.UUID = [CBUUID UUIDWithString:uuid];
    s.characteristics = characteristics;
    return s;
}

@interface FakePeer : NSObject
@property (nonatomic) NSUUID *identifier;
@property (nonatomic) NSString *name;
@property (nonatomic, weak) id<CBPeripheralDelegate> delegate;
@property (nonatomic) NSArray *services;
@property (nonatomic) NSData *address;
@property (nonatomic) unsigned searches, refusals;
@property (nonatomic) bool reading;
@end
@implementation FakePeer
- (void)discoverServices:(NSArray *)only {
    rule(!only, "all services are asked for");
    if (is("many-values")) {
        // Together they take longer than times.slowRead, each alone does not. The reports share their UUID, the last one wants the bond.
        NSMutableArray *reports = [NSMutableArray array];
        for (int i = 0; i < 5; ++i) [reports addObject:value(@"2A4D", 0.25, false)];
        [reports addObject:value(@"2A4D", 0.25, true)];
        self.services = @[service(@"180F", @[value(@"2A19", 0.25, false)]), service(@"1812", reports)];
    } else if (is("long-value")) {
        self.services = @[service(@"180A", @[value(@"2A29", 1.3, false)]), service(@"180F", @[value(@"2A19", 0.05, true)])];
    } else if (is("held-read")) self.services = @[service(@"180F", @[value(@"2A19", 1.3, false)])];
    else self.services = @[service(@"180F", @[value(@"2A19", 0.05, !is("no-question"))])];
    after(0.05, ^{ [self.delegate peripheral:(id)self didDiscoverServices:nil]; });
}
- (void)discoverCharacteristics:(NSArray *)only forService:(id)service {
    (void)only;
    ++self.searches;
    after(0.05 * self.searches, ^{
        --self.searches;
        [self.delegate peripheral:(id)self didDiscoverCharacteristicsForService:service error:nil];
    });
}
- (void)readValueForCharacteristic:(FakeCharacteristic *)c {
    // A peripheral answers one request after the other; one more would only wait in line and look slow.
    rule(!self.searches && !self.reading, "one request at a time");
    self.reading = true;
    // How often a value is refused before the user said yes to macOS.
    const unsigned patience = is("never-bonds") ? UINT_MAX : is("late-bond") ? 6 : 1;
    const bool wants = c.locked && self.refusals < patience;
    if (wants) ++self.refusals;
    NSError *error = wants ? [NSError errorWithDomain:CBATTErrorDomain code:CBATTErrorInsufficientAuthentication userInfo:nil] : nil;
    after(c.takes, ^{
        self.reading = false;
        if ((c.locked && !wants) || is("held-read")) attachHid();
        [self.delegate peripheral:(id)self didUpdateValueForCharacteristic:(id)c error:error];
    });
}
@end

@protocol FakeAgentDelegate
- (void)pairingAgent:(id)a peerDidRequestPairing:(id)p type:(NSInteger)t passkey:(id)k;
- (void)pairingAgent:(id)a peerDidCompletePairing:(id)p;
- (void)pairingAgent:(id)a peerDidFailToCompletePairing:(id)p error:(NSError *)e;
@end
@interface FakeAgent : NSObject
@property (nonatomic, weak) id<FakeAgentDelegate> delegate;
@end
@implementation FakeAgent {
    FakePeer *peer;
}
- (BOOL)isPeerPaired:(id)other { (void)other; return is("bond-already"); }
- (void)pairPeer:(id)other {
    rule(clicked && self.delegate, "a pairing starts after the user's yes, with a delegate");
    peer = other;
    if (is("silent-agent") || is("no-question")) return;
    if (is("agent-refuses")) {
        after(0.1, ^{ [self.delegate pairingAgent:self peerDidFailToCompletePairing:self->peer error:[NSError errorWithDomain:CBErrorDomain code:0 userInfo:nil]]; });
        return;
    }
    after(0.1, ^{ [self.delegate pairingAgent:self peerDidRequestPairing:self->peer type:is("number") ? 1 : 0 passkey:nil]; });
}
- (void)respondToPairingRequest:(id)other type:(NSInteger)type accept:(BOOL)accept data:(id)data {
    (void)data;
    rule(other == peer && accept == (type == 0), "yes to the plain question only");
    after(0.1, ^{
        if (accept) {
            attachHid();
            [self.delegate pairingAgent:self peerDidCompletePairing:other];
        } else [self.delegate pairingAgent:self peerDidFailToCompletePairing:other error:nil];
    });
}
@end

@interface FakeCentral : NSObject
@property (nonatomic, weak) id<CBCentralManagerDelegate> delegate;
@property (nonatomic) CBManagerState state;
@property (nonatomic) NSUUID *pen;
@property (nonatomic) FakeAgent *agent;
@property (nonatomic) BOOL isScanning;
@end
@implementation FakeCentral
- (void)become:(CBManagerState)state {
    self.state = state;
    [self.delegate centralManagerDidUpdateState:(id)self];
}
- (FakePeer *)peer {
    FakePeer *pen = [FakePeer new];     // nobody but the program keeps it
    pen.identifier = self.pen;
    pen.name = @PEN_NAME;
    pen.address = is("no-address") ? nil : [NSData dataWithBytes:is("another-pen") ? kOther : kMine length:6];
    return pen;
}
- (void)advertise {
    if (!self.isScanning) return;
    FakePeer *pen = [self peer];
    [self.delegate centralManager:(id)self didDiscoverPeripheral:(id)pen
                advertisementData:@{CBAdvertisementDataIsConnectable: @YES, CBAdvertisementDataLocalNameKey: @PEN_NAME} RSSI:@(-45)];
    after(0.1, ^{ [self advertise]; });
}
- (void)scanForPeripheralsWithServices:(NSArray *)services options:(NSDictionary *)options {
    (void)options;
    rule(!services && self.state == CBManagerStatePoweredOn, "an open scan, with the radio on");
    ++scans;
    self.isScanning = YES;
    // What ended the first version, and the application's own stop.
    if (is("stray-stop")) after(0.2, ^{ CFRunLoopStop(CFRunLoopGetMain()); });
    if (is("app-stop")) after(0.2, ^{
        [NSApp stop:nil];
        [NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:0
                                             context:nil subtype:0 data1:0 data2:0] atStart:YES];
    });
    if (is("radio-off") || is("scan-again")) after(0.2, ^{ [self become:CBManagerStatePoweredOff]; });
    if (is("signal")) after(0.2, ^{ kill(getpid(), SIGTERM); });
    if (!is("no-pen") && !is("cancel-scan") && !is("connected-pen")) after(0.5, ^{ [self advertise]; });
}
- (void)stopScan { self.isScanning = NO; }
- (NSArray *)retrieveConnectedPeripheralsWithServices:(NSArray *)services {
    (void)services;
    return is("connected-pen") ? @[[self peer]] : @[];
}
- (void)connectPeripheral:(FakePeer *)p options:(NSDictionary *)options {
    (void)options;
    rule(clicked, "no connection before the user's yes");
    rule([p.address isEqual:[NSData dataWithBytes:kMine length:6]], "only the charger's own pen is connected to");
    static bool reset;
    if (is("radio-resets") && !reset) {
        reset = true;
        after(0.1, ^{ [self become:CBManagerStateResetting]; });
        after(0.3, ^{ [self become:CBManagerStatePoweredOn]; });
        return;
    }
    __weak FakePeer *held = p;
    after(0.1, ^{
        rule(held != nil, "the peripheral is held while it connects");
        if (is("no-connection") || (is("try-again") && centrals < 3)) [self.delegate centralManager:(id)self didFailToConnectPeripheral:(id)held error:nil];
        else [self.delegate centralManager:(id)self didConnectPeripheral:(id)held];
    });
}
- (void)cancelPeripheralConnection:(id)p { (void)p; }
- (id)retrieveAddressForPeripheral:(FakePeer *)p { return p.address; }
- (id)sharedPairingAgent {
    rule(clicked && centrals == (is("try-again") && centrals > 1 ? 3 : 1), "no agent before the user's yes, nor beside macOS's own question");
    if (!self.agent) self.agent = [FakeAgent new];
    return self.agent;
}
@end

// ---- what PenSystem.h has for the tablet ----

static Dock readDock(NSString **phase) {
    Dock dock = {.driver = true, .docked = true, .attached = !is("no-dock"), .known = !is("no-dock")};
    memcpy(dock.address, kMine, 6);
    *phase = @"running";
    return dock;
}
static bool penHid(NSMutableSet *seen) { (void)seen; return hid; }
static bool penTaken(void) { return taken; }
static bool penScanned(void) { return taken; }
static void sayRadio(void) {}
static bool penCanAsk(void) { return true; }
static CBManagerAuthorization penAuthorization(void) { return is("denied") ? CBManagerAuthorizationDenied : CBManagerAuthorizationAllowedAlways; }
static Class penAgentClass(void) { return is("no-agent") ? Nil : FakeAgent.class; }
static NSString *penLogDirectory(void) { return @(getenv("PEN_PAIR_LOGS")); }
static CBCentralManager *penCentral(id<CBCentralManagerDelegate> delegate) {
    static NSMutableArray *all;
    all = all ?: [NSMutableArray array];
    FakeCentral *central = [FakeCentral new];
    [all addObject:central];
    ++centrals;
    central.delegate = delegate;
    central.pen = [NSUUID UUID];
    // Before the first tick of the program's clock, as on a Mac with Bluetooth on.
    after(0, ^{ [central become:CBManagerStatePoweredOn]; });
    return (id)central;
}

#define main program
#include "../piano-pen-pair.m"
#undef main

// ---- the user ----

// In a terminal of its own: what is typed, or the signal that Ctrl-C there is, comes while the question is open.
static void useOwnTerminal(void) {
    int master, terminal;
    rule(!openpty(&master, &terminal, NULL, NULL, NULL) && dup2(terminal, STDIN_FILENO) == STDIN_FILENO, "a terminal");
    if (is("terminal-early")) rule(write(master, "y\n", 2) == 2, "typed before the question");
    after(1, ^{
        if (is("terminal-signal")) kill(getpid(), SIGINT);
        if (is("terminal-no")) rule(write(master, "n\n", 2) == 2, "typed no");
        if (is("terminal")) {
            clicked = true;
            rule(write(master, "y\n", 2) == 2, "typed yes");
        }
    });
}

static bool cancelled, again;
static void use(void) {
    after(0.1, ^{ use(); });
    if (![NSApp.delegate isKindOfClass:PenWindow.class]) return;
    PenWindow *w = (PenWindow *)NSApp.delegate;
    NSString *second = w.secondary.title;
    const bool asks = !w.primary.hidden && [w.primary.title isEqualToString:WORDS("Pair", "配對")];
    if (asks && !clicked) {
        if (is("cancel-ask")) [w.secondary performClick:nil];
        else if (!is("nobody")) {
            clicked = true;
            [w.primary performClick:nil];
        }
    } else if (is("cancel-scan") && scans && !cancelled) {
        cancelled = true;
        [w.secondary performClick:nil];
    } else if ([second isEqualToString:WORDS("Close", "關閉")] && is("try-again") && !again) {
        again = true;
        clicked = false;        // the program has to ask again
        [w.primary performClick:nil];
    } else if ([second isEqualToString:WORDS("Close", "關閉")] && is("scan-again")) {
        // Two ends, three seconds apart. The window closes five after the second, not five after the first.
        static double ended;
        static bool marked;
        if (!ended) ended = uptime();
        if (!again && uptime() - ended > 2.5) {
            again = true;
            [w.primary performClick:nil];
        } else if (again && scans == 2 && !marked) {
            marked = true;
            after(4, ^{ say(@"test: the window is still open"); });
        }
    } else if ([second isEqualToString:WORDS("Close", "關閉")]) {
        // The window stays for the user to read; a moment later they close it.
        after(0.3, ^{ [w.secondary performClick:nil]; });
    }
}

int main(int argc, const char *argv[]) {
    if (argc != 2) return 64;
    scenario = argv[1];
    const bool unanswered = is("nobody") || is("terminal-nobody") || is("terminal-early");
    times = (PenTimes){.radio = 2, .permission = 2, .ask = unanswered ? 1.5 : 10, .scanAgain = 2, .connect = 1, .agent = 1, .pairing = 6,
                       .reread = 0.3, .quiet = 0.5, .slowRead = 1, .hid = 2, .handover = 1, .driver = 1, .pause = 0.2};
    // Not on the main queue: a main thread that is stuck is one of the things to find.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
                   ^{ rule(false, "the program ends by itself or with a click"); });
    if (inTerminal()) useOwnTerminal();
    else use();
    // "scan" looks for the shortest time the program takes; the others find the pen or end long before.
    const bool scan = is("scan") || is("connected-pen") || is("scan-again");
    const char *arguments[] = {"piano-pen-pair", scan ? "scan" : publicWay() ? "system" : "pair", "10"};
    return program(3, arguments);
}
