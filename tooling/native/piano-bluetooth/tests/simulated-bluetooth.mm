// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang. All rights reserved.
// What piano-bt-probe calls in IOBluetooth, CoreBluetooth, CoreAudio and IOKit, simulated. test-probe-commands.py links the real
// probe.m with this file and Foundation only, so nothing here can reach the Bluetooth, the audio or the HID devices of the Mac it
// runs on. Time is virtual: a wait of the probe ends as soon as every event before it has happened.
//
// The scenario is a JSON file (PIANO_BT_SIM); the state at the end, with every call that changed something, goes to PIANO_BT_SIM.out.
// With the driver in the tree, an LE link's events go through its StockH4.h, the registry counters are its counters, and GATT waits,
// as bluetoothd does, for the length change and the PHY update.
#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/hid/IOHIDLib.h>
#import <objc/runtime.h>
#include <cstdarg>
#include <functional>
#include <map>
#include <spawn.h>
#include <string>
#include <vector>
#if __has_include("StockH4.h")
#include "StockH4.h"
#define DRIVER 1
#endif

// ---- time, scenario, log

static double gNow = 800000000;   // seconds since the reference date
static std::multimap<double, std::function<void()>> gEvents;
static NSMutableDictionary *gScenario;
static NSMutableArray<NSString *> *gLog;
static void later(double seconds, std::function<void()> what) { gEvents.emplace(gNow + seconds, std::move(what)); }
static void advanceTo(double t)
{
  while (!gEvents.empty() && gEvents.begin()->first <= t) {
    const auto first = gEvents.begin();
    const auto what = first->second;
    gNow = std::max(gNow, first->first);
    gEvents.erase(first);
    what();
  }
  gNow = std::max(gNow, t);
}
static void logCall(NSString *format, ...) NS_FORMAT_FUNCTION(1, 2);
static void logCall(NSString *format, ...)
{
  va_list args;
  va_start(args, format);
  [gLog addObject:[[NSString alloc] initWithFormat:format arguments:args]];
  va_end(args);
}
static double num(NSDictionary *d, NSString *key, double otherwise = 0) { return d[key] ? [d[key] doubleValue] : otherwise; }

// ---- IOBluetooth

static int gPower, gPreference;
@interface IOBluetoothDevice : NSObject
@property(nonatomic, strong) NSMutableDictionary *facts;
@end
static NSMutableArray<IOBluetoothDevice *> *gDevices;
static NSString *plain(NSString *address)
{
  return [[address.lowercaseString stringByReplacingOccurrencesOfString:@"-" withString:@""] stringByReplacingOccurrencesOfString:@":" withString:@""];
}
@implementation IOBluetoothDevice
+ (instancetype)deviceWithAddressString:(NSString *)address
{
  for (IOBluetoothDevice *d in gDevices) if ([plain(d.facts[@"address"]) isEqual:plain(address)]) return d;
  IOBluetoothDevice *d = [self new];
  d.facts = [@{@"address": address, @"unknown": @YES} mutableCopy];
  [gDevices addObject:d];
  return d;
}
+ (NSArray *)pairedDevices { return [gDevices filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"facts.paired == YES"]]; }
- (NSString *)addressString { return self.facts[@"address"]; }
- (NSString *)name { return self.facts[@"name"]; }
- (BOOL)isPaired { return [self.facts[@"paired"] boolValue]; }
- (BOOL)isConnected { return [self.facts[@"connected"] boolValue]; }
- (uint32_t)classOfDevice { return [self.facts[@"cod"] unsignedIntValue]; }
- (uint32_t)deviceClassMajor { return self.classOfDevice >> 8 & 31; }
- (uint32_t)deviceClassMinor { return self.classOfDevice >> 2 & 63; }
- (IOReturn)openConnection:(id)target withPageTimeout:(uint16_t)slots authenticationRequired:(BOOL)authenticate
{
  logCall(@"open %@ target=%d slots=%u authenticate=%d", self.addressString, target != nil, slots, authenticate);
  if (IOReturn error = (IOReturn)[self.facts[@"openError"] longLongValue]) return error;
  self.facts[@"connected"] = @YES;
  return kIOReturnSuccess;
}
- (IOReturn)closeConnection
{
  logCall(@"close %@", self.addressString);
  self.facts[@"connected"] = @NO;
  return kIOReturnSuccess;
}
- (void)remove
{
  logCall(@"remove %@ connected=%d", self.addressString, self.isConnected);
  if (![self.facts[@"removeFails"] boolValue]) later(0.3, [=] { self.facts[@"paired"] = @NO; });
}
@end

