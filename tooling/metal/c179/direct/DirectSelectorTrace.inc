/* SPDX-License-Identifier: MIT */
// Process-local Core Image/CoreVideo/MPS selector census. Disabled means that
// no method is replaced and no call pays a tracing branch.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <os/log.h>
#if __has_include(<ptrauth.h>)
#include <ptrauth.h>
#else
#define ptrauth_strip(value, key) (value)
#define ptrauth_sign_unauthenticated(value, key, data) (value)
#endif

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <utility>
#include <vector>

struct DirectSelectorTraceRecord {
    IMP original; // The arm64 trampoline depends on this being first.
    Class tracedClass;
    SEL selector;
    int errorArgument = -1; // Explicit argument ordinal; x2 is ordinal zero.
    bool objectReturn = false;
    enum Query { none, responds, conforms } query = none;
};

static std::atomic<uint64_t> directSelectorTraceEntries{0};
static std::atomic<uint64_t> directSelectorTraceQueries{0};
static std::atomic<uint64_t> directSelectorTraceNilReturns{0};
static std::atomic<uint64_t> directSelectorTraceErrors{0};
static thread_local bool directSelectorTraceDetail;

static bool directSelectorTraceRequested()
{
    const char* enabled = std::getenv("PIANO_DIRECT_TRACE_SELECTORS");
    return enabled && std::strcmp(enabled, "1") == 0;
}

static std::mutex& directSelectorTraceMutex()
{
    [[clang::no_destroy]] static std::mutex mutex;
    return mutex;
}
static std::vector<DirectSelectorTraceRecord*>& directSelectorTraceRecords()
{
    [[clang::no_destroy]] static std::vector<DirectSelectorTraceRecord*> records;
    return records;
}
static std::set<std::pair<Class, SEL>>& directSelectorTraceSeen()
{
    [[clang::no_destroy]] static std::set<std::pair<Class, SEL>> seen;
    return seen;
}

static void directSelectorTraceEmit(os_log_type_t type, const char* format, ...)
{
    char message[1536];
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(message, sizeof(message), format, arguments);
    va_end(arguments);
    static os_log_t log = os_log_create("com.unixnu.piano.direct", "trace");
    os_log_with_type(log, type, "%{public}s", message);
    std::fprintf(stderr, "%s\n", message);
}

static DirectSelectorTraceRecord* directSelectorTraceFind(Class cls, SEL selector)
{
    for (Class candidate = cls; candidate; candidate = class_getSuperclass(candidate))
        for (const auto* record : directSelectorTraceRecords())
            if (record->tracedClass == candidate && record->selector == selector)
                return const_cast<DirectSelectorTraceRecord*>(record);
    return nullptr;
}

extern "C" void piano_direct_selector_trace_log_before(DirectSelectorTraceRecord* record, id self)
{
    if (!record || directSelectorTraceDetail)
        return;
    std::lock_guard lock(directSelectorTraceMutex());
    if (record->query != DirectSelectorTraceRecord::none ||
        !directSelectorTraceSeen().insert({object_getClass(self), record->selector}).second)
        return;
    directSelectorTraceEntries.fetch_add(1, std::memory_order_relaxed);
    directSelectorTraceEmit(OS_LOG_TYPE_DEFAULT,
        "native-metal direct: trace event=call process=%s class=%s selector=%s object=%p",
        getprogname() ?: "", class_getName(object_getClass(self)), sel_getName(record->selector), self);
}

