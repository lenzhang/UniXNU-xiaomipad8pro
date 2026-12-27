/* SPDX-License-Identifier: MIT */
// The conformance cases of tooling/conformance/direct-metal on the installed plug-in's own code over the host
// transport. The simulated kernel runs no shaders, so a wrong pixel says nothing here; a refusal, a nil object, a
// failed command buffer or a crash does: none of them waits for a GPU.
//
//   replay BUNDLE --list
//   replay BUNDLE CASE      one line: "<case> <success|unsupported|pixels|refused|unavailable> <reason>"
#import "Case.h"
#import "Gpu.h"
#include "DirectBundleHost.hpp"

#include <algorithm>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <tuple>
#include <unistd.h>

@interface NSObject (SlimCorePrincipal)
- (id)initWithAcceleratorPort:(unsigned)port;
@end

namespace {

const char* running = "";
std::mutex lock;
NSMutableArray<NSString*>* wrong;

NSString* formatted(NSString* format, va_list arguments)
{
    return [[NSString alloc] initWithFormat:format arguments:arguments];
}

[[noreturn]] void end(const char* outcome, NSString* reason)
{
    std::lock_guard guard(lock);
    NSString* line = [reason stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
    printf("%s %s %s\n", running, outcome, line.UTF8String ?: "");
    fflush(stdout);
    _exit(0);
}

template<class Fn> Fn symbol(const char* name)
{
    void* address = dlsym(RTLD_DEFAULT, name);
    if (!address)
        end("unavailable", @(name));
    return reinterpret_cast<Fn>(address);
}

} // namespace

bool advertised(bool answer) { return answer; }
void optionalProbe() {}
void fail(NSString* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    end("pixels", formatted(format, arguments));
}
void unsupported(NSString* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    end("unsupported", formatted(format, arguments));
}
void refused(NSString* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    end("refused", formatted(format, arguments));
}
void mismatch(NSString* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    NSString* reason = formatted(format, arguments);
    std::lock_guard guard(lock);
    [wrong addObject:reason];
}
void Channel::send(uint64_t) const { end("unavailable", @"a second process"); }
uint64_t Channel::receive() const { end("unavailable", @"a second process"); }
Partner::Partner(const char*, const std::vector<mach_port_t>&) { end("unavailable", @"a second process"); }
void Partner::finish() {}
PartnerEntry::PartnerEntry(const char*, Part) {}

int main(int argc, char** argv)
{
    @autoreleasepool {
        if (argc != 3)
            return 2;
        if (!strcmp(argv[2], "--list")) {
            std::sort(cases().begin(), cases().end(), [](const Case& a, const Case& b) {
                return std::tie(a.file, a.line) < std::tie(b.file, b.line);
            });
            for (const Case& test : cases())
                puts(test.name);
            return 0;
        }
        const Case* test = selectCase(argv[2]);
        if (!test)
            return 2;
        running = test->name;
        wrong = [NSMutableArray new];
        // The real superclass (_MTLDevice), as an application gets it.
        if (!symbol<decltype(&::dmHostSetup)>("dmHostSetup")(DirectHostMode::native, 0, false))
            end("unavailable", @"the simulated kernel");
        NSString* executable = [@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
        if (!dlopen(executable.fileSystemRepresentation, RTLD_LOCAL | RTLD_NOW))
            end("unavailable", @(dlerror()));
        Class principal = NSClassFromString(@"NativeAdrenoMetalDevice");
        device = [[principal alloc] initWithAcceleratorPort:hostService];
        queue = [device newCommandQueue];
        if (!queue)
            end("unavailable", @"no device or no queue");
        @try {
            test->run();
        } @catch (NSException* exception) {
            end("refused", exception.reason ?: exception.name);
        }
        if (wrong.count)
            end("pixels", [wrong componentsJoinedByString:@" | "]);
        end("success", @"");
    }
}