@interface IOBluetoothHostController : NSObject
@end
@implementation IOBluetoothHostController
+ (instancetype)defaultController
{
  static IOBluetoothHostController *one = [self new];
  return one;
}
- (int)powerState { return gPower; }
@end
extern "C" int IOBluetoothPreferenceGetControllerPowerState(void) { return gPreference; }
extern "C" void IOBluetoothPreferenceSetControllerPowerState(int state)
{
  logCall(@"power %d", state);
  gPreference = state;
  if (![gScenario[@"powerStuck"] boolValue]) later(num(gScenario, @"powerSeconds", 1), [=] {
    gPower = state;
    if (!state) for (IOBluetoothDevice *d in gDevices) d.facts[@"connected"] = @NO;
  });
}

@interface IOBluetoothDevicePair : NSObject
@property(nonatomic, strong) IOBluetoothDevice *device;
@property(nonatomic, weak) id delegate;
@end
@interface NSObject (Callbacks)
- (void)devicePairingStarted:(id)sender;
- (void)devicePairingUserConfirmationRequest:(id)sender numericValue:(uint32_t)value;
- (void)devicePairingPINCodeRequest:(id)sender;
- (void)devicePairingFinished:(id)sender error:(IOReturn)error;
- (void)deviceInquiryDeviceFound:(id)sender device:(id)device;
- (void)deviceInquiryComplete:(id)sender error:(IOReturn)error aborted:(BOOL)aborted;
- (void)centralManagerDidUpdateState:(id)central;
- (void)centralManager:(id)central didDiscoverPeripheral:(id)peripheral advertisementData:(NSDictionary *)data RSSI:(NSNumber *)rssi;
- (void)centralManager:(id)central didConnectPeripheral:(id)peripheral;
- (void)centralManager:(id)central didFailToConnectPeripheral:(id)peripheral error:(NSError *)error;
- (void)centralManager:(id)central didDisconnectPeripheral:(id)peripheral error:(NSError *)error;
- (void)peripheral:(id)peripheral didDiscoverServices:(NSError *)error;
- (void)peripheral:(id)peripheral didDiscoverCharacteristicsForService:(id)service error:(NSError *)error;
- (void)peripheral:(id)peripheral didUpdateValueForCharacteristic:(id)characteristic error:(NSError *)error;
@end
@implementation IOBluetoothDevicePair
+ (instancetype)pairWithDevice:(IOBluetoothDevice *)device
{
  IOBluetoothDevicePair *p = [self new];
  p.device = device;
  return p;
}
- (IOReturn)start
{
  logCall(@"pair %@", self.device.addressString);
  later(0.2, [=] { [self.delegate devicePairingStarted:self]; });
  NSString *asks = self.device.facts[@"asks"];
  later(1, [=] {
    if ([gScenario[@"strangerAsks"] boolValue]) {   // another device's request reaches the same delegate
      IOBluetoothDevicePair *other = [IOBluetoothDevicePair pairWithDevice:[IOBluetoothDevice deviceWithAddressString:gScenario[@"stranger"]]];
      [self.delegate devicePairingUserConfirmationRequest:other numericValue:1];
      [self.delegate devicePairingPINCodeRequest:other];
    }
    if ([asks isEqual:@"confirm"]) [self.delegate devicePairingUserConfirmationRequest:self numericValue:123456];
    else if ([asks isEqual:@"pin"]) [self.delegate devicePairingPINCodeRequest:self];
    else if (![asks isEqual:@"nothing"]) [self answered:YES];
  });
  return (IOReturn)[self.device.facts[@"pairStart"] longLongValue];
}
- (void)answered:(BOOL)yes
{
  const IOReturn error = yes ? (IOReturn)[self.device.facts[@"pairError"] longLongValue] : kIOReturnNotPermitted;
  later(0.5, [=] {
    if (!error) self.device.facts[@"paired"] = @YES;
    if (!error && [self.device.facts[@"pairConnects"] boolValue]) self.device.facts[@"connected"] = @YES;
    [self.delegate devicePairingFinished:self error:error];
  });
}
- (void)stop { logCall(@"pair-stop %@", self.device.addressString); }
- (void)replyUserConfirmation:(BOOL)yes
{
  logCall(@"confirm %@ %d", self.device.addressString, yes);
  [self answered:yes];
}
- (void)replyPINCode:(size_t)length PINCode:(const uint8_t *)pin
{
  logCall(@"pin %@ %.*s", self.device.addressString, int(length), (const char *)pin);
  [self answered:YES];
}
@end

