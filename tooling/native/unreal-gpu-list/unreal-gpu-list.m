// SPDX-License-Identifier: GPL-2.0-or-later
// unreal-gpu-list: the GPUs of this Mac as Unreal Engine lists them, and whether the Metal device is among them (W-648).
//
//   clang -fobjc-arc -arch arm64 -mmacosx-version-min=13.0 unreal-gpu-list.m -framework Foundation -framework IOKit -framework Metal -o unreal-gpu-list
//   ./unreal-gpu-list                  this machine
//   ./unreal-gpu-list --nodes F.json   saved nodes (the host test)
//
// Unreal (4.27 to 5.8, Apple silicon): every service of the class AppleARMIODevice whose own "device_type" is data that begins with
// "sgx"; below it the first child whose own "IOMatchCategory" is the string "IOAccelerator"; from that child's own properties the
// plugin's name (without one the GPU is left out), vendor-id (data), model (a string), the OpenGL bundle and the bundle identifier, and
// its registry entry ID. Its Metal setup then uses the first entry without a look at the count, so an empty list ends the game.
// Written from that description; no code of the engine.
// Exit 0: there is a GPU, it is complete, and the default Metal device is that entry. 1: a game would end or know less. 2: usage.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <string.h>

// A registry node as {"classes": [...], "id": n, "properties": {...}, "children": [...]}, from the registry or from a file.
static NSDictionary *liveNode(io_registry_entry_t entry, NSString *matched, BOOL children)
{
    CFMutableDictionaryRef properties = NULL;
    uint64_t identifier = 0;
    IORegistryEntryGetRegistryEntryID(entry, &identifier);
    IORegistryEntryCreateCFProperties(entry, &properties, kCFAllocatorDefault, kNilOptions);
    NSMutableArray *below = [NSMutableArray array];
    io_iterator_t iterator = IO_OBJECT_NULL;
    if (children && IORegistryEntryGetChildIterator(entry, kIOServicePlane, &iterator) == KERN_SUCCESS) {
        for (io_registry_entry_t child; (child = IOIteratorNext(iterator)); IOObjectRelease(child))
            [below addObject:liveNode(child, @"", NO)];
        IOObjectRelease(iterator);
    }
    return @{@"classes": @[matched], @"id": @(identifier), @"children": below,
             @"properties": properties ? CFBridgingRelease(properties) : @{}};
}

static NSArray *liveNodes(NSString *name)
{
    NSMutableArray *nodes = [NSMutableArray array];
    io_iterator_t iterator = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(name.UTF8String), &iterator) != KERN_SUCCESS) return nodes;
    for (io_service_t service; (service = IOIteratorNext(iterator)); IOObjectRelease(service))
        [nodes addObject:liveNode(service, name, YES)];
    IOObjectRelease(iterator);
    return nodes;
}

// JSON has no data type: {"data": "73677800"} stands for one.
static id fromJson(id value)
{
    if ([value isKindOfClass:NSArray.class]) {
        NSMutableArray *out = [NSMutableArray array];
        for (id item in value) [out addObject:fromJson(item)];
        return out;
    }
    if (![value isKindOfClass:NSDictionary.class]) return value;
    NSString *hex = value[@"data"];
    if ([value count] == 1 && [hex isKindOfClass:NSString.class]) {
        NSMutableData *data = [NSMutableData data];
        for (NSUInteger at = 0; at + 2 <= hex.length; at += 2) {
            const uint8_t byte = (uint8_t)strtoul([hex substringWithRange:NSMakeRange(at, 2)].UTF8String, NULL, 16);
            [data appendBytes:&byte length:1];
        }
        return data;
    }
    NSMutableDictionary *out = [NSMutableDictionary dictionary];
    for (NSString *key in value) out[key] = fromJson(value[key]);
    return out;
}

static id typed(NSDictionary *properties, NSString *key, Class kind)
{
    id value = properties[key];
    return [value isKindOfClass:kind] ? value : nil;
}

