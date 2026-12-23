/* SPDX-License-Identifier: MIT */
// dm-177: legacy feature sets (WI-F6). deviceSupportsFeatureSet:, deviceOrFeatureProfileSupportsFeatureSet: and
// supportsFeatureSet: answer each legacy set as supportsFamily: answers its family: iOS_GPUFamilyN_vM is AppleN,
// macOS GPUFamily1_v1..v4 is Mac1, macOS GPUFamily2_v1 is Mac2. tvOS sets and unknown values are NO, as on a Mac
// (M5 Pro, macOS 27.2, measured). Before this case the iOS GPUFamily1..5 sets answered YES while Apple1..5 answered NO.

static void dm177(id<MTLDevice> device, char**)
{
    static constexpr uint8_t appleFamily[] = {1, 2, 1, 2, 3, 1, 2, 3, 1, 2, 3, 4, 1, 2, 3, 4, 5};
    const auto answer = [&](const char* name, NSUInteger set) {
        const BOOL value = ((BOOL (*)(id, SEL, NSUInteger))objc_msgSend)((id)device, sel_registerName(name), set);
        return bool(value);
    };
    const auto all = [&](NSUInteger set, bool expected, const char* what) {
        for (const char* name : {"deviceSupportsFeatureSet:", "deviceOrFeatureProfileSupportsFeatureSet:",
                                 "supportsFeatureSet:"})
            require(answer(name, set) == expected, what);
    };
    for (NSUInteger set = 0; set < std::size(appleFamily); ++set)
        all(set, [device supportsFamily:MTLGPUFamily(MTLGPUFamilyApple1 + appleFamily[set] - 1)],
            "dm177 an iOS GPUFamilyN set answers as supportsFamily: AppleN");
    for (NSUInteger set : {10000u, 10001u, 10003u, 10004u})
        all(set, [device supportsFamily:MTLGPUFamilyMac1], "dm177 macOS GPUFamily1 answers as Mac1");
    all(10005, [device supportsFamily:MTLGPUFamilyMac2], "dm177 macOS GPUFamily2_v1 answers as Mac2");
    all(10002, device.readWriteTextureSupport == MTLReadWriteTextureTier2, "dm177 ReadWriteTextureTier2 is the tier");
    for (NSUInteger set : {17u, 10006u, 30000u, 30001u, 30002u, 30003u, 30004u, 30005u})
        all(set, false, "dm177 tvOS and unknown sets answer NO");
    // The answers this table gives today: Apple1..5 NO, so every iOS set NO; Mac1 and Mac2 YES.
    require(![device supportsFamily:MTLGPUFamilyApple2] && !answer("supportsFeatureSet:", 1) &&
            !answer("supportsFeatureSet:", 16) && answer("supportsFeatureSet:", 10000) &&
            answer("supportsFeatureSet:", 10005), "dm177 known answers: iOS sets NO, macOS sets YES");
    std::printf("dm177 legacy feature sets agree with supportsFamily:\n");
}