@interface IOBluetoothDeviceInquiry : NSObject
@property(nonatomic, weak) id delegate;
@property(nonatomic) BOOL updateNewDeviceNames;
@property(nonatomic) uint8_t inquiryLength;
@end
@implementation IOBluetoothDeviceInquiry
+ (instancetype)inquiryWithDelegate:(id)delegate
{
  IOBluetoothDeviceInquiry *i = [self new];
  i.delegate = delegate;
  return i;
}
- (IOReturn)start
{
  for (int pass = 1; pass <= 2; ++pass)
    later(0.5 * pass, [=] {
      for (IOBluetoothDevice *d in [gDevices copy])
        if ([d.facts[@"discoverable"] boolValue]) [self.delegate deviceInquiryDeviceFound:self device:d];
    });
  return kIOReturnSuccess;
}
- (IOReturn)stop
{
  later(0.05, [=] { [self.delegate deviceInquiryComplete:self error:kIOReturnSuccess aborted:YES]; });
  return kIOReturnSuccess;
}
@end

@interface IOBluetoothAudioManager : NSObject
@end
@implementation IOBluetoothAudioManager
+ (instancetype)sharedAudioManager { return [self new]; }
- (void)connectToAudioDevice:(IOBluetoothDevice *)device { logCall(@"audio %@", device.addressString); }
@end

// ---- the driver

#ifdef DRIVER
struct Driver {
  pianobt::StockH4 endpoint;
  pianobt::H4LeScanClamp channel;
  std::vector<uint8_t> toHost;
  uint64_t connections = 0, lengths = 0, updates = 0;
  std::vector<uint8_t> host(const std::vector<uint8_t> &frame)
  {
    uint8_t wire[512];
    size_t at = 0;
    const auto n = endpoint.next(wire, sizeof wire, channel, [&](uint8_t *to, uint32_t max) {
      const uint32_t count = uint32_t(std::min<size_t>(max, frame.size() - at));
      memcpy(to, frame.data() + at, count);
      at += count;
      return count;
    });
    return {wire, wire + n};
  }
  void controller(const std::vector<uint8_t> &event)
  {
    if (event[1] == 0x3e) {
      connections += event[3] == 1;
      lengths += event[3] == 7;
      updates += event[3] == 0x0c;
    }
    endpoint.receive(event.data(), event.size(), [&](const uint8_t *p, size_t n) {
      toHost.insert(toHost.end(), p, p + n);
      return n;
    });
  }
  void start()
  {
    controller({4, 14, 12, 1, 3, 0x20, 0, 0x3f, 0x11, 0, 0, 0, 0x65, 0, 0});   // Read Local Supported Features: not to be asked again
    host({1, 0x01, 0x20, 8, 0x1f, 0, 0, 0, 0, 0, 0, 0});
    controller({4, 14, 4, 1, 1, 0x20, 0});
  }
  // A link to a peer that can do both procedures: may bluetoothd start GATT?
  bool link(uint8_t handle, bool reports)
  {
    toHost.clear();
    controller({4, 0x3e, 19, 1, 0, handle, 0, 0, 1, 1, 2, 3, 4, 5, 6, 0x18, 0, 0, 0, 0x2a, 0, 0});
    if (reports) {
      controller({4, 0x3e, 11, 7, handle, 0, 0xfb, 0, 0x48, 8, 0xfb, 0, 0x48, 8});
      controller({4, 0x3e, 6, 0x0c, 0, handle, 0, 2, 2});
    }
    controller({4, 0x3e, 12, 4, 0, handle, 0, 0x20, 1, 0, 0, 0, 0, 0, 0});
    bool length = false, phy = false;
    for (size_t at = 0; at + 4 <= toHost.size(); at += 3 + toHost[at + 2]) {
      length |= toHost[at + 1] == 0x3e && toHost[at + 3] == 7;
      phy |= toHost[at + 1] == 0x3e && toHost[at + 3] == 0x0c;
    }
    return length && phy;
  }
};
static Driver gDriver;
#endif
static NSDictionary *driverCounters()
{
#ifdef DRIVER
  const auto &s = gDriver.endpoint.stats();
  return @{@"piano-bt-h4-le-connections": @(gDriver.connections), @"piano-bt-h4-le-length-changes": @(gDriver.lengths),
           @"piano-bt-h4-le-phy-updates": @(gDriver.updates), @"piano-bt-h4-le-ready-synth": @(s.readySynth),
           @"piano-bt-h4-le-masks": @(s.masks), @"piano-bt-h4-le-masks-patched": @(s.masksPatched),
           @"piano-bt-h4-le-mask-from": @(s.maskFrom), @"piano-bt-h4-le-mask-to": @(s.maskTo)};
#else
  return @{};
#endif
}
static NSDictionary *gPublished;   // refreshed every 5 s, as the driver does
static void publish()
{
  gPublished = driverCounters();
  later(5, publish);
}

