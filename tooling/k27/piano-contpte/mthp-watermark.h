// SPDX-License-Identifier: MIT
// Exercise the staged piano_grab_run with one complete FIFO candidate.
static void watermark_case(unsigned count, unsigned minimum, unsigned reserve,
                           unsigned target, bool waiting)
{
    // Widen both sums independently so the oracle cannot wrap at either end.
    bool admit = count >= (uint64_t)minimum + 16 && count >= (uint64_t)reserve + 16 &&
                 (!waiting || count >= target);
    vm_page_t pages[16];
    reset();
    vm_page_free_count = vm_page_queue_free.vmpfq_count = count;
    vm_page_free_min = minimum;
    vm_page_free_reserved = reserve;
    vm_page_free_target = target;
    waiters = waiting;
    uint64_t pressure = EVENTS(pressure);
    uint64_t misses = EVENTS(miss);
    bool got = piano_grab_run(pages);
    if (got != admit || EVENTS(pressure) != pressure + !admit) {
        fprintf(stderr, "free=%u min=%u reserved=%u target=%u waiters=%d expected=%d got=%d\n",
                count, minimum, reserve, target, waiting, admit, got);
        assert(false);
    }
    assert(!free_locked && EVENTS(miss) == misses);
    assert(vm_page_free_count == (admit ? count - 16 : count));
    assert(vm_page_queue_free.vmpfq_count == vm_page_free_count);
    assert(grabs == (admit ? 16u : 0u) && zeros == (unsigned)admit);
    assert(piano_run_count == !admit && occupancy[0] == (admit ? 0 : 16));
    assert(full_words[0] == (uint64_t)!admit);
}

static void watermarks(void)
{
    unsigned before = cases;
    for (unsigned waiting = 0; waiting <= 1; waiting++) {
        for (unsigned count = 0; count <= 16001; count++) {
            watermark_case(count, 14000, 6928, 16000, waiting);
        }
        // Include inverted watermarks, an exactly fitting run at UINT32_MAX,
        // and floors for which even the maximum count cannot hold a run.
        static const unsigned edges[] = {
            0, 1, 15, 16, 17, UINT32_MAX - 17, UINT32_MAX - 16, UINT32_MAX - 15, UINT32_MAX
        };
        const unsigned n = sizeof(edges) / sizeof(edges[0]);
        for (unsigned c = 0; c < n; c++)
            for (unsigned m = 0; m < n; m++)
                for (unsigned r = 0; r < n; r++)
                    for (unsigned t = 0; t < n; t++)
                        watermark_case(edges[c], edges[m], edges[r], edges[t], waiting);
    }
    printf("watermark: %u admission, pressure and free-queue checks passed\n", cases - before);
}
