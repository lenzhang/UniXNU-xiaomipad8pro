// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4 tests/metal/conformance/main.mm
// One exact ordinary ID per shard. The parent never opens a Metal device.
#import "Case.h"
#import "Gpu.h"
#import "Runner.h"
#import "MetalDevice.h"

#include <mach/mach_error.h>
#include <algorithm>
#include <map>
#include <tuple>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

namespace {

constexpr int channelDescriptor = 4;                       // a partner's end of its channel

bool isPeer;
const char *program;

std::map<std::string, Part> &parts() {
    static std::map<std::string, Part> all;
    return all;
}

NSString *formatted(NSString *format, va_list arguments) {
    return [[NSString alloc] initWithFormat:format arguments:arguments];
}

[[noreturn]] void end(Report kind, NSString *message) {
    // The parent owns the terminal record. A peer's diagnostics travel on
    // the same pipe, and its missing completion also invalidates the case.
    report(isPeer ? Mismatched : kind, message.UTF8String);
    _exit(kind == Unsupported ? 0 : 1);
}

// Runs the body with the device open, and ends this process: nothing a driver does at exit is a case's business.
[[noreturn]] void runHere(void (^body)(void)) {
    @autoreleasepool {
        @try {
            device = openMetalDevice();
            if (!device) end(Unavailable, @"no Metal device");
            queue = [device newCommandQueue];
            requireAPI(queue, @"the device made no command queue");
            body();
        } @catch (NSException *exception) {
            fail(@"%@", exception.reason ?: exception.name);
        }
    }
    report(isPeer ? PeerFinished : Passed, "");
    _exit(0);
}

[[noreturn]] void runPart(const char *name) {
    isPeer = true;
    mach_port_array_t registered;
    mach_msg_type_number_t count = 0;
    if (mach_ports_lookup(mach_task_self(), &registered, &count) != KERN_SUCCESS || !count || !MACH_PORT_VALID(registered[0]))
        end(Unavailable, @"missing partner port");
    std::vector<mach_port_t> ports(registered, registered + count);
    runHere(^{ parts().at(name)(Channel{channelDescriptor}, ports); });
}

int run(const Case &test) {
    printf("@@CASE %s\n", test.name);
    fflush(stdout);
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    Outcome result = runApart({program, "--case", test.name}, test.seconds);
    auto elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
    // JSON quotes preserve embedded newlines and keep a diagnostic from
    // looking like another result in the matrix transport.
    NSString *reason = @(result.reason.c_str()) ?: @"non-UTF8 diagnostic";
    NSData *quoted = [NSJSONSerialization dataWithJSONObject:reason options:NSJSONWritingFragmentsAllowed error:nil];
    printf("@@RESULT %s status=%s ms=%llu seconds=%d support=%s msg=", test.name, result.disposition.c_str(),
           static_cast<unsigned long long>(elapsed / NSEC_PER_MSEC), test.seconds, result.support.c_str());
    fwrite(quoted.bytes, 1, quoted.length, stdout);
    putchar('\n');
    return result.disposition == "ok" || result.disposition == "unsupported" ? 0 : 1;
}

}  // namespace

bool advertised(bool answer) {
    report(answer ? AnswerYes : AnswerNo, "");
    return answer;
}

void optionalProbe() { report(OptionalProbe, ""); }

void fail(NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    end(Failed, formatted(format, arguments));
}

void unsupported(NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    end(Unsupported, formatted(format, arguments));
}

void refused(NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    end(Refused, formatted(format, arguments));
}

void mismatch(NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    report(Mismatched, formatted(format, arguments).UTF8String);
    va_end(arguments);
}

void Channel::send(uint64_t value) const {
    require(write(descriptor, &value, sizeof value) == sizeof value, @"the other process is gone");
}

uint64_t Channel::receive() const {
    uint64_t value;
    require(read(descriptor, &value, sizeof value) == sizeof value, @"the other process is gone");
    return value;
}

PartnerEntry::PartnerEntry(const char *name, Part part) { parts()[name] = part; }

Partner::Partner(const char *part, const std::vector<mach_port_t> &ports) {
    int ends[2];
    require(!socketpair(AF_UNIX, SOCK_STREAM, 0, ends), @"socketpair: %s", strerror(errno));
    // A spawned task inherits its parent's registered ports.
    kern_return_t registered = mach_ports_register(mach_task_self(), const_cast<mach_port_t *>(ports.data()), mach_msg_type_number_t(ports.size()));
    require(!registered, @"the ports cannot be handed on: %s", mach_error_string(registered));
    report(PeerStarted, "");
    int error = spawn({program, "--part", part}, {{ends[1], channelDescriptor}}, false, &process);
    require(!error, @"spawning %s: %s", part, strerror(error));
    close(ends[1]);
    channel.descriptor = ends[0];
}

void Partner::finish() {
    int status;
    require(waitpid(process, &status, 0) == process, @"partner wait failed: %s", strerror(errno));
    close(channel.descriptor);
    if (WIFSIGNALED(status)) end(PeerCrashed, @(strsignal(WTERMSIG(status))));
    require(WIFEXITED(status) && !WEXITSTATUS(status), @"the other process failed");
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "--list")) {
            std::sort(cases().begin(), cases().end(), [](const Case &a, const Case &b) {
                return std::tie(a.file, a.line) < std::tie(b.file, b.line);
            });
            for (const Case &test : cases()) printf("@@LIST %s %d\n", test.name, test.seconds);
            return 0;
        }
        if (argc != 3) return 2;
        program = NSBundle.mainBundle.executablePath.UTF8String;
        signal(SIGPIPE, SIG_IGN);
        std::string_view mode(argv[1]);
        if (mode == "--part" && parts().contains(argv[2])) runPart(argv[2]);
        const Case *test = selectCase(argv[2]);
        if (!test) return 2;
        if (mode == "--run") return run(*test);
        if (mode == "--case") runHere(^{ test->run(); });
        return 2;
    }
}