// ---- CoreBluetooth

extern "C" {
extern NSString *const CBAdvertisementDataLocalNameKey, *const CBCentralManagerOptionShowPowerAlertKey,
    *const CBCentralManagerScanOptionAllowDuplicatesKey;
NSString *const CBAdvertisementDataLocalNameKey = @"kCBAdvDataLocalName";
NSString *const CBCentralManagerOptionShowPowerAlertKey = @"kCBInitOptionShowPowerAlert";
NSString *const CBCentralManagerScanOptionAllowDuplicatesKey = @"kCBScanOptionAllowDuplicates";
}
@interface CBUUID : NSObject
@property(nonatomic, copy) NSString *UUIDString;
@end
@implementation CBUUID
+ (instancetype)UUIDWithString:(NSString *)text
{
  CBUUID *u = [self new];
  u.UUIDString = text;
  return u;
}
- (BOOL)isEqual:(id)other { return [other isKindOfClass:[CBUUID class]] && [self.UUIDString isEqual:[other UUIDString]]; }
- (NSUInteger)hash { return self.UUIDString.hash; }
@end
@interface CBManager : NSObject
@property(nonatomic) NSInteger state;
@end
@implementation CBManager
+ (NSInteger)authorization { return NSInteger(num(gScenario, @"authorization", 3)); }
@end

static NSError *failure(id code) { return [code longValue] ? [NSError errorWithDomain:@"simulated" code:[code longValue] userInfo:nil] : nil; }
@interface SimAttribute : NSObject   // a service or a characteristic
@property(nonatomic, strong) NSDictionary *facts;
@property(nonatomic, strong) NSArray<SimAttribute *> *characteristics;
@property(nonatomic, strong) NSData *value;
@end
@implementation SimAttribute
- (CBUUID *)UUID { return [CBUUID UUIDWithString:self.facts[@"uuid"]]; }
- (NSUInteger)properties { return [self.facts[@"read"] boolValue] ? 2 : 8; }
@end
@interface SimPeripheral : NSObject
@property(nonatomic, strong) NSDictionary *facts;
@property(nonatomic, weak) id delegate;
@property(nonatomic) BOOL connected, ready;
@property(nonatomic, strong) NSArray<SimAttribute *> *services;
@end
@implementation SimPeripheral
- (NSString *)name { return self.facts[@"name"]; }
- (NSUUID *)identifier { return [[NSUUID alloc] initWithUUIDString:self.facts[@"id"]]; }
- (NSUInteger)maximumWriteValueLengthForType:(NSInteger)type { return type ? 244 : 512; }
- (void)discoverServices:(NSArray *)only
{
  if (!self.ready) return;   // bluetoothd holds GATT back
  later(0.2, [=] {
    if (!self.connected) return;
    NSMutableArray *all = [NSMutableArray array];
    for (NSDictionary *s in self.facts[@"services"]) {
      SimAttribute *a = [SimAttribute new];
      a.facts = s;
      [all addObject:a];
    }
    self.services = all;
    [self.delegate peripheral:self didDiscoverServices:failure(self.facts[@"servicesError"])];
  });
}
- (void)discoverCharacteristics:(NSArray *)only forService:(SimAttribute *)service
{
  later(0.1, [=] {
    if (!self.connected) return;
    NSMutableArray *all = [NSMutableArray array];
    for (NSDictionary *c in service.facts[@"characteristics"]) {
      SimAttribute *a = [SimAttribute new];
      a.facts = c;
      [all addObject:a];
    }
    service.characteristics = all;
    [self.delegate peripheral:self didDiscoverCharacteristicsForService:service error:failure(service.facts[@"error"])];
  });
}
- (void)readValueForCharacteristic:(SimAttribute *)c
{
  later(0.1, [=] {
    if (!self.connected) return;
    if (!c.facts[@"error"]) c.value = [NSMutableData dataWithLength:[c.facts[@"bytes"] unsignedIntegerValue]];
    [self.delegate peripheral:self didUpdateValueForCharacteristic:c error:failure(c.facts[@"error"])];
  });
}
@end

