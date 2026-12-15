/* SPDX-License-Identifier: MIT */

namespace dm05Fixture {

template<class Request>
IOReturn wire(uint32_t method, const Request& request, void* reply = nullptr, size_t bytes = 0)
{
    struct Message {
        uint32_t magic = 0x4e544e4c, method;
        Request request;
    } message{.method = method, .request = request};
    static_assert(offsetof(Message, request) == 8);
    return IOConnectCallStructMethod(hostConnection, 17, &message, sizeof(message), reply, reply ? &bytes : nullptr);
}

constexpr uint64_t address = UINT64_C(0x170000000), bytes = 65536, page = 4096;
constexpr uint32_t rootOffset = 0, childOffset = 256, vertexCode = 1024, fragmentCode = 1152,
                   vertexTable = 2048, fragmentTable = 4096, textureOffset = 8192;
constexpr uint64_t cpuTag = UINT64_C(0xfedcba9801234567);

struct Mapping {
    NativeAdrenoAbiBoAllocReply bo{};
    NativeAdrenoAbiBoCpuMapReply lease{};
    mach_vm_address_t pointer = 0;

    ~Mapping()
    {
        if (pointer)
            IOConnectUnmapMemory64(hostConnection, lease.token, mach_task_self(), pointer);
        if (lease.token)
            wire(NativeAdrenoMethodBoCpuUnmap, NativeAdrenoAbiBoCpuUnmap{bo.handle, lease.token, 0});
        if (bo.handle)
            wire(NativeAdrenoMethodBoFree, NativeAdrenoAbiBoFree{bo.handle});
    }

    void open()
    {
        NativeAdrenoAbiBoMapReply mapped{};
        require(wire(NativeAdrenoMethodBoAlloc, NativeAdrenoAbiBoAlloc{bytes, 12, 0}, &bo, sizeof(bo)) == kIOReturnSuccess &&
                wire(NativeAdrenoMethodBoMap, NativeAdrenoAbiBoMap{bo.handle, address, 3, 0, 2, 0},
                     &mapped, sizeof(mapped)) == kIOReturnSuccess && mapped.iova == address &&
                wire(NativeAdrenoMethodBoCpuMap, NativeAdrenoAbiBoCpuMap{bo.handle}, &lease, sizeof(lease)) == kIOReturnSuccess,
                "allocate and map synthetic Direct host BO");
        mach_vm_size_t length = bytes;
        require(IOConnectMapMemory64(hostConnection, lease.token, mach_task_self(), &pointer, &length, kIOMapAnywhere) ==
                kIOReturnSuccess && length == bytes, "map the synthetic host BO into the fixture");
    }

