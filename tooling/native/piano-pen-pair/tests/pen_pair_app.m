// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The whole program with a made-up Bluetooth and registry: pen_pair_app SCENARIO. Nothing here reaches the Bluetooth or the pen of the Mac
// it runs on. The answer comes through stdin, a pipe as Piano Monitor's or a terminal. The program's own exit code and log are the result;
// run-tests.sh compares them. A broken rule of the fakes aborts.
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
static bool hid, taken, agreed;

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

@interface FakePeer : NSObject
@property (nonatomic) NSUUID *identifier;
@property (nonatomic) NSString *name;
@property (nonatomic) NSData *address;
@end
@implementation FakePeer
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
    rule(agreed && self.delegate, "a pairing starts after the user's yes, with a delegate");
    peer = other;
    if (is("silent-agent")) return;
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
    self.isScanning = YES;
    if (is("radio-off")) after(0.2, ^{ [self become:CBManagerStatePoweredOff]; });
    if (is("signal")) after(0.2, ^{ kill(getpid(), SIGTERM); });
    if (is("reader-gone")) after(0.2, ^{ kill(getpid(), SIGPIPE); });
    if (!is("no-pen") && !is("signal") && !is("reader-gone") && !is("swapped") && !is("connected-pen")) after(0.5, ^{ [self advertise]; });
}
- (void)stopScan { self.isScanning = NO; }
- (NSArray *)retrieveConnectedPeripheralsWithServices:(NSArray *)services {
    (void)services;
    return is("connected-pen") ? @[[self peer]] : @[];
}
- (void)connectPeripheral:(FakePeer *)p options:(NSDictionary *)options {
    (void)options;
    rule(agreed, "no connection before the user's yes");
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
        if (is("no-connection")) [self.delegate centralManager:(id)self didFailToConnectPeripheral:(id)held error:nil];
        else [self.delegate centralManager:(id)self didConnectPeripheral:(id)held];
    });
}
- (void)cancelPeripheralConnection:(id)p { (void)p; }
- (id)retrieveAddressForPeripheral:(FakePeer *)p { return p.address; }
- (id)sharedPairingAgent {
    rule(agreed, "no agent before the user's yes");
    if (!self.agent) self.agent = [FakeAgent new];
    return self.agent;
}
@end

// ---- what PenSystem.h has for the tablet ----

static double started;
static Dock readDock(NSString **phase) {
    const double now = NSProcessInfo.processInfo.systemUptime;
    if (!started) started = now;
    const bool on = !is("no-dock") && (!is("late-dock") || now - started > 1.5);
    Dock dock = {.driver = true, .docked = on, .attached = on, .known = on};
    memcpy(dock.address, is("swapped") && now - started > 1 ? kOther : kMine, 6);
    *phase = on ? @"running" : @"wait-ready";
    return dock;
}
static bool penHid(NSMutableSet *seen) { (void)seen; return hid; }
static bool penTaken(void) { return taken; }
static bool penScanned(void) { return taken; }
static void sayRadio(void) {}
static CBManagerAuthorization penAuthorization(void) { return is("denied") ? CBManagerAuthorizationNotDetermined : CBManagerAuthorizationAllowedAlways; }
static Class penAgentClass(void) { return is("no-agent") ? Nil : FakeAgent.class; }
static NSString *penLogDirectory(void) { return @(getenv("PEN_PAIR_LOGS")); }
static CBCentralManager *penCentral(id<CBCentralManagerDelegate> delegate) {
    static FakeCentral *central;
    rule(!central, "one central manager");
    central = [FakeCentral new];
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
            agreed = true;
            rule(write(master, "y\n", 2) == 2, "typed yes");
        }
    });
}

// As Piano Monitor: the button was the yes, so it is in the pipe before the question, and nothing comes after it.
static void usePipe(void) {
    static int ends[2];
    rule(!pipe(ends) && dup2(ends[0], STDIN_FILENO) == STDIN_FILENO, "a pipe");
    if (is("nobody")) return;
    agreed = !is("no-input");
    if (agreed) rule(write(ends[1], "y\n", 2) == 2, "the button");
    close(ends[1]);
}

int main(int argc, const char *argv[]) {
    if (argc != 2) return 64;
    scenario = argv[1];
    const bool unanswered = is("nobody") || is("terminal-nobody") || is("terminal-early");
    times = (PenTimes){.radio = 2, .ask = unanswered ? 1.5 : 10, .scanAgain = 2, .connect = 1, .agent = 1, .pairing = 6, .refusal = 0.3,
                       .hid = 2, .handover = 1, .driver = 1, .pause = 0.2};
    // Not on the main queue: a main thread that is stuck is one of the things to find.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
                   ^{ rule(false, "the program ends by itself"); });
    if (inTerminal()) useOwnTerminal();
    else usePipe();
    const char *arguments[] = {"piano-pen-pair", is("scan") || is("connected-pen") ? "scan" : "pair", "10"};
    return program(3, arguments);
}