static void directSelectorTraceInputs(DirectSelectorTraceRecord* record,
                                      const uintptr_t* arguments,
                                      char* detail, size_t capacity)
{
    // x0/self and x1/_cmd occupy slots zero and one. These raw values make an
    // otherwise unknown SPI diagnosable without guessing its signature.
    std::snprintf(detail, capacity,
        "args=[0x%llx,0x%llx,0x%llx,0x%llx,0x%llx,0x%llx]",
        (unsigned long long)arguments[2], (unsigned long long)arguments[3],
        (unsigned long long)arguments[4], (unsigned long long)arguments[5],
        (unsigned long long)arguments[6], (unsigned long long)arguments[7]);
    const char* selector = sel_getName(record->selector);
    if (std::strncmp(selector, "newTextureWithDescriptor:", 25) != 0)
        return;
    directSelectorTraceDetail = true;
    auto* desc = (__bridge MTLTextureDescriptor*)(void*)arguments[2];
    if (desc && [desc isKindOfClass:MTLTextureDescriptor.class]) {
        char suffix[768];
        std::snprintf(suffix, sizeof(suffix),
            " desc=%p type=%lu format=%lu usage=0x%lx storage=%lu width=%lu height=%lu depth=%lu layers=%lu mips=%lu samples=%lu",
            desc, (unsigned long)desc.textureType, (unsigned long)desc.pixelFormat,
            (unsigned long)desc.usage, (unsigned long)desc.storageMode,
            (unsigned long)desc.width, (unsigned long)desc.height,
            (unsigned long)desc.depth, (unsigned long)desc.arrayLength,
            (unsigned long)desc.mipmapLevelCount, (unsigned long)desc.sampleCount);
        strlcat(detail, suffix, capacity);
        if (std::strstr(selector, "iosurface:")) {
            IOSurfaceRef surface = (IOSurfaceRef)arguments[3];
            std::snprintf(suffix, sizeof(suffix),
                " iosurface=%p plane=%llu", surface, (unsigned long long)arguments[4]);
            strlcat(detail, suffix, capacity);
            if (surface) {
                const OSType code = IOSurfaceGetPixelFormat(surface);
                std::snprintf(suffix, sizeof(suffix),
                    " surface_id=%u surface_size=%zux%zu bpr=%zu alloc=%zu fourcc=0x%08x",
                    IOSurfaceGetID(surface), IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface),
                    IOSurfaceGetBytesPerRow(surface), IOSurfaceGetAllocSize(surface), (unsigned)code);
                strlcat(detail, suffix, capacity);
            }
        }
    }
    directSelectorTraceDetail = false;
}

extern "C" void piano_direct_selector_trace_after(DirectSelectorTraceRecord* record,
    uintptr_t result, const uintptr_t* arguments)
{
    if (!record || directSelectorTraceDetail)
        return;
    const char* process = getprogname() ?: "";
    const char* className = record->tracedClass ? class_getName(record->tracedClass) : "(nil)";
    const char* selector = sel_getName(record->selector);
    if (record->query != DirectSelectorTraceRecord::none) {
        directSelectorTraceQueries.fetch_add(1, std::memory_order_relaxed);
        char queried[256];
        if (record->query == DirectSelectorTraceRecord::responds)
            std::snprintf(queried, sizeof(queried), "selector=%s",
                sel_getName((SEL)arguments[2]) ?: "(nil)");
        else
            std::snprintf(queried, sizeof(queried), "protocol=%s",
                arguments[2] ? protocol_getName((__bridge Protocol*)(void*)arguments[2]) : "(nil)");
        directSelectorTraceEmit(OS_LOG_TYPE_DEFAULT,
            "native-metal direct: trace event=query process=%s class=%s selector=%s %s answer=%u",
            process, className, selector, queried, (unsigned)(result != 0));
        return;
    }
    NSError* __unsafe_unretained error = nil;
    if (record->errorArgument >= 0 && record->errorArgument < 6) {
        void** address = (void**)(void*)arguments[2 + record->errorArgument];
        if (address)
            error = (__bridge NSError*)*address;
    }
    const bool nilReturn = record->objectReturn && result == 0;
    if (!nilReturn && !error)
        return;
    if (nilReturn)
        directSelectorTraceNilReturns.fetch_add(1, std::memory_order_relaxed);
    if (error)
        directSelectorTraceErrors.fetch_add(1, std::memory_order_relaxed);
    char inputs[1400];
    directSelectorTraceInputs(record, arguments, inputs, sizeof(inputs));
    directSelectorTraceDetail = true;
    const char* domain = error ? error.domain.UTF8String : "-";
    const NSInteger code = error ? error.code : 0;
    directSelectorTraceDetail = false;
    directSelectorTraceEmit(OS_LOG_TYPE_ERROR,
        "native-metal direct: trace event=%s process=%s class=%s selector=%s object=%p result=0x%llx error_domain=%s error_code=%ld %s",
        nilReturn ? "nil" : "error", process, className, selector,
        arguments ? (void*)arguments[0] : nullptr, (unsigned long long)result,
        domain ?: "(error)", (long)code, inputs);
}