static NSArray *gpus(NSArray *nodes)
{
    NSMutableArray *list = [NSMutableArray array];
    for (NSDictionary *node in nodes) {
        if (![node[@"classes"] containsObject:@"AppleARMIODevice"]) continue;
        NSData *type = typed(node[@"properties"], @"device_type", NSData.class);
        if (type.length < 3 || strncasecmp(type.bytes, "sgx", 3)) continue;
        for (NSDictionary *child in node[@"children"]) {
            NSDictionary *own = child[@"properties"];
            if (![typed(own, @"IOMatchCategory", NSString.class) isEqual:@"IOAccelerator"]) continue;
            NSMutableDictionary *gpu = [NSMutableDictionary dictionaryWithObject:child[@"id"] forKey:@"id"];
            NSData *vendor = typed(own, @"vendor-id", NSData.class);
            uint32_t number = 0;
            if (vendor.length >= sizeof number) memcpy(&number, vendor.bytes, sizeof number);
            gpu[@"vendor"] = @(number);
            gpu[@"plugin"] = typed(own, @"MetalPluginName", NSString.class);
            gpu[@"gl"] = typed(own, @"IOGLBundleName", NSString.class);
            gpu[@"bundle"] = typed(own, @"CFBundleIdentifier", NSString.class);
            gpu[@"model"] = typed(own, @"model", NSString.class);
            if (gpu[@"plugin"]) [list addObject:gpu];
            break;
        }
    }
    return list;
}

int main(int argc, const char **argv)
{
    @autoreleasepool {
        NSArray *nodes;
        NSString *name;
        NSNumber *registryID;
        if (argc == 1) {
            nodes = liveNodes(@"AppleARMIODevice");
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            name = device.name;
            registryID = device ? @(device.registryID) : nil;
            printf("AppleARMIODevice services: %lu\n", (unsigned long)nodes.count);
            if (device)
                printf("Metal device: %s, registry ID %#llx, unified memory %d, working set %llu MiB\n",
                       name.UTF8String, device.registryID, device.hasUnifiedMemory,
                       device.recommendedMaxWorkingSetSize >> 20);
        } else if (argc == 3 && !strcmp(argv[1], "--nodes")) {
            NSData *data = [NSData dataWithContentsOfFile:@(argv[2])];
            NSDictionary *saved = data ? fromJson([NSJSONSerialization JSONObjectWithData:data options:0 error:nil]) : nil;
            nodes = saved[@"nodes"];
            name = saved[@"metal"][@"name"];
            registryID = saved[@"metal"][@"registryID"];
            if (!nodes || !name || !registryID) {
                fprintf(stderr, "%s: no nodes or no Metal device in it\n", argv[2]);
                return 2;
            }
        } else {
            fprintf(stderr, "usage: unreal-gpu-list [--nodes FILE.json]\n");
            return 2;
        }

        NSArray *list = gpus(nodes);
        if (!list.count) {
            printf("FAIL: Unreal finds no GPU: its games end while they set Metal up (they read address 0x28)\n");
            return 1;
        }
        int problems = 0;
        NSDictionary *mine = nil;
        for (NSDictionary *gpu in list) {
            printf("GPU: %s, vendor %#x, plugin %s, OpenGL %s, kext %s, registry ID %#llx\n",
                   [gpu[@"model"] ?: @"(no model)" UTF8String], [gpu[@"vendor"] unsignedIntValue], [gpu[@"plugin"] UTF8String],
                   [gpu[@"gl"] ?: @"(none)" UTF8String], [gpu[@"bundle"] ?: @"(none)" UTF8String], [gpu[@"id"] unsignedLongLongValue]);
            if (![gpu[@"vendor"] unsignedIntValue]) ++problems, printf("FAIL: the accelerator has no vendor-id of its own\n");
            if (!gpu[@"model"]) ++problems, printf("FAIL: the accelerator has no model of its own\n");
            if (registryID && [gpu[@"id"] isEqual:registryID]) mine = gpu;
        }
        if (!registryID) ++problems, printf("FAIL: no Metal device\n");
        else if (!mine) ++problems, printf("FAIL: the Metal device %#llx is not in the list\n", registryID.unsignedLongLongValue);
        else if (mine[@"model"] && ![mine[@"model"] isEqual:name])
            ++problems, printf("FAIL: the model is not the Metal device's name, %s\n", name.UTF8String);
        // Unreal takes the memory size from the list only when the vendor is the one it derives from the device's name.
        if (mine && [name containsString:@"Apple"] && [mine[@"vendor"] unsignedIntValue] != 0x106b)
            printf("note: the vendor is not Apple's: Unreal does not take the size of the GPU's memory from the list (its log says "
                   "\"failed to match Metal\") and uses its fixed texture pool\n");
        if (problems) return 1;
        printf("PASS: %lu GPU(s), the Metal device is one of them\n", (unsigned long)list.count);
        return 0;
    }
}
