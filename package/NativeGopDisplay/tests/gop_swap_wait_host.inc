// SPDX-License-Identifier: GPL-2.0-or-later
int main()
{
    constexpr uint32_t highBit = 0x80000000u;
    const struct {
        uint32_t lastCompleted, swapID, options;
        bool directMayFetch;
        IOReturn expected;
    } cases[] = {
        {10, 10, 0, false, kIOReturnSuccess},
        {10,  9, 1, false, kIOReturnSuccess},
        {10,  8, 2, false, kIOReturnSuccess},
        {10,  7, highBit | 2u, false, kIOReturnSuccess},
        { 1,  0xfffffffeu, 0, false, kIOReturnSuccess}, // retired across wrap
        {10,  9, 3, false, kIOReturnBusy},
        {10,  9, 4, false, kIOReturnBusy},
        {10,  9, highBit | 3u, false, kIOReturnBusy},
        {10, 11, 0, false, kIOReturnBusy},
        {0xfffffffeu, 1, 0, false, kIOReturnBusy}, // still pending across wrap
        { 0,  0, 0, false, kIOReturnBusy},          // no completed swap
        {10,  9, 0, true, kIOReturnBusy},           // the panel may still fetch directly
    };

    for (const auto &test : cases) {
        NativeGopDisplay display;
        display.lastCompleted = test.lastCompleted;
        display.fDirectMayFetch = test.directMayFetch;
        const IOReturn result = display.swap_wait(nullptr, test.swapID, test.options, 0);
        if (result != test.expected) {
            std::fprintf(stderr, "swap_wait: last=%u swap=%u options=%#x direct=%d returned %d, expected %d\n",
                         test.lastCompleted, test.swapID, test.options, test.directMayFetch, result, test.expected);
            return 1;
        }
        assert(display.fWaitReleased == (test.expected == kIOReturnSuccess ? 1u : 0u));
    }
    std::puts("NativeGopDisplay swap_wait retirement cases passed");
    return 0;
}