@interface CBCentralManager : CBManager
@property(nonatomic, weak) id delegate;
@property(nonatomic) BOOL scanning;
@property(nonatomic, strong) NSArray<SimPeripheral *> *all;
@end
@implementation CBCentralManager
- (instancetype)initWithDelegate:(id)delegate queue:(id)queue options:(NSDictionary *)options
{
  if (!(self = [super init])) return nil;
  self.delegate = delegate;
  NSMutableArray *all = [NSMutableArray array];
  for (NSDictionary *f in gScenario[@"le"]) {
    SimPeripheral *p = [SimPeripheral new];
    p.facts = f;
    [all addObject:p];
  }
  self.all = all;
  later(0.2, [=] {
    self.state = gPower == 1 ? 5 : 4;
    [self.delegate centralManagerDidUpdateState:self];
  });
  return self;
}
- (void)scanForPeripheralsWithServices:(NSArray *)services options:(NSDictionary *)options
{
  self.scanning = YES;
  if (!services) [self advertise];
}
- (void)advertise
{
  later(0.1, [=] {
    for (SimPeripheral *p in self.all) {
      if (!self.scanning) return;
      [self.delegate centralManager:self didDiscoverPeripheral:p
                  advertisementData:p.facts[@"advertised"] ? @{CBAdvertisementDataLocalNameKey: p.facts[@"advertised"]} : @{} RSSI:@-50];
    }
    if (self.scanning) [self advertise];
  });
}
- (void)stopScan { self.scanning = NO; }
- (void)connectPeripheral:(SimPeripheral *)p options:(NSDictionary *)options
{
  logCall(@"le-connect %@", p.facts[@"id"]);
  if ([p.facts[@"silent"] boolValue]) return;
  later(0.3, [=] {
    if (NSError *e = failure(p.facts[@"connectError"])) return [self.delegate centralManager:self didFailToConnectPeripheral:p error:e];
    p.connected = p.ready = YES;
#ifdef DRIVER
    p.ready = gDriver.link(0x40, [p.facts[@"reports"] boolValue]);
#endif
    if (p.facts[@"dropsAfter"]) later([p.facts[@"dropsAfter"] doubleValue], [=] { [self drop:p error:failure(@6)]; });
    [self.delegate centralManager:self didConnectPeripheral:p];
  });
}
- (void)drop:(SimPeripheral *)p error:(NSError *)error
{
  if (!p.connected) return;
  p.connected = NO;
  [self.delegate centralManager:self didDisconnectPeripheral:p error:error];
}
- (void)cancelPeripheralConnection:(SimPeripheral *)p
{
  logCall(@"le-cancel %@", p.facts[@"id"]);
  later(0.1, [=] { [self drop:p error:nil]; });
}
@end

// ---- IOKit: PianoBluetooth's counters, IOHIDSystem and the HID devices of the scenario

