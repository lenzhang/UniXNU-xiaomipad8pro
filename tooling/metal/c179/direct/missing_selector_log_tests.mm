/* SPDX-License-Identifier: MIT */
#import <Foundation/Foundation.h>

#include "DirectMissingSelectorLog.inc"
#include <new>

static std::atomic<size_t> allocations{0};

void* operator new(size_t bytes)
{
    if (void* memory = std::malloc(bytes ? bytes : 1)) {
        allocations.fetch_add(1, std::memory_order_relaxed);
        return memory;
    }
    throw std::bad_alloc();
}

void operator delete(void* memory) noexcept { std::free(memory); }

int main()
{
    // Register before the logger is first used so its statics must outlive this call.
    if (std::atexit([] {
            logMissingDirectSelector(NSObject.class, @selector(pianoMissingSelectorTest));
            if (directMissingSelectorCount.load() != 1)
                std::abort();
        }))
        return 1;

    Class object = NSObject.class;
    const SEL selector = @selector(pianoMissingSelectorTest);
    logMissingDirectSelector(object, selector);
    const auto before = allocations.load(std::memory_order_relaxed);
    for (unsigned i = 0; i < 5; ++i)
        logMissingDirectSelector(object, selector);
    const auto repeated = allocations.load(std::memory_order_relaxed) - before;
    if (repeated) {
        std::fprintf(stderr, "Repeated missing selector hits allocated %zu nodes\n", repeated);
        return 1;
    }
    return directMissingSelectorCount.load() != 1;
}
