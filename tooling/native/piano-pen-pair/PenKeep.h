// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2027 Leo Zhang.
// piano-pen-pair keep: the radio setup of a Focus Pen Pro that is connected (PenRadioProtocol.h), and after it each word of the charger and
// of the display. piano-pen-agent starts it when the driver took a pen of that kind and ends it, by the end of stdin, when the pen is gone.
// It connects to nothing of its own accord: the link is there, macOS's. The flow after Allenwdk/NativeFocusPenPro UkePenRadio.m
// (BSD-2-Clause-Patent; NOTICE.md). No address is printed.
#pragma once
#import <CoreBluetooth/CoreBluetooth.h>
#include "PenLog.h"
#include "PenPair.h"
#include "PenRadioProtocol.h"

typedef struct { NSTimeInterval again, step, reply, read; } PenKeepTimes;
static PenKeepTimes keepTimes = {.again = 2, .step = 6, .reply = 4, .read = 0.15};
enum { kKeepAttempts = 5 };

@interface PenKeep : NSObject <CBCentralManagerDelegate, CBPeripheralDelegate>
- (void)start;
- (void)lifted:(bool)lifted screen:(bool)screen;
@end

@implementation PenKeep {
    CBCentralManager *central;
    CBPeripheral *pen;
    CBCharacteristic *command, *answers;
    NSData *address;
    PenRadio radio;
    bool lifted, screen, waiting, spent, said;
    unsigned attempts, turn;        // turn: what a late timer is checked against
}

- (void)start {
    address = penHostAddress();
    const CBManagerAuthorization allowed = penAuthorization();
    say(@"radio setup: begins, host_address=%s authorization=%ld", address ? "read" : "none", (long)allowed);
    if (!address) penLeave(kExitMissing, @"no-host-address");
    if (allowed != CBManagerAuthorizationAllowedAlways) penLeave(kExitDenied, @"denied");
    central = penCentral(self);
}

- (void)lifted:(bool)l screen:(bool)s {
    lifted = l;
    screen = s;
    if (penRadioReady(&radio)) [self next];
}

- (void)after:(NSTimeInterval)seconds what:(void (^)(void))what {
    const unsigned mine = ++turn;
    __weak PenKeep *weak = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(seconds * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        PenKeep *k = weak;
        if (k && k->turn == mine) what();
    });
}

- (void)trouble:(NSString *)what error:(NSError *)error {
    spent = spent || penRadioSpent(&radio);
    const bool again = !spent && attempts < kKeepAttempts;
    say(@"radio setup: %@ in step %u error=%@/%ld then: %s", what, radio.step, error.domain ?: @"none", (long)error.code,
        again ? "again" : spent ? "waits for the pen's next connection" : "give up");
    ++turn;
    pen.delegate = nil;
    pen = nil;
    command = answers = nil;
    waiting = false;
    if (again) [self after:keepTimes.again what:^{ [self find]; }];
}

// ---- the link ----

- (void)centralManagerDidUpdateState:(CBCentralManager *)manager {
    if (manager != central) return;
    if (manager.state == CBManagerStatePoweredOn) { if (!pen && !spent) [self find]; }
    else if (pen) [self trouble:@"bluetooth went away" error:nil];
}

- (void)find {
    if (pen || central.state != CBManagerStatePoweredOn) return;
    ++attempts;
    NSArray<CBUUID *> *services = @[[CBUUID UUIDWithString:@"1812"], [CBUUID UUIDWithString:@PEN_RADIO_SERVICE]];
    for (CBPeripheral *p in [central retrieveConnectedPeripheralsWithServices:services])
        // Of two pens the one whose name goes on: "Xiaomi Focus Pen Pro".
        if (penNamed(p.name.UTF8String) && p.name.length >= pen.name.length) pen = p;
    if (!pen) {
        [self trouble:@"no connected pen found" error:nil];
        return;
    }
    radio = (PenRadio){0};
    said = false;
    pen.delegate = self;
    [self after:keepTimes.step what:^{ [self trouble:@"no connection" error:nil]; }];
    [central connectPeripheral:pen options:nil];
}

- (void)centralManager:(CBCentralManager *)manager didConnectPeripheral:(CBPeripheral *)p {
    if (manager != central || p != pen || command) return;
    [self after:keepTimes.step what:^{ [self trouble:@"no answer about its service" error:nil]; }];
    [pen discoverServices:@[[CBUUID UUIDWithString:@PEN_RADIO_SERVICE]]];
}

- (void)centralManager:(CBCentralManager *)manager didFailToConnectPeripheral:(CBPeripheral *)p error:(NSError *)error {
    if (manager == central && p == pen) [self trouble:@"no connection" error:error];
}

- (void)centralManager:(CBCentralManager *)manager didDisconnectPeripheral:(CBPeripheral *)p error:(NSError *)error {
    if (manager != central || p != pen) return;
    // A new link begins with free slots; who started this program ends it if the pen stays away.
    spent = false;
    attempts = 0;
    radio = (PenRadio){0};
    [self trouble:@"the link ended" error:error];
}