static std::vector<NSDictionary *> gEntries;   // io_object_t N is gEntries[N - 1]
struct Iterator { std::vector<io_object_t> left; };
static std::vector<Iterator> gIterators;       // io_iterator_t is 0x1000 + index
static NSArray *matching(NSDictionary *query)
{
  NSMutableArray *found = [NSMutableArray array];
  for (size_t i = 0; i < gEntries.size(); ++i)
    if (query[@"id"] ? [query[@"id"] isEqual:gEntries[i][@"id"]] : [query[@"class"] isEqual:gEntries[i][@"class"]]) [found addObject:@(i + 1)];
  return found;
}
static NSDictionary *properties(io_registry_entry_t e)
{
  if (!e || e > gEntries.size()) return nil;
  NSDictionary *d = gEntries[e - 1];
  if (![d[@"class"] isEqual:@"PianoBluetooth"]) return d[@"properties"] ?: @{};
  NSMutableDictionary *all = [gPublished mutableCopy];
  [all addEntriesFromDictionary:d[@"properties"] ?: @{}];
  return all;
}
static kern_return_t iterate(NSDictionary *query, io_iterator_t *out)
{
  Iterator it;
  for (NSNumber *n in matching(query)) it.left.push_back(n.unsignedIntValue);
  gIterators.push_back(it);
  *out = 0x1000 + io_iterator_t(gIterators.size()) - 1;
  return KERN_SUCCESS;
}
extern "C" {
const mach_port_t kIOMainPortDefault = 0;
CFMutableDictionaryRef IOServiceMatching(const char *name) { return (CFMutableDictionaryRef)CFBridgingRetain([@{@"class": @(name)} mutableCopy]); }
CFMutableDictionaryRef IORegistryEntryIDMatching(uint64_t id) { return (CFMutableDictionaryRef)CFBridgingRetain([@{@"id": @(id)} mutableCopy]); }
io_service_t IOServiceGetMatchingService(mach_port_t, CFDictionaryRef query)
{
  return [matching(CFBridgingRelease(query)).firstObject unsignedIntValue];
}
kern_return_t IOServiceGetMatchingServices(mach_port_t, CFDictionaryRef query, io_iterator_t *out) { return iterate(CFBridgingRelease(query), out); }
kern_return_t IOServiceAddMatchingNotification(IONotificationPortRef, const io_name_t type, CFDictionaryRef query, IOServiceMatchingCallback, void *,
                                               io_iterator_t *out)
{
  NSDictionary *q = CFBridgingRelease(query);
  return iterate(strcmp(type, kIOTerminatedNotification) ? q : @{}, out);
}
io_object_t IOIteratorNext(io_iterator_t i)
{
  auto &left = gIterators[i - 0x1000].left;
  if (left.empty()) return 0;
  const auto e = left.front();
  left.erase(left.begin());
  return e;
}
kern_return_t IOObjectRelease(io_object_t) { return KERN_SUCCESS; }
kern_return_t IOObjectRetain(io_object_t) { return KERN_SUCCESS; }
kern_return_t IOObjectGetClass(io_object_t e, io_name_t name)
{
  strlcpy(name, [gEntries[e - 1][@"class"] UTF8String], sizeof(io_name_t));
  return KERN_SUCCESS;
}
kern_return_t IORegistryEntryGetRegistryEntryID(io_registry_entry_t e, uint64_t *id)
{
  *id = [gEntries[e - 1][@"id"] unsignedLongLongValue];
  return KERN_SUCCESS;
}
kern_return_t IORegistryEntryGetParentEntry(io_registry_entry_t, const io_name_t, io_registry_entry_t *) { return kIOReturnNoDevice; }
CFTypeRef IORegistryEntryCreateCFProperty(io_registry_entry_t e, CFStringRef key, CFAllocatorRef, IOOptionBits)
{
  id value = properties(e)[(__bridge NSString *)key];
  return value ? CFBridgingRetain(value) : NULL;
}
kern_return_t IORegistryEntryCreateCFProperties(io_registry_entry_t e, CFMutableDictionaryRef *out, CFAllocatorRef, IOOptionBits)
{
  *out = (CFMutableDictionaryRef)CFBridgingRetain([properties(e) mutableCopy]);
  return KERN_SUCCESS;
}
IONotificationPortRef IONotificationPortCreate(mach_port_t) { return (IONotificationPortRef)1; }
void IONotificationPortDestroy(IONotificationPortRef) {}
CFRunLoopSourceRef IONotificationPortGetRunLoopSource(IONotificationPortRef)
{
  static CFRunLoopSourceContext none = {};
  static CFRunLoopSourceRef source = CFRunLoopSourceCreate(NULL, 0, &none);
  return source;
}
IOHIDDeviceRef IOHIDDeviceCreate(CFAllocatorRef, io_service_t e) { return (IOHIDDeviceRef)CFBridgingRetain(gEntries[e - 1]); }
IOReturn IOHIDDeviceOpen(IOHIDDeviceRef device, IOOptionBits options)
{
  logCall(@"hid-open %@ options=%u", ((__bridge NSDictionary *)(void *)device)[@"id"], options);
  return kIOReturnSuccess;
}
IOReturn IOHIDDeviceClose(IOHIDDeviceRef, IOOptionBits) { return kIOReturnSuccess; }
void IOHIDDeviceRegisterInputValueCallback(IOHIDDeviceRef, IOHIDValueCallback, void *) {}
void IOHIDDeviceScheduleWithRunLoop(IOHIDDeviceRef, CFRunLoopRef, CFStringRef) {}
void IOHIDDeviceUnscheduleFromRunLoop(IOHIDDeviceRef, CFRunLoopRef, CFStringRef) {}
IOHIDElementRef IOHIDValueGetElement(IOHIDValueRef) { return NULL; }
CFIndex IOHIDValueGetIntegerValue(IOHIDValueRef) { return 0; }
uint32_t IOHIDElementGetUsage(IOHIDElementRef) { return 0; }
uint32_t IOHIDElementGetUsagePage(IOHIDElementRef) { return 0; }

// ---- CoreAudio and the player

static NSDictionary *audioDevice(AudioObjectID id)
{
  for (NSDictionary *d in gScenario[@"audio"]) if ([d[@"id"] unsignedIntValue] == id && gNow - 800000000 >= num(d, @"appears")) return d;
  return nil;
}
OSStatus AudioObjectGetPropertyData(AudioObjectID object, const AudioObjectPropertyAddress *a, UInt32, const void *, UInt32 *size, void *out)
{
  NSDictionary *d = audioDevice(object);
  if (a->mSelector == kAudioHardwarePropertyDevices) {
    UInt32 n = 0;
    for (NSDictionary *each in gScenario[@"audio"]) if (audioDevice([each[@"id"] unsignedIntValue])) ((AudioDeviceID *)out)[n++] = [each[@"id"] unsignedIntValue];
    *size = n * sizeof(AudioDeviceID);
  } else if (a->mSelector == kAudioHardwarePropertyDefaultOutputDevice) {
    *(AudioDeviceID *)out = [gScenario[@"defaultOutput"] unsignedIntValue];
  } else if (a->mSelector == kAudioDevicePropertyTransportType && d) {
    *(UInt32 *)out = [d[@"bluetooth"] boolValue] ? kAudioDeviceTransportTypeBluetooth : kAudioDeviceTransportTypeBuiltIn;
  } else if (a->mSelector == kAudioDevicePropertyDeviceUID && d) {
    *(CFStringRef *)out = (CFStringRef)CFBridgingRetain(d[@"uid"]);
  } else if (a->mSelector == kAudioDevicePropertyStreamConfiguration && d) {
    auto *list = (AudioBufferList *)out;
    list->mNumberBuffers = 1;
    list->mBuffers[0].mNumberChannels = [d[@"channels"] unsignedIntValue];
  } else {
    return kAudioHardwareBadObjectError;
  }
  return noErr;
}
OSStatus AudioObjectGetPropertyDataSize(AudioObjectID, const AudioObjectPropertyAddress *a, UInt32, const void *, UInt32 *size)
{
  *size = a->mSelector == kAudioDevicePropertyStreamConfiguration ? sizeof(AudioBufferList) : UInt32([gScenario[@"audio"] count] * sizeof(AudioDeviceID));
  return noErr;
}
OSStatus AudioObjectSetPropertyData(AudioObjectID, const AudioObjectPropertyAddress *a, UInt32, const void *, UInt32, const void *in)
{
  const AudioDeviceID id = *(const AudioDeviceID *)in;
  logCall(@"default-output %u", id);
  if (a->mSelector != kAudioHardwarePropertyDefaultOutputDevice || [gScenario[@"outputRefused"] boolValue]) return kAudioHardwareIllegalOperationError;
  gScenario[@"defaultOutput"] = @(id);
  return noErr;
}
int posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *, const posix_spawnattr_t *, char *const argv[], char *const[])
{
  NSData *wav = [NSData dataWithContentsOfFile:@(argv[1])];
  const auto *b = (const uint8_t *)wav.bytes;
  uint32_t rate = 0, bytes = 0, crossings = 0;
  int16_t top = 0;
  if (wav.length > 44) {
    memcpy(&rate, b + 24, 4);
    memcpy(&bytes, b + 40, 4);
    const auto *v = (const int16_t *)(b + 44);
    for (uint32_t i = 1; i < (wav.length - 44) / 2; ++i) {
      crossings += v[i - 1] < 0 && v[i] >= 0;
      top = MAX(top, v[i]);
    }
  }
  logCall(@"play %s output=%@ rate=%u bytes=%u whole=%d periods=%u peak=%d", path, gScenario[@"defaultOutput"], rate, bytes,
          wav.length == 44 + (size_t)bytes, crossings, top);
  gScenario[@"played"] = @(argv[1]);
  *pid = 4242;
  return 0;
}
pid_t waitpid(pid_t pid, int *status, int)
{
  *status = [gScenario[@"player"] intValue] << 8;
  return pid;
}
}

