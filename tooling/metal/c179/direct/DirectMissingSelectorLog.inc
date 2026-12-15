/* SPDX-License-Identifier: MIT */
#import <objc/runtime.h>
#import <os/log.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <utility>

static std::atomic<uint64_t> directMissingSelectorCount{0};

static void logMissingDirectSelector(id object, SEL selector)
{
    const Class cls = object ? object_getClass(object) : Nil;
    [[clang::no_destroy]] static std::mutex mutex;
    [[clang::no_destroy]] static std::set<std::pair<Class, SEL>> seen;
    std::lock_guard lock(mutex);
    if (!seen.insert(std::pair<Class, SEL>{cls, selector}).second)
        return;
    directMissingSelectorCount.fetch_add(1, std::memory_order_relaxed);
    const char* process = getprogname();
    const char* className = cls ? class_getName(cls) : "(nil)";
    const char* selectorName = sel_getName(selector);
    process = process ?: "";
    static os_log_t log = os_log_create("com.unixnu.piano.direct", "missing");
    os_log_with_type(log, OS_LOG_TYPE_DEFAULT,
        "native-metal direct: missing process=%{public}s class=%{public}s selector=%{public}s",
        process, className, selectorName);
    fprintf(stderr, "native-metal direct: missing process=%s class=%s selector=%s\n",
            process, className, selectorName);
}
