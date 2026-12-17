/* SPDX-License-Identifier: MIT */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "DirectSelectorTrace.inc"

@interface PianoTraceOffFixture : NSObject
- (id)name;
@end
@implementation PianoTraceOffFixture
- (id)name { return @"off"; }
@end

struct PianoTraceBigReturn { uint64_t words[8]; };

@interface PianoTraceFixture : NSObject
- (id)name;
- (id)nilOnly;
- (id)nilWithValue:(NSUInteger)value error:(NSError**)error;
- (double)multiply:(double)value by:(double)factor;
- (MTLSize)sizeWithA:(NSUInteger)a b:(NSUInteger)b c:(NSUInteger)c d:(NSUInteger)d
                    e:(NSUInteger)e f:(NSUInteger)f g:(NSUInteger)g h:(NSUInteger)h;
- (PianoTraceBigReturn)bigReturn:(uint64_t)value;
@end
@implementation PianoTraceFixture
- (id)name { return @"trace-fixture"; }
- (id)nilOnly { return nil; }
- (id)nilWithValue:(NSUInteger)value error:(NSError**)error
{
    if (error)
        *error = [NSError errorWithDomain:@"PianoTraceFixture" code:NSInteger(value) userInfo:nil];
    return nil;
}
- (double)multiply:(double)value by:(double)factor { return value * factor; }
- (MTLSize)sizeWithA:(NSUInteger)a b:(NSUInteger)b c:(NSUInteger)c d:(NSUInteger)d
                    e:(NSUInteger)e f:(NSUInteger)f g:(NSUInteger)g h:(NSUInteger)h
{
    return MTLSizeMake(a + b + c + d, e + f, g + h);
}
- (PianoTraceBigReturn)bigReturn:(uint64_t)value
{
    PianoTraceBigReturn result{};
    for (unsigned i = 0; i < 8; ++i)
        result.words[i] = value + i;
    return result;
}
@end

static void require(bool condition, const char* message)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL selector trace: %s\n", message);
        std::exit(1);
    }
}

int main()
{
    @autoreleasepool {
        unsetenv("PIANO_DIRECT_TRACE_SELECTORS");
        Class off = PianoTraceOffFixture.class;
        const IMP original = class_getMethodImplementation(off, @selector(name));
        installDirectSelectorTrace(off);
        require(class_getMethodImplementation(off, @selector(name)) == original,
                "disabled install replaced a method");
        require([[[PianoTraceOffFixture alloc] init].name isEqual:@"off"], "disabled call");
        require(directSelectorTraceEntries.load() == 0, "disabled install logged");

        setenv("PIANO_DIRECT_TRACE_SELECTORS", "1", 1);
        installDirectSelectorTrace(PianoTraceFixture.class);
        auto* fixture = [PianoTraceFixture new];
        const auto entriesBeforeNames = directSelectorTraceEntries.load();
        require([fixture.name isEqual:@"trace-fixture"], "first object return");
        require([fixture.name isEqual:@"trace-fixture"], "second object return");
        require(directSelectorTraceEntries.load() == entriesBeforeNames + 1,
                "class/selector entry was not once-only");
        const auto nameImplementation = (id (*)(id, SEL))[fixture methodForSelector:@selector(name)];
        require([nameImplementation(fixture, nullptr) isEqual:@"trace-fixture"],
                "runtime IMP invocation with null _cmd");

        require([fixture respondsToSelector:@selector(name)], "responds answer");
        require([fixture respondsToSelector:@selector(nilOnly)], "second responds answer");
        require([fixture conformsToProtocol:@protocol(NSObject)], "conforms answer");
        require(directSelectorTraceQueries.load() == 3, "query answers were not all logged");

        require(fixture.nilOnly == nil, "nil-only return");
        require(directSelectorTraceNilReturns.load() == 1, "nil-only count");
        NSError* error = nil;
        require([fixture nilWithValue:47 error:&error] == nil, "nil error return");
        require(error != nil && error.code == 47, "error out argument changed");
        require(directSelectorTraceNilReturns.load() == 2, "second nil return was not logged");
        require(directSelectorTraceErrors.load() == 1, "NSError result was not logged");

        require([fixture multiply:3.5 by:2.0] == 7.0, "vector argument/return");
        const MTLSize size = [fixture sizeWithA:1 b:2 c:3 d:4 e:5 f:6 g:7 h:8];
        require(size.width == 10 && size.height == 11 && size.depth == 15,
                "stack arguments or multi-register struct return");
        const auto big = [fixture bigReturn:100];
        for (unsigned i = 0; i < 8; ++i)
            require(big.words[i] == 100 + i, "indirect struct return");
        puts("PASS selector trace: off cost, once-only calls, query answers, nil/error, arm64 ABI");
    }
    return 0;
}