#if defined(__arm64__)
inline constexpr size_t directSelectorTraceStubCount = 4096;
extern "C" DirectSelectorTraceRecord* piano_direct_selector_trace_records[directSelectorTraceStubCount] = {};
// Each four-instruction entry supplies its record in x16. This is essential
// for Objective-C runtime calls that invoke an IMP with a null _cmd.
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl _piano_direct_selector_trace_stubs\n"
    ".private_extern _piano_direct_selector_trace_stubs\n"
    "_piano_direct_selector_trace_stubs:\n"
    ".set trace_index, 0\n"
    ".rept 4096\n"
    "adrp x16, _piano_direct_selector_trace_records@PAGE\n"
    "add x16, x16, _piano_direct_selector_trace_records@PAGEOFF\n"
    "ldr x16, [x16, #(trace_index * 8)]\n"
    "b _piano_direct_selector_trace_trampoline\n"
    ".set trace_index, trace_index + 1\n"
    ".endr\n"
    ".p2align 4\n"
    ".globl _piano_direct_selector_trace_trampoline\n"
    ".private_extern _piano_direct_selector_trace_trampoline\n"
    "_piano_direct_selector_trace_trampoline:\n"
    "sub sp, sp, #1024\n"
    "str x16, [sp, #600]\n"
    "add x15, sp, #512\n"
    "stp x0, x1, [x15, #0]\n"
    "stp x2, x3, [x15, #16]\n"
    "stp x4, x5, [x15, #32]\n"
    "stp x6, x7, [x15, #48]\n"
    "str x8, [sp, #576]\n"
    "str x30, [sp, #584]\n"
    "add x9, sp, #1024\n"
    "str x9, [sp, #592]\n"
    "stp q0, q1, [sp, #608]\n"
    "stp q2, q3, [sp, #640]\n"
    "stp q4, q5, [sp, #672]\n"
    "stp q6, q7, [sp, #704]\n"
    "ldr x0, [sp, #600]\n"
    "ldr x1, [sp, #512]\n"
    "bl _piano_direct_selector_trace_log_before\n"
    "ldr x9, [sp, #592]\n"
    "mov x10, sp\n"
    "mov x11, #32\n"
    "1:\n"
    "ldp x12, x13, [x9], #16\n"
    "stp x12, x13, [x10], #16\n"
    "subs x11, x11, #1\n"
    "b.ne 1b\n"
    "add x15, sp, #512\n"
    "ldp x0, x1, [x15, #0]\n"
    "ldp x2, x3, [x15, #16]\n"
    "ldp x4, x5, [x15, #32]\n"
    "ldp x6, x7, [x15, #48]\n"
    "ldr x8, [sp, #576]\n"
    "ldp q0, q1, [sp, #608]\n"
    "ldp q2, q3, [sp, #640]\n"
    "ldp q4, q5, [sp, #672]\n"
    "ldp q6, q7, [sp, #704]\n"
    "ldr x16, [sp, #600]\n"
    "ldr x16, [x16]\n"
#if defined(__arm64e__)
    "blraaz x16\n"
#else
    "blr x16\n"
#endif
    "add x15, sp, #512\n"
    "stp x0, x1, [x15, #224]\n"
    "stp x2, x3, [x15, #240]\n"
    "stp x4, x5, [x15, #256]\n"
    "stp x6, x7, [x15, #272]\n"
    "stp q0, q1, [sp, #608]\n"
    "stp q2, q3, [sp, #640]\n"
    "stp q4, q5, [sp, #672]\n"
    "stp q6, q7, [sp, #704]\n"
    "ldr x0, [sp, #600]\n"
    "ldr x1, [sp, #736]\n"
    "add x2, sp, #512\n"
    "bl _piano_direct_selector_trace_after\n"
    "add x15, sp, #512\n"
    "ldp x0, x1, [x15, #224]\n"
    "ldp x2, x3, [x15, #240]\n"
    "ldp x4, x5, [x15, #256]\n"
    "ldp x6, x7, [x15, #272]\n"
    "ldp q0, q1, [sp, #608]\n"
    "ldp q2, q3, [sp, #640]\n"
    "ldp q4, q5, [sp, #672]\n"
    "ldp q6, q7, [sp, #704]\n"
    "ldr x30, [sp, #584]\n"
    "add sp, sp, #1024\n"
    "ret\n"
);
extern "C" void piano_direct_selector_trace_stubs(void);
extern "C" void piano_direct_selector_trace_trampoline(void);
#endif

