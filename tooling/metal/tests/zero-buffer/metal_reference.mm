/* SPDX-License-Identifier: GPL-2.0-or-later */
/* W-258: what Apple's own Metal answers to the requests direct_replay.mm sends (public API only, on this Mac's GPU). */
#import <Metal/Metal.h>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

int main()
{
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            std::puts("SKIP: no Metal device");
            return 77;
        }
        std::printf("%s, %s\n", device.name.UTF8String, NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String);
        void* pages = nullptr;
        if (posix_memalign(&pages, 16384, 32768))
            return 1;
        __block int freed = 0;
        bool empty = true;
        const struct { const char* name; void* address; NSUInteger length; } rows[] = {
            {"set,0", pages, 0}, {"set+1,0", (char*)pages + 1, 0}, {"null,0", nullptr, 0}, {"null,16384", nullptr, 16384},
            {"set,1", pages, 1}, {"set,16383", pages, 16383}, {"set,16384", pages, 16384}, {"set,16385", pages, 16385},
            {"set,to the end + 1", pages, UINTPTR_MAX - (uintptr_t)pages + 1}, {"set,max", pages, NSUIntegerMax}};
        for (const auto& row : rows) {
            freed = 0;
            bool made;
            @autoreleasepool {
                made = [device newBufferWithBytesNoCopy:row.address length:row.length options:MTLResourceStorageModeShared
                                            deallocator:^(void*, NSUInteger) { ++freed; }] != nil;
            }
            std::printf("no-copy %-18s -> %s, deallocator runs %d\n", row.name, made ? "buffer" : "nil", freed);
            if (!row.length)
                empty = empty && !made && !freed;
        }
        for (NSUInteger length : {0ul, 1ul})
            std::printf("newBufferWithLength:%lu -> %s\n", length, [device newBufferWithLength:length options:0] ? "buffer" : "nil");
        free(pages);
        std::puts(empty ? "PASS: an empty no-copy request is nil and its deallocator never runs" : "FAIL: an empty request made a buffer");
        return empty ? 0 : 1;
    }
}
