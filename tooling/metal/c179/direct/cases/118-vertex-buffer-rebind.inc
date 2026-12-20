/* SPDX-License-Identifier: MIT */
static void dm118(id<MTLDevice> device, char** argv)
{
    using namespace vertex_rebind;
    auto shaders = library(device, argv[2]);
    auto queue = [device newCommandQueue];
    auto* spec = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                     width:64 height:64 mipmapped:NO];
    spec.usage = MTLTextureUsageRenderTarget;
    spec.storageMode = MTLStorageModePrivate;
    auto target = [device newTextureWithDescriptor:spec];
    require(shaders && queue && target, "dm118 vertex rebind resources");

    for (const auto variant : variants) {
        printf("dm-118: %s\n", variant.name);
        const auto start = dm05Fixture::readTrace().size();
        auto command = [queue commandBuffer];
        const auto transforms = encode(device, shaders, command, target, variant);
        finish(command);
        const std::array<uint64_t, 2> expected{transforms.initial.gpuAddress,
            transforms.final.gpuAddress + (variant.offset ? marker_offset : 0)};
        require(expected[0] && expected[1] && expected[0] != expected[1], "dm118 distinct fixture ranges");
        const auto records = dm05Fixture::readTrace();
        size_t draws = 0;
        for (size_t i = start; i < records.size(); ++i) {
            const auto& ib = records[i];
            if (ib.meta.kind != uint32_t(DMTraceKind::ib))
                continue;
            require(ib.data.size() % sizeof(uint32_t) == 0, "dm118 dword IB");
            std::vector<uint32_t> words(ib.data.size() / sizeof(uint32_t));
            std::memcpy(words.data(), ib.data.data(), ib.data.size());
            draws += check_draws(words, variant, expected, [&](uint64_t address) -> std::span<const std::byte> {
                for (size_t j = start; j < records.size(); ++j) {
                    const auto& upload = records[j];
                    if (upload.meta.kind == uint32_t(DMTraceKind::upload) && upload.payload.parent == i + 1 &&
                        upload.payload.iova == address)
                        return upload.data;
                }
                return {};
            });
        }
        require(draws == 2, "dm118 expected two draws in one submitted child IB");
        printf("dm-118: %s uses both vertex buffer ranges\n", variant.name);
    }
}