// ---- the virtual clock and the ends of a run

static void replace(Class c, SEL name, id block) { class_replaceMethod(c, name, imp_implementationWithBlock(block), method_getTypeEncoding(class_getInstanceMethod(c, name))); }
static void finish()
{
  @autoreleasepool {
    NSMutableArray *devices = [NSMutableArray array];
    for (IOBluetoothDevice *d in gDevices) if (!d.facts[@"unknown"]) [devices addObject:d.facts];
    NSDictionary *state = @{@"calls": gLog, @"devices": devices, @"power": @(gPower), @"seconds": @(gNow - 800000000),
                            @"defaultOutput": gScenario[@"defaultOutput"] ?: @0, @"played": gScenario[@"played"] ?: @""};
    NSString *path = [@(getenv("PIANO_BT_SIM")) stringByAppendingString:@".out"];
    [[NSJSONSerialization dataWithJSONObject:state options:0 error:NULL] writeToFile:path atomically:YES];
  }
}
static bool begin()
{
  @autoreleasepool {
    gLog = [NSMutableArray array];
    gDevices = [NSMutableArray array];
    const char *path = getenv("PIANO_BT_SIM");
    NSData *data = path ? [NSData dataWithContentsOfFile:@(path)] : nil;
    gScenario = data ? [NSJSONSerialization JSONObjectWithData:data options:NSJSONReadingMutableContainers error:NULL] : nil;
    if (!gScenario) {
      fputs("simulated-bluetooth: no scenario\n", stderr);
      _exit(99);
    }
    gPower = gPreference = int(num(gScenario, @"power", 1));
    for (NSMutableDictionary *f in gScenario[@"devices"]) {
      IOBluetoothDevice *d = [IOBluetoothDevice new];
      d.facts = f;
      [gDevices addObject:d];
    }
    if (![gScenario[@"noDriver"] boolValue]) gEntries.push_back(@{@"class": @"PianoBluetooth", @"id": @1, @"properties": gScenario[@"counters"] ?: @{}});
    gEntries.push_back(@{@"class": @"IOHIDSystem", @"id": @2, @"properties": @{@"HIDIdleTime": @5000000000}});
    for (NSDictionary *h in gScenario[@"hid"]) gEntries.push_back(@{@"class": @"IOHIDDevice", @"id": h[@"id"], @"properties": h[@"properties"]});
#ifdef DRIVER
    gDriver.start();
#endif
    publish();
    NSDate *some = [NSDate dateWithTimeIntervalSinceReferenceDate:gNow];
    const auto at = ^NSDate *(double t) { return [NSDate dateWithTimeIntervalSinceReferenceDate:t]; };
    replace(object_getClass([NSDate class]), @selector(date), ^NSDate *(id) { return at(gNow); });
    replace(object_getClass([NSDate class]), @selector(dateWithTimeIntervalSinceNow:), ^NSDate *(id, double s) { return at(gNow + s); });
    for (Class c : {[NSDate class], object_getClass(some)})
      replace(c, @selector(timeIntervalSinceNow), ^double(NSDate *d) { return d.timeIntervalSinceReferenceDate - gNow; });
    replace(object_getClass([NSThread class]), @selector(sleepForTimeInterval:), ^(id, double s) { advanceTo(gNow + s); });
    replace([NSRunLoop class], @selector(runUntilDate:), ^(id, NSDate *d) { advanceTo(d.timeIntervalSinceReferenceDate); });
    atexit(finish);
  }
  return true;
}
static const bool gBegun __attribute__((used)) = begin();   // the last of this file's globals, before main