- (void)peripheral:(CBPeripheral *)p didDiscoverServices:(NSError *)error {
    if (p != pen) return;
    for (CBService *s in p.services)
        if ([s.UUID isEqual:[CBUUID UUIDWithString:@PEN_RADIO_SERVICE]]) {
            [p discoverCharacteristics:@[[CBUUID UUIDWithString:@PEN_RADIO_WRITE], [CBUUID UUIDWithString:@PEN_RADIO_NOTIFY]] forService:s];
            return;
        }
    [self trouble:@"the pen has no setup service" error:error];
}

- (void)peripheral:(CBPeripheral *)p didDiscoverCharacteristicsForService:(CBService *)service error:(NSError *)error {
    if (p != pen) return;
    for (CBCharacteristic *c in service.characteristics) {
        if ([c.UUID isEqual:[CBUUID UUIDWithString:@PEN_RADIO_WRITE]]) command = c;
        if ([c.UUID isEqual:[CBUUID UUIDWithString:@PEN_RADIO_NOTIFY]]) answers = c;
    }
    if (error || !command || !answers || [pen maximumWriteValueLengthForType:self.type] < kRadioBytes) {
        [self trouble:@"the setup service is another" error:error];
        return;
    }
    [pen setNotifyValue:YES forCharacteristic:answers];
}

- (void)peripheral:(CBPeripheral *)p didUpdateNotificationStateForCharacteristic:(CBCharacteristic *)c error:(NSError *)error {
    if (p != pen || c != answers) return;
    if (error || !c.isNotifying) [self trouble:@"no answers from the pen" error:error];
    else [self next];
}

// ---- one command, its answer, the next ----

- (CBCharacteristicWriteType)type {
    return command.properties & CBCharacteristicPropertyWriteWithoutResponse &&
           [pen maximumWriteValueLengthForType:CBCharacteristicWriteWithoutResponse] >= kRadioBytes
               ? CBCharacteristicWriteWithoutResponse : CBCharacteristicWriteWithResponse;
}

- (void)next {
    if (waiting || !answers.isNotifying) return;
    if (self.type == CBCharacteristicWriteWithoutResponse && !pen.canSendWriteWithoutResponse) {
        [self after:keepTimes.reply what:^{ [self trouble:@"the link takes no more" error:nil]; }];
        return;     // peripheralIsReadyToSendWriteWithoutResponse
    }
    const bool ready = penRadioReady(&radio);
    if (ready) radio.lifted = lifted, radio.screen = screen;
    uint8_t out[kRadioBytes];
    const size_t size = penRadioRequest(&radio, address.bytes, (uint32_t)NSDate.date.timeIntervalSince1970, out);
    if (ready && !said) {
        said = true;
        say(@"radio setup: done, the pen can write");
    }
    ++turn;
    if (!size) return;
    waiting = true;
    [pen writeValue:[NSData dataWithBytes:out length:size] forCharacteristic:command type:self.type];
    [self after:keepTimes.read what:^{
        // macOS may keep a notification to itself: one read asks for the same answer.
        if (self->answers.properties & CBCharacteristicPropertyRead) [self->pen readValueForCharacteristic:self->answers];
        [self after:keepTimes.reply what:^{ [self silent]; }];
    }];
}

- (void)silent {
    if (penRadioReady(&radio)) {        // a word of the charger or the display: the next change says it again
        say(@"radio setup: no answer to %02x", radio.opcode);
        waiting = false;
    } else if (penRadioSkip(&radio)) {
        say(@"radio setup: no answer about the double tap");
        waiting = false;
        [self next];
    } else [self trouble:[NSString stringWithFormat:@"no answer to %02x", radio.opcode] error:nil];
}

- (void)peripheralIsReadyToSendWriteWithoutResponse:(CBPeripheral *)p {
    if (p == pen) [self next];
}

- (void)peripheral:(CBPeripheral *)p didWriteValueForCharacteristic:(CBCharacteristic *)c error:(NSError *)error {
    if (p == pen && c == command && error) [self trouble:@"the pen refused a command" error:error];
}

- (void)peripheral:(CBPeripheral *)p didUpdateValueForCharacteristic:(CBCharacteristic *)c error:(NSError *)error {
    if (p != pen || c != answers || !waiting || error) return;
    switch (penRadioAccept(&radio, c.value.bytes, c.value.length)) {
    case kRadioAccepted:
        waiting = false;
        [self next];
        break;
    case kRadioNoSlot:
        [self trouble:@"the pen has no free slot" error:nil];
        break;
    case kRadioInvalid:
    case kRadioUnrelated:
        break;      // an older answer, read once more
    }
}
@end

// stdin: a line "lifted=0|1 screen=0|1" at each change; its end is the end of the pen's connection.
static void keepFromInput(PenKeep *keep) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        char line[64];
        while (fgets(line, sizeof line, stdin)) {
            int lifted = 1, screen = 1;
            if (sscanf(line, "lifted=%d screen=%d", &lifted, &screen) == 2)
                dispatch_async(dispatch_get_main_queue(), ^{ [keep lifted:lifted screen:screen]; });
        }
        dispatch_async(dispatch_get_main_queue(), ^{ penLeave(kExitDone, @"the pen is gone"); });
    });
}
