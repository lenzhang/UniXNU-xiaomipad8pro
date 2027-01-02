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
#include "../PenRadioProtocol.h"

typedef struct {
    bool driver, docked, attached, known;
    uint8_t address[6];
    char charger[96];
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

// The Focus Pen Pro's setup service, for the scenarios "keep...".
static bool keeping(void) { return !strncmp(scenario, "keep", 4); }
static const uint8_t kTablet[6] = {0x02, 0xa1, 0xb2, 0xc3, 0xd4, 0xe5};
static NSMutableArray<NSString *> *orders;      // what the pen was told, the opcode and the first byte after the length

@interface FakeValue : NSObject
@property (nonatomic) CBUUID *UUID;
@property (nonatomic) CBCharacteristicProperties properties;
@property (nonatomic) BOOL isNotifying;
@property (nonatomic) NSData *value;
@property (nonatomic) NSArray<FakeValue *> *characteristics;    // of a service
@end
@implementation FakeValue
+ (FakeValue *)of:(NSString *)uuid properties:(CBCharacteristicProperties)p {
    FakeValue *v = [FakeValue new];
    v.UUID = [CBUUID UUIDWithString:uuid];
    v.properties = p;
    return v;
}
@end

@interface FakePeer : NSObject
@property (nonatomic) NSUUID *identifier;
@property (nonatomic) NSString *name;
@property (nonatomic) NSData *address;
@property (nonatomic, weak) id<CBPeripheralDelegate> delegate;
@property (nonatomic) NSArray<FakeValue *> *services;
@property (nonatomic) BOOL canSendWriteWithoutResponse;
@end
@implementation FakePeer {
    FakeValue *write, *notify;
    unsigned slots;
}
- (void)discoverServices:(NSArray<CBUUID *> *)wanted {
    rule(wanted.count == 1, "only the setup service is looked for");
    write = [FakeValue of:@PEN_RADIO_WRITE properties:CBCharacteristicPropertyWriteWithoutResponse];
    notify = [FakeValue of:@PEN_RADIO_NOTIFY properties:CBCharacteristicPropertyNotify | CBCharacteristicPropertyRead];
    FakeValue *service = [FakeValue of:is("keep-no-service") ? @"180F" : @PEN_RADIO_SERVICE properties:0];
    service.characteristics = @[write, notify];
    self.services = @[service];
    self.canSendWriteWithoutResponse = YES;
    after(0.01, ^{ [self.delegate peripheral:(id)self didDiscoverServices:nil]; });
}
- (void)discoverCharacteristics:(NSArray *)wanted forService:(FakeValue *)service {
    (void)wanted;
    after(0.01, ^{ [self.delegate peripheral:(id)self didDiscoverCharacteristicsForService:(id)service error:nil]; });
}
- (void)setNotifyValue:(BOOL)on forCharacteristic:(FakeValue *)c {
    c.isNotifying = on;
    after(0.01, ^{ [self.delegate peripheral:(id)self didUpdateNotificationStateForCharacteristic:(id)c error:nil]; });
}
- (NSUInteger)maximumWriteValueLengthForType:(CBCharacteristicWriteType)type { return type == CBCharacteristicWriteWithoutResponse ? 180 : 512; }
- (void)writeValue:(NSData *)data forCharacteristic:(FakeValue *)c type:(CBCharacteristicWriteType)type {
    const uint8_t *b = data.bytes;
    static bool answering;
    rule(c == write && type == CBCharacteristicWriteWithoutResponse && !answering, "one command at a time, without a response of the link");
    rule(data.length >= 2 && data.length == b[1] + 2u && b[0] != 0x6f, "a whole command, and never the reset");
    if (b[0] == 0x30) rule(data.length == 32 && !memcmp(b + 2, kTablet, 6) && b[9] == slots, "the tablet's address and the pen's own slot");
    [orders addObject:[NSString stringWithFormat:@"%02x%02x", b[0], data.length > 2 ? b[2] : 0]];
    static const struct { uint8_t opcode, bytes; } sizes[] = {{0x52, 1}, {0x00, 1}, {0x01, 2}, {0x02, 2}, {0x03, 3}, {0x04, 1}, {0x5f, 1}};
    uint8_t reply[5] = {b[0] | 0x80, 0, 1, 7, 7};
    for (size_t i = 0; i < sizeof sizes / sizeof *sizes; ++i) if (sizes[i].opcode == b[0]) reply[1] = sizes[i].bytes;
    if (b[0] == 0x04) reply[2] = is("keep-no-slot") ? 0xff : (uint8_t)++slots;
    if (is("keep-no-tap") && b[0] == 0x5f) return;
    if (is("keep-silent") && b[0] == 0x31) return;
    NSData *answer = [NSData dataWithBytes:reply length:reply[1] + 2u];
    notify.value = [NSData dataWithBytes:"\x99" length:1];      // a read too early has something else
    answering = true;
    after(0.01, ^{
        answering = false;
        self->notify.value = answer;
        if (!is("keep-read")) [self.delegate peripheral:(id)self didUpdateValueForCharacteristic:(id)self->notify error:nil];
    });
}
- (void)readValueForCharacteristic:(FakeValue *)c {
    after(0.01, ^{ [self.delegate peripheral:(id)self didUpdateValueForCharacteristic:(id)c error:nil]; });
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
    if (is("connected-pen")) return @[[self peer]];
    if (!keeping() || is("keep-no-pen")) return @[];
    static FakePeer *mouse, *pro;
    if (!pro) {
        pro = [self peer];
        pro.name = @PEN_NAME " Pro";
        mouse = [self peer];
        mouse.name = @"Mouse";
    }
    return @[mouse, pro];
}
- (void)connectPeripheral:(FakePeer *)p options:(NSDictionary *)options {
    (void)options;
    if (keeping()) {
        rule([p.name hasSuffix:@"Pro"], "the pen and nothing else");
        after(0.01, ^{ [self.delegate centralManager:(id)self didConnectPeripheral:(id)p]; });
        return;
    }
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
    const double since = now - started;
    const bool between = is("swapped") && since > 1 && since < 1.6, there = on && !between;
    Dock dock = {.driver = true, .docked = there, .attached = there, .known = there};
    memcpy(dock.address, is("swapped") && since > 1 ? kOther : kMine, 6);
    if (is("half-address") && since < 1) memset(dock.address, 0, 4);     // an older charger driver: half of it for a second
    *phase = on ? @"running" : @"wait-ready";
    return dock;
}
static bool penHid(NSMutableSet *seen) { (void)seen; return hid; }
static bool penTaken(void) { return taken; }
static bool penScanned(void) { return taken; }
static void sayRadio(void) {}
static void sayPen(void) {}
static NSData *penHostAddress(void) { return is("keep-no-address") ? nil : [NSData dataWithBytes:kTablet length:6]; }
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

// As piano-pen-agent: lifted, then put on the charger and the display off, then the pen is gone.
static void useAgent(void) {
    static int ends[2];
    rule(!pipe(ends) && dup2(ends[0], STDIN_FILENO) == STDIN_FILENO, "a pipe");
    rule(write(ends[1], "lifted=1 screen=1\n", 18) == 18, "a line");
    after(3, ^{ rule(write(ends[1], "lifted=0 screen=0\n", 18) == 18, "a line"); });
    after(4, ^{
        NSString *all = [orders componentsJoinedByString:@" "];
        NSString *const setup = @"6101 5200 0000 0100 0200 0300 0400 3002 3101 3201 0400 3002 3102 3202 33";
        if (is("keep") || is("keep-read") || is("keep-no-tap")) {
            rule([all hasPrefix:setup] && [all hasSuffix:@" 5101 5f01 5100 6100"] && orders.count == 19, all.UTF8String);
        } else if (is("keep-silent")) rule([all hasSuffix:@"3002 3101"] && orders.count == 9, "a pen with a slot taken is not set up twice over one link");
        else if (is("keep-no-slot")) rule([all hasSuffix:@"0300 0400"] && orders.count == 7, all.UTF8String);
        else rule(!orders.count, all.UTF8String);
        close(ends[1]);
    });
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
    if (keeping()) {
        orders = [NSMutableArray array];
        keepTimes = (PenKeepTimes){.again = 0.2, .step = 1, .reply = 0.3, .read = 0.05};
        useAgent();
        return program(2, (const char *[]){"piano-pen-pair", "keep"});
    }
    if (inTerminal()) useOwnTerminal();
    else usePipe();
    const char *arguments[] = {"piano-pen-pair", is("scan") || is("connected-pen") ? "scan" : "pair", "10"};
    return program(3, arguments);
}
