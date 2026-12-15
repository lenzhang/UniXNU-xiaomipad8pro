/* SPDX-License-Identifier: MIT */
// MTLCompiler needs a 16 MiB stack. The detached job owns its input and
// reply storage, and keeps the compiler serialized even after caller timeout.
static void* runCompilerBlock(void* context)
{
    @autoreleasepool {
        dispatch_block_t job = (__bridge_transfer dispatch_block_t)context;
        job();
    }
    return nullptr;
}

static bool onLargeStack(std::timed_mutex& lock, dispatch_block_t body)
{
    const auto until = std::chrono::steady_clock::now() + directCompileWaitLimit;
    const auto deadline = dispatch_time(DISPATCH_TIME_NOW, directCompileWaitLimit.count() * NSEC_PER_MSEC);
    auto done = dispatch_semaphore_create(0);
    __block bool ran = false;
    dispatch_block_t job = ^{
        {
            std::unique_lock guard(lock, until);
            if (guard.owns_lock()) {
                body();
                ran = true;
            }
        }
        dispatch_semaphore_signal(done);
    };
    pthread_attr_t attr;
    pthread_t thread;
    bool started = false;
    if (!pthread_attr_init(&attr)) {
        void* context = (__bridge_retained void*)job;
        started = !pthread_attr_setstacksize(&attr, 16u << 20) &&
                  !pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) &&
                  !pthread_create(&thread, &attr, runCompilerBlock, context);
        pthread_attr_destroy(&attr);
        if (!started)
            CFRelease(context);
    }
    if (!started)
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), job);
    if (!dispatch_semaphore_wait(done, deadline) && ran)
        return true;
    directCompilerWait.timeout();
    return false;
}