static bool directSelectorTraceSkippable(SEL selector)
{
    // ARC/runtime ownership calls are not capability or object-factory entry
    // points, and post-processing a deallocated receiver would be unsafe.
    return sel_isEqual(selector, sel_registerName("retain")) || sel_isEqual(selector, sel_registerName("release")) ||
        sel_isEqual(selector, sel_registerName("autorelease")) || sel_isEqual(selector, sel_registerName("retainCount")) ||
        sel_isEqual(selector, sel_registerName("dealloc")) || sel_isEqual(selector, sel_registerName(".cxx_destruct"));
}

static void installDirectSelectorTrace(Class cls)
{
#if defined(__arm64__)
    if (!cls || !directSelectorTraceRequested())
        return;
    std::lock_guard lock(directSelectorTraceMutex());
    if (directSelectorTraceFind(cls, @selector(respondsToSelector:)))
        return;
    auto& records = directSelectorTraceRecords();
    for (Class methodsClass = cls; methodsClass; methodsClass = class_getSuperclass(methodsClass)) {
        unsigned count = 0;
        Method* methods = class_copyMethodList(methodsClass, &count);
        for (unsigned i = 0; i < count; ++i) {
            const SEL selector = method_getName(methods[i]);
            if (directSelectorTraceSkippable(selector) || directSelectorTraceFind(cls, selector))
                continue;
            Method existing = class_getInstanceMethod(cls, selector);
            if (!existing)
                continue;
            auto* record = new DirectSelectorTraceRecord{
                .original = method_getImplementation(existing),
                .tracedClass = cls,
                .selector = selector,
            };
            const char* types = method_getTypeEncoding(existing);
            NSMethodSignature* signature = types ? [NSMethodSignature signatureWithObjCTypes:types] : nil;
            record->objectReturn = signature.methodReturnType && signature.methodReturnType[0] == '@';
            if (sel_isEqual(selector, @selector(respondsToSelector:)))
                record->query = DirectSelectorTraceRecord::responds;
            else if (sel_isEqual(selector, @selector(conformsToProtocol:)))
                record->query = DirectSelectorTraceRecord::conforms;
            for (NSUInteger argument = 2; signature && argument < signature.numberOfArguments; ++argument) {
                const char* type = [signature getArgumentTypeAtIndex:argument];
                if (type[0] == '^' && (std::strstr(type, "NSError") ||
                        (argument == signature.numberOfArguments - 1 &&
                         std::strstr(sel_getName(selector), "error:")))) {
                    record->errorArgument = int(argument - 2);
                    break;
                }
            }
            // Append before publishing the trampoline so a concurrent call
            // always sees both the record and its original implementation.
            const size_t index = records.size();
            if (index >= directSelectorTraceStubCount) {
                delete record;
                continue;
            }
            records.push_back(record);
            piano_direct_selector_trace_records[index] = record;
            // arm64e: the symbol's address is a signed function pointer; strip it before the offset and sign the entry for
            // the runtime (method_t::setImp authenticates the IMP with the IA key and a zero discriminator).
            void* entry = (char*)ptrauth_strip((void*)piano_direct_selector_trace_stubs, ptrauth_key_function_pointer) +
                          index * 16;
            auto stub = (IMP)ptrauth_sign_unauthenticated(entry, ptrauth_key_function_pointer, 0);
            const IMP previous = class_replaceMethod(cls, selector, stub, types);
            if (previous && previous != record->original)
                record->original = previous;
        }
        free(methods);
    }
#else
    (void)cls;
#endif
}