    template<class T> T* at(uint32_t offset)
    {
        return reinterpret_cast<T*>(pointer + offset);
    }
};

struct Record {
    size_t index = 0;
    DMTrace meta{};
    DMTracePayload payload{};
    std::vector<std::byte> data;
};

std::vector<Record> readTrace()
{
    std::vector<Record> records;
    for (size_t index = 0;; ++index) {
        Record record{.index = index};
        const auto required = dmReadTrace(index, &record.meta, nullptr, 0);
        if (!required)
            return records;
        std::vector<std::byte> data(required);
        require(dmReadTrace(index, nullptr, data.data(), data.size()) == required, "read stable Direct host trace");
        require(required >= sizeof(record.payload), "truncated Direct host trace header");
        std::memcpy(&record.payload, data.data(), sizeof(record.payload));
        require(record.payload.version == 1 && record.payload.headerBytes == sizeof(record.payload) &&
                required == sizeof(record.payload) + record.payload.capturedBytes &&
                !(record.payload.flags & (DMTraceCaptureLimit | DMTraceShortBuffer)), "invalid Direct host trace payload");
        record.data.assign(data.begin() + sizeof(record.payload), data.end());
        records.push_back(std::move(record));
    }
}

const Record& findRecord(const std::vector<Record>& records, uint64_t seq, DMTraceKind kind, uint64_t offset = 0)
{
    const auto record = std::ranges::find_if(records, [=](const Record& record) {
        return record.meta.seq == seq && record.meta.kind == uint32_t(kind) && record.meta.offset == offset;
    });
    require(record != records.end(), "expected Direct host trace record");
    return *record;
}

template<class Words>
bool matches(const Record& record, const Words& expected)
{
    return std::ranges::equal(record.data, std::as_bytes(std::span(expected)));
}

void appendRegister(std::vector<uint32_t>& stream, uint32_t reg, std::initializer_list<uint32_t> values)
{
    stream.push_back(pm4_pkt4_hdr(reg, unsigned(values.size())));
    stream.insert(stream.end(), values);
}

void appendAddress(std::vector<uint32_t>& stream, uint32_t reg, uint64_t value)
{
    appendRegister(stream, reg, {uint32_t(value), uint32_t(value >> 32)});
}

constexpr uint32_t counterOffset = 3072, writebackOffset = 3096, computePreambleOffset = 3200,
                   computeRootOffset = 49152, computeTag = 0x453b17;

std::vector<uint32_t> computeProgram(Mapping& buffer)
{
    constexpr uint32_t thread = CP_THREAD_CONTROL_0_THREAD(CP_SET_THREAD_BR) | CP_THREAD_CONTROL_0_CONCURRENT_BIN_DISABLE;
    std::vector<uint32_t> preamble{pm4_pkt7_hdr(CP_THREAD_CONTROL, 1), thread,
        pm4_pkt7_hdr(CP_EVENT_WRITE7, 1), CACHE_INVALIDATE7, pm4_pkt7_hdr(CP_WAIT_FOR_IDLE, 0)};
    for (const auto& reg : {SP_UNKNOWN_AB01(A8XX), SP_HLSQ_MODE_CNTL(A8XX), SP_UNKNOWN_AB23(A8XX),
                            SP_UPDATE_CNTL(A8XX, .cs_state = true)})
        appendRegister(preamble, reg.reg, {reg.value});
    preamble.insert(preamble.end(), {pm4_pkt7_hdr(CP_WAIT_FOR_IDLE, 0),
        pm4_pkt7_hdr(CP_SET_DRAW_STATE, 3), CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS, 0, 0,
        pm4_pkt7_hdr(CP_SET_AMBLE, 3), 0, 0, CP_SET_AMBLE_2_TYPE(PREAMBLE_AMBLE_TYPE),
        pm4_pkt7_hdr(CP_SET_AMBLE, 3), 0, 0, CP_SET_AMBLE_2_TYPE(POSTAMBLE_AMBLE_TYPE)});
    std::ranges::copy(preamble, buffer.at<uint32_t>(computePreambleOffset));

    // Encode a single 1x1x1 launch. The mock checks PM4, descriptor roots and
    // endpoint memory writes without executing the shader backing.
    const auto hi = uint32_t(address >> 32);
    std::vector<uint32_t> program{
        pm4_pkt7_hdr(CP_THREAD_CONTROL, 1), thread,
        pm4_pkt7_hdr(CP_REG_TO_MEM, 3), 0x400808e7u, uint32_t(address + counterOffset), hi,
        pm4_pkt7_hdr(CP_INDIRECT_BUFFER, 3), uint32_t(address + computePreambleOffset), hi, uint32_t(preamble.size())};
    appendAddress(program, REG_A6XX_SP_CS_BASE, address + vertexCode);
    appendRegister(program, REG_A6XX_SP_CS_INSTR_SIZE, {1});
    appendRegister(program, REG_A6XX_SP_CS_CONFIG, {A6XX_SP_CS_CONFIG_BINDLESS_TEX | A6XX_SP_CS_CONFIG_BINDLESS_SAMP});
    appendAddress(program, REG_A7XX_SP_CS_BINDLESS_BASE(0), (address + fragmentTable) | BINDLESS_DESCRIPTOR_64B);
    appendRegister(program, REG_A6XX_SP_CS_BINDLESS_INVALIDATE, {1});
    const std::array dims{A7XX_SP_CS_NDRANGE_0_KERNELDIM(3), 1u, 0u, 1u, 0u, 1u, 0u};
    for (unsigned i = 0; i < dims.size(); ++i)
        appendRegister(program, SP_CS_NDRANGE_0(A8XX).reg + i, {dims[i]});
    appendRegister(program, SP_CS_NDRANGE_7(A8XX).reg, {0});
    program.insert(program.end(), {pm4_pkt7_hdr(CP_EXEC_CS, 4), 0, 1, 1, 1,
        pm4_pkt7_hdr(CP_EVENT_WRITE7, 1), CACHE_FLUSH7,
        pm4_pkt7_hdr(CP_EVENT_WRITE7, 4), CACHE_CLEAN | CP_EVENT_WRITE7_0_WRITE_ENABLED,
        uint32_t(address + writebackOffset), hi, computeTag,
        pm4_pkt7_hdr(CP_WAIT_FOR_IDLE, 0), pm4_pkt7_hdr(CP_BARRIER, 1), 1,
        pm4_pkt7_hdr(CP_REG_TO_MEM, 3), 0x400808e7u, uint32_t(address + counterOffset + 8), hi,
        pm4_pkt7_hdr(CP_WAIT_MEM_WRITES, 0)});
    return program;
}

void sparseLayoutAndTrace()
{
    constexpr uint32_t vertexIdentity = 10, fragmentIdentity = 20;
    constexpr uint64_t firstLogicalID = UINT64_C(0x100000100);
    std::vector<uint32_t> child;
    appendAddress(child, REG_A6XX_SP_VS_BASE, address + vertexCode);
    appendRegister(child, REG_A6XX_SP_VS_INSTR_SIZE, {1});
    appendAddress(child, REG_A6XX_SP_PS_BASE, address + fragmentCode);
    appendRegister(child, REG_A6XX_SP_PS_INSTR_SIZE, {1});
    appendAddress(child, REG_A7XX_SP_GFX_BINDLESS_BASE(0), (address + vertexTable) | BINDLESS_DESCRIPTOR_64B);
    appendAddress(child, REG_A7XX_SP_GFX_BINDLESS_BASE(1), (address + fragmentTable) | BINDLESS_DESCRIPTOR_64B);
    child.insert(child.end(), {pm4_pkt7_hdr(CP_DRAW_INDX_OFFSET, 3), 0, 1, 3});
    const std::array<uint32_t, 4> root{
        pm4_pkt7_hdr(CP_INDIRECT_BUFFER, 3), uint32_t(address + childOffset), uint32_t(address >> 32),
        uint32_t(child.size())
    };
    const auto layout = tex::TextureLayout::create({
        .format = tex::Format::rgba8_unorm, .mode = tex::LayoutMode::ubwc, .width = 64, .height = 32});
    require(layout.mips().front().mode == tex::LayoutMode::ubwc, "synthetic texture selected UBWC");
    const auto descriptor = tex::pack_texture(layout, {}, {address + textureOffset, layout.size_bytes()}).sampled;
    const auto sampler = tex::sampler_slot(tex::pack_sampler({
        .min_filter = tex::Filter::linear, .mag_filter = tex::Filter::linear, .mip_filter = tex::MipFilter::linear}));
    uint64_t handle = 0;
    {
        Mapping buffer;
        buffer.open();
        handle = buffer.bo.handle;
        std::ranges::copy(root, buffer.at<uint32_t>(rootOffset));
        std::ranges::copy(child, buffer.at<uint32_t>(childOffset));
        std::ranges::copy(sampler, buffer.at<uint32_t>(vertexTable));
        auto* slots = buffer.at<tex::TextureDescriptor>(fragmentTable);
        slots[3] = sampler;
        slots[6] = descriptor;

        NativeAdrenoAbiSubmitManifest wireSubmit{};
        wireSubmit.base.buffer_count = 1;
        wireSubmit.base.buffers[0] = {handle, address, sizeof(root)};
        wireSubmit.manifest_flags = NativeAdrenoManifestFlagHasManifest | NativeAdrenoManifestFlagComplete |
                                    NativeAdrenoManifestFlagHasCpuTags;
        wireSubmit.access_count = 1;
        wireSubmit.accesses[0] = {handle, 0, uint32_t(bytes / page) | NativeAdrenoAccessFlagRead, cpuTag};
        auto submit = [&](uint64_t seq, bool valid) {
            std::array<uint8_t, 7> kinds{0, 0, 0, 3, 0, 0, 1};
            const uint8_t samplerKind = 3;
            const DMLayoutKey vertex{seq, 17, vertexIdentity, 0, 2, 0, true};
            const DMLayoutKey fragment{seq, 19, fragmentIdentity, 0, 3, 1, true};
            require(dmSetLayout(&vertex, 1, &samplerKind) && dmSetLayout(&fragment, kinds.size(), kinds.data()),
                    "register two indexed roots for the same submission");
            kinds.fill(0xff); // The interposer must have copied this declaration.
            NativeAdrenoAbiSubmitReply out{};
            wireSubmit.manifest_seq = firstLogicalID + seq - 1;
            const auto status = wire(NativeAdrenoMethodSubmitManifest, wireSubmit, &out, sizeof(out));
            if (status != (valid ? kIOReturnSuccess : kIOReturnBadArgument))
                throw std::runtime_error("sparse submission " + std::to_string(seq) + " returned " + std::to_string(status));
            if (valid) {
                require(out.fence && wire(NativeAdrenoMethodWaitFence, NativeAdrenoAbiWaitFence{out.fence, 1'000'000}) ==
                        kIOReturnSuccess, "retire the synthetic graphics submission");
            } else {
                require(!out.fence, "invalid synthetic submission returned a fence");
            }
        };
        submit(1, true);
        slots[6][15] = 1;
        submit(2, false); // A hole at zero must not hide a bad word at slot six.
        slots[6] = descriptor;
        const auto pastEnd = address + bytes;
        slots[6][4] = (slots[6][4] & 63u) | uint32_t(pastEnd);
        slots[6][5] = (slots[6][5] & ~0x1ffffu) | uint32_t(pastEnd >> 32);
        submit(3, false);
        slots[6] = descriptor;
        buffer.at<uint32_t>(rootOffset)[1] = uint32_t(pastEnd);
        submit(4, false);

        const auto program = computeProgram(buffer);
        wireSubmit.base.buffers[0] = {handle, address + computeRootOffset, program.size() * sizeof(uint32_t)};
        std::ranges::copy(program, buffer.at<uint32_t>(computeRootOffset));
        wireSubmit.accesses[0].pages_and_flags |= NativeAdrenoAccessFlagWrite;
        constexpr std::array<uint8_t, 7> computeKinds{0, 0, 0, 3, 0, 0, 1};
        dmSetSingleLayout(0, computeKinds.size(), computeKinds.data());
        wireSubmit.manifest_seq = firstLogicalID + 4;
        NativeAdrenoAbiSubmitReply compute{};
        const auto computed = wire(NativeAdrenoMethodSubmitManifest, wireSubmit, &compute, sizeof(compute));
        if (computed != kIOReturnSuccess)
            throw std::runtime_error("Method 19 compute returned " + std::to_string(computed));
        require(compute.fence && wire(NativeAdrenoMethodWaitFence, NativeAdrenoAbiWaitFence{compute.fence, 1'000'000}) ==
                kIOReturnSuccess && *buffer.at<uint32_t>(writebackOffset) == computeTag,
                "retire Method 19 through the compute mock and verify its writeback tag");
        dmSetSingleLayout(0, computeKinds.size(), computeKinds.data());
        wireSubmit.manifest_seq++;
        slots[7][15] = 1;
        require(wire(NativeAdrenoMethodSubmitManifest, wireSubmit, &compute, sizeof(compute)) == kIOReturnBadArgument,
                "compute descriptor root requires a separate zero sentinel");
    }

    const auto records = readTrace(); // The original mapping and BO are already gone.
    const auto& attempt = findRecord(records, 1, DMTraceKind::attempt);
    const auto& accepted = findRecord(records, 1, DMTraceKind::acceptance);
    const auto& finished = findRecord(records, 1, DMTraceKind::completion);
    require(attempt.meta.engine == unsigned(DirectHostOp::render) && attempt.payload.logicalID == firstLogicalID &&
            finished.payload.parent == accepted.index + 1 && accepted.payload.fence == finished.payload.fence,
            "graphics trace engine, logical ID or completion link");
    const auto& manifest = findRecord(records, 1, DMTraceKind::manifest);
    require(manifest.meta.handle == handle && manifest.meta.length == bytes && manifest.payload.cpuTag == cpuTag &&
            manifest.payload.pagesAndFlags == (uint32_t(bytes / page) | NativeAdrenoAccessFlagRead),
            "manifest trace lost flags or the high CPU tag bits");
    const auto& primary = findRecord(records, 1, DMTraceKind::ib);
    const auto& nested = findRecord(records, 1, DMTraceKind::ib, childOffset);
    const auto& upload = findRecord(records, 1, DMTraceKind::upload, vertexCode);
    require(nested.payload.parent == primary.index + 1 && nested.payload.parentOffset == 0 &&
            nested.meta.length == child.size() * sizeof(uint32_t) && matches(primary, root) && matches(nested, child) &&
            upload.payload.parent == nested.index + 1 && matches(upload, std::array<uint32_t, 32>{}),
            "copied parent, child IB and shader upload must survive unmap, free and retirement");
    auto corrupt = nested;
    corrupt.data.at(sizeof(uint32_t)) ^= std::byte{0x10};
    require(!matches(corrupt, child), "changed copy of a shader register passed comparison");
    DMTracePayload shortBuffer{};
    require(dmReadTrace(nested.index, nullptr, &shortBuffer, sizeof(shortBuffer)) ==
                sizeof(shortBuffer) + nested.meta.length && (shortBuffer.flags & DMTraceShortBuffer),
            "short Direct host trace read did not report truncation");

    const auto& hole = findRecord(records, 1, DMTraceKind::slot);
    const auto& mip = findRecord(records, 1, DMTraceKind::slot, 3 * sizeof(tex::TextureDescriptor));
    const auto& texture = findRecord(records, 1, DMTraceKind::slot, 6 * sizeof(tex::TextureDescriptor));
    const auto& badTail = findRecord(records, 2, DMTraceKind::attempt);
    const auto& badFlag = findRecord(records, 3, DMTraceKind::attempt);
    const auto& badChild = findRecord(records, 4, DMTraceKind::attempt);
    const auto& compute = findRecord(records, 5, DMTraceKind::attempt);
    const auto& computeTexture = findRecord(records, 5, DMTraceKind::slot, 6 * sizeof(tex::TextureDescriptor));
    const auto& badSentinel = findRecord(records, 6, DMTraceKind::attempt);
    // Both stage roots begin at logical slot zero.
    const auto fragmentHole = std::ranges::find_if(records, [](const Record& record) {
        return record.meta.kind == uint32_t(DMTraceKind::slot) && record.payload.root == fragmentIdentity &&
               record.payload.slot == 0;
    });
    const auto mipLayout = layout.mips().front();
    require(fragmentHole != records.end() && fragmentHole->payload.slotKind == 0 &&
            matches(*fragmentHole, tex::TextureDescriptor{}) && hole.payload.root == vertexIdentity &&
            hole.payload.generation == 17 && matches(hole, sampler) && matches(mip, sampler) &&
            texture.payload.root == fragmentIdentity && texture.payload.generation == 19 &&
            texture.payload.set == 1 && texture.payload.stage == 3 && texture.payload.bind == 0 &&
            texture.payload.slotKind == 1 && texture.payload.slot == 6 && matches(texture, descriptor) &&
            texture.payload.dataHandle == handle && texture.payload.dataOffset == textureOffset + mipLayout.offset &&
            texture.payload.flagHandle == handle && texture.payload.flagOffset == textureOffset + mipLayout.flag_offset &&
            texture.payload.dataAddress == address + texture.payload.dataOffset &&
            texture.payload.flagAddress == address + texture.payload.flagOffset,
            "indexed layout trace lost a root, hole, trilinear sampler or separate UBWC data/flag address");
    require(badTail.payload.status == kIOReturnBadArgument && badFlag.payload.status == kIOReturnBadArgument &&
            badChild.payload.status == kIOReturnBadArgument && (badChild.payload.flags & DMTraceUnmapped) &&
            badSentinel.payload.status == kIOReturnBadArgument && readStats().retired == 2,
            "corrupt tail, flag, child and sentinel must fail before acceptance");
    require(compute.meta.method == NativeAdrenoMethodSubmitManifest && compute.meta.engine == unsigned(DirectHostOp::compute) &&
            compute.meta.tag == computeTag && compute.payload.logicalID == firstLogicalID + 4 &&
            computeTexture.payload.stage == 1 && computeTexture.payload.flagOffset == texture.payload.flagOffset &&
            matches(computeTexture, descriptor), "Method 19 compute routing or indexed layout disagrees with the graphics mock");
    puts("Sparse roots, trilinear sampler, UBWC offsets, copied IBs and negative controls passed");
}

id<MTLCommandBuffer> blitCommand(id<MTLDevice> device)
{
    auto command = [[device newCommandQueue] commandBuffer];
    auto buffer = [device newBufferWithLength:64 options:shared];
    auto blit = [command blitCommandEncoder];
    require(buffer && blit, "create Direct host fault fixture");
    [blit fillBuffer:buffer range:NSMakeRange(0, 64) value:1];
    [blit endEncoding];
    return command;
}

void reject(id<MTLDevice> device)
{
    auto command = blitCommand(device);
    [command commit];
    [command waitUntilCompleted];
    const auto records = readTrace();
    const auto& attempt = findRecord(records, 1, DMTraceKind::attempt);
    const auto count = [&](DMTraceKind kind) {
        return std::ranges::count(records, uint32_t(kind), [](const Record& record) { return record.meta.kind; });
    };
    require(command.status == MTLCommandBufferStatusError && command.error &&
            count(DMTraceKind::attempt) == 1 && !count(DMTraceKind::acceptance) && !count(DMTraceKind::completion) &&
            attempt.payload.status == kIOReturnBadArgument && attempt.meta.engine == unsigned(DirectHostOp::blit) &&
            !readStats().retired, "pre-acceptance rejection must leave exactly one attempt and no retirement");
    puts("One rejected blit attempt and zero retirements");
}

void lose(id<MTLDevice> device)
{
    auto queue = [device newCommandQueue];
    auto event = [device newSharedEvent];
    auto suspended = [queue commandBuffer];
    [suspended encodeWaitForEvent:event value:1];
    [suspended commit];
    auto follower = [queue commandBuffer];
    [follower commit];
    finish([[device newCommandQueue] commandBuffer]);
    require(suspended.status == MTLCommandBufferStatusScheduled && follower.status == MTLCommandBufferStatusCommitted,
            "loss fixture did not suspend a queue");
    auto fault = blitCommand(device);
    [fault commit];
    const auto waiting = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    require(waiting() && dmLoseConnection() && !dmLoseConnection(), "notify terminal host loss exactly once");
    for (id<MTLCommandBuffer> command in @[fault, suspended, follower]) {
        [command waitUntilCompleted];
        require(command.status == MTLCommandBufferStatusError && command.error &&
                !command.GPUStartTime && !command.GPUEndTime, "terminal loss did not finish a suspended command with an error");
    }
    event.signaledValue = 1;
    const auto records = readTrace();
    const auto& result = findRecord(records, 1, DMTraceKind::completion);
    require(result.payload.status == kIOReturnOffline && !readStats().retired,
            "lost submission published a successful retirement");
    puts("Terminal loss woke the blocked fence and suspended queue");
}
} // namespace dm05Fixture

static void dm05(id<MTLDevice> device, char** argv)
{
    auto queue = [device newCommandQueue];
    auto command = [queue commandBuffer];
    require(queue && command, "create Direct host queue and command buffer");
    finish(command);
    const std::string_view name = argv[5];
    if (name.ends_with("+reject"))
        dm05Fixture::reject(device);
    else if (name.ends_with("+loss"))
        withinTwoSeconds(^{ dm05Fixture::lose(device); });
    else if (name.find('+') == std::string_view::npos || name.ends_with("+real") || name.ends_with("+stub"))
        dm05Fixture::sparseLayoutAndTrace();
}
