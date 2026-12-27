/* SPDX-License-Identifier: MIT */
// DM_DEFAULT_MODES: +real +stub +hold +timeout +busy +reject +loss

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

// SubmitJob: the packed record (no pins) behind the tunnel header.
IOReturn submitJob(const NativeAdrenoSubmitCommands& commands, void* reply, size_t bytes)
{
    std::vector<std::byte> message(8 + NativeAdrenoAbiSubmitJobBytes(commands.buffer_count, commands.access_count, 0));
    const std::array<uint32_t, 2> header{0x4e544e4c, NativeAdrenoMethodSubmitJob};
    std::memcpy(message.data(), header.data(), sizeof(header));
    if (NativeAdrenoEncodeSubmitJob(commands, nullptr, 0, 0, message.data() + 8, message.size() - 8) != message.size() - 8)
        return kIOReturnBadArgument;
    return IOConnectCallStructMethod(hostConnection, 17, message.data(), message.size(), reply, reply ? &bytes : nullptr);
}

constexpr uint64_t address = UINT64_C(0x170000000), bytes = 2 * 1024 * 1024, page = 4096;
constexpr uint32_t rootOffset = 0, childOffset = 256, cycleOffset = 512, depthChainBase = 576,
                   vertexCode = 1024, fragmentCode = 1152, vertexTable = 2048,
                   counterOffset = 3072, writebackOffset = 3096, computePreambleOffset = 3200,
                   fragmentTable = 4096, typedBufOffset = 6144, textureOffset = 8192,
                   storageTexOffset = 24576, computeRootOffset = 49152, npotTexOffset = 65536;
constexpr uint32_t computeTag = 0x453b17;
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
                !(record.payload.flags & DMTraceShortBuffer), "invalid Direct host trace payload");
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

std::vector<uint32_t> computeProgram(Mapping& buffer, uint32_t tag = computeTag)
{
    constexpr uint32_t thread = CP_THREAD_CONTROL_0_THREAD(CP_SET_THREAD_BR) | CP_THREAD_CONTROL_0_CONCURRENT_BIN_DISABLE;
    std::vector<uint32_t> preamble{pm4_pkt7_hdr(CP_THREAD_CONTROL, 1), thread,
        pm4_pkt7_hdr(CP_EVENT_WRITE7, 1), CACHE_INVALIDATE7, pm4_pkt7_hdr(CP_WAIT_FOR_IDLE, 0)};
    // The stream-start block the engine's compute preamble carries (pm4.cpp build_preamble), on the
    // thread already selected, then the cs_state update.
    std::ranges::copy(piano::a830::render::stream_registers(), std::back_inserter(preamble));
    const auto update = SP_UPDATE_CNTL(A8XX, .cs_state = true);
    appendRegister(preamble, update.reg, {static_cast<uint32_t>(update.value)});
    preamble.insert(preamble.end(), {pm4_pkt7_hdr(CP_WAIT_FOR_IDLE, 0), pm4_pkt7_hdr(CP_WAIT_FOR_ME, 0),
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
        uint32_t(address + writebackOffset), hi, tag,
        pm4_pkt7_hdr(CP_WAIT_FOR_IDLE, 0), pm4_pkt7_hdr(CP_BARRIER, 1), 1,
        pm4_pkt7_hdr(CP_REG_TO_MEM, 3), 0x400808e7u, uint32_t(address + counterOffset + 8), hi,
        pm4_pkt7_hdr(CP_WAIT_MEM_WRITES, 0)});
    return program;
}

void sparseLayoutAndTrace()
{
    auto dmSetup = symbol<decltype(&::dmHostSetup)>("dmHostSetup");
    require(!dmSetup(DirectHostMode::native, 0, false),
            "Direct host mock setup must refuse reconfiguration on a live connection");

    constexpr uint32_t vertexIdentity = 10, fragmentIdentity = 20;
    constexpr uint64_t firstLogicalID = UINT64_C(0x100000100);
    std::vector<uint32_t> child;
    appendAddress(child, REG_A6XX_SP_VS_BASE, address + vertexCode);
    appendRegister(child, REG_A6XX_SP_VS_INSTR_SIZE, {1});
    appendAddress(child, REG_A6XX_SP_PS_BASE, address + fragmentCode);
    appendRegister(child, REG_A6XX_SP_PS_INSTR_SIZE, {1});
    appendAddress(child, REG_A7XX_SP_GFX_BINDLESS_BASE(0), (address + vertexTable) | BINDLESS_DESCRIPTOR_64B);
    appendAddress(child, REG_A7XX_SP_GFX_BINDLESS_BASE(1), (address + fragmentTable) | BINDLESS_DESCRIPTOR_64B);
    appendRegister(child, REG_A6XX_SP_GFX_BINDLESS_INVALIDATE, {1});
    child.insert(child.end(), {pm4_pkt7_hdr(CP_DRAW_INDX_OFFSET, 3), 0, 1, 3});
    const std::array<uint32_t, 4> root{
        pm4_pkt7_hdr(CP_INDIRECT_BUFFER, 3), uint32_t(address + childOffset), uint32_t(address >> 32),
        uint32_t(child.size())
    };
    const auto layout = tex::TextureLayout::create({
        .format = tex::Format::rgba8_unorm, .mode = tex::LayoutMode::ubwc, .width = 64, .height = 32});
    require(layout.mips().front().mode == tex::LayoutMode::ubwc, "synthetic texture selected UBWC");
    const auto npotLayout = tex::TextureLayout::create({
        .format = tex::Format::rgba8_unorm, .mode = tex::LayoutMode::ubwc, .width = 1088, .height = 260});
    require(npotLayout.mips().front().mode == tex::LayoutMode::ubwc, "non-power-of-two texture selected UBWC");
    const auto descriptor = tex::pack_texture(layout, {}, {address + textureOffset, layout.size_bytes()}).sampled;
    const auto storageDesc = tex::pack_texture(layout, {}, {address + storageTexOffset, layout.size_bytes()}).storage;
    const auto npotDesc = tex::pack_texture(npotLayout, {}, {address + npotTexOffset, npotLayout.size_bytes()}).sampled;
    const auto typedDesc = tex::pack_typed_buffer({
        .format = tex::Format::rgba32_float, .offset = 0, .element_count = 8}, {address + typedBufOffset, 256});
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
        slots[1] = typedDesc;
        slots[2] = storageDesc;
        slots[3] = sampler;
        slots[6] = descriptor;

        const uint32_t rwAccess = uint32_t(bytes / page) | NativeAdrenoAccessFlagRead | NativeAdrenoAccessFlagWrite;
        NativeAdrenoSubmitCommands wireSubmit{};
        wireSubmit.buffer_count = 1;
        wireSubmit.buffers[0] = {handle, address, sizeof(root)};
        wireSubmit.manifest_flags = NativeAdrenoManifestFlagHasManifest | NativeAdrenoManifestFlagComplete;
        wireSubmit.access_count = 1;
        wireSubmit.accesses[0] = {handle, 0, rwAccess, cpuTag};
        auto submit = [&](uint64_t seq, bool valid) {
            std::array<uint8_t, 7> kinds{0, 4, 2, 3, 0, 0, 1};
            const uint8_t samplerKind = 3;
            const DMLayoutKey vertex{seq, 17, vertexIdentity, 0, 2, 0, true};
            const DMLayoutKey fragment{seq, 19, fragmentIdentity, 0, 3, 1, true};
            require(dmSetLayout(&vertex, 1, &samplerKind) && dmSetLayout(&fragment, kinds.size(), kinds.data()),
                    "register two indexed roots for the same submission");
            kinds.fill(0xff); // The interposer must have copied this declaration.
            NativeAdrenoAbiSubmitReply out{};
            wireSubmit.manifest_seq = firstLogicalID + seq - 1;
            const auto status = submitJob(wireSubmit, &out, sizeof(out));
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
        submit(3, false); // Corrupted UBWC flag address past BO end.
        slots[6] = descriptor;
        buffer.at<uint32_t>(rootOffset)[1] = uint32_t(pastEnd);
        submit(4, false); // Corrupted child IB reference past BO end.
        std::ranges::copy(root, buffer.at<uint32_t>(rootOffset));
        slots[0][0] = 1;
        submit(5, false); // Corrupted hole at slot zero must be detected.
        slots[0] = {};
        slots[3][0] |= A8XX_TEX_SAMP_0_MIPMAPING_DIS;
        submit(6, false); // Illegal mip filter combination on sampler slot 3.
        slots[3] = sampler;
        slots[6] = npotDesc;
        submit(7, true); // Non-power-of-two UBWC flag buffer dimensions must validate.
        slots[6] = descriptor;

        const auto program = computeProgram(buffer);
        wireSubmit.buffers[0] = {handle, address + computeRootOffset, program.size() * sizeof(uint32_t)};
        std::ranges::copy(program, buffer.at<uint32_t>(computeRootOffset));
        constexpr std::array<uint8_t, 7> computeKinds{0, 4, 2, 3, 0, 0, 1};
        dmSetSingleLayout(0, computeKinds.size(), computeKinds.data());
        wireSubmit.manifest_seq = firstLogicalID + 7;
        NativeAdrenoAbiSubmitReply compute{};
        const auto computed = submitJob(wireSubmit, &compute, sizeof(compute));
        if (computed != kIOReturnSuccess)
            throw std::runtime_error("SubmitJob compute returned " + std::to_string(computed));
        require(compute.fence && wire(NativeAdrenoMethodWaitFence, NativeAdrenoAbiWaitFence{compute.fence, 1'000'000}) ==
                kIOReturnSuccess && *buffer.at<uint32_t>(writebackOffset) == computeTag,
                "retire SubmitJob through the compute mock and verify its writeback tag");
        dmSetSingleLayout(0, computeKinds.size(), computeKinds.data());
        wireSubmit.manifest_seq = firstLogicalID + 8;
        slots[7][15] = 1;
        require(submitJob(wireSubmit, &compute, sizeof(compute)) == kIOReturnBadArgument,
                "compute descriptor root requires a separate zero sentinel");
        slots[7] = {};

        // Self-referencing child IB must stop with DMTraceCycle instead of looping.
        const std::array<uint32_t, 4> selfCycle{
            pm4_pkt7_hdr(CP_INDIRECT_BUFFER, 3), uint32_t(address + cycleOffset), uint32_t(address >> 32), 4u
        };
        std::ranges::copy(selfCycle, buffer.at<uint32_t>(cycleOffset));
        wireSubmit.buffers[0] = {handle, address + cycleOffset, sizeof(selfCycle)};
        wireSubmit.manifest_seq = firstLogicalID + 9;
        require(submitJob(wireSubmit, &compute, sizeof(compute)) == kIOReturnBadArgument,
                "self-referencing child IB must fail before acceptance");

        // Nine-deep child IB chain hits the depth-8 capture limit explicitly.
        for (uint32_t level = 0; level < 9; ++level) {
            const uint32_t next = depthChainBase + (level + 1) * 16;
            const std::array<uint32_t, 4> link = level < 8 ? std::array<uint32_t, 4>{
                pm4_pkt7_hdr(CP_INDIRECT_BUFFER, 3), uint32_t(address + next), uint32_t(address >> 32), 4u
            } : std::array<uint32_t, 4>{pm4_pkt7_hdr(CP_NOP, 3), 0u, 0u, 0u};
            std::ranges::copy(link, buffer.at<uint32_t>(depthChainBase + level * 16));
        }
        wireSubmit.buffers[0] = {handle, address + depthChainBase, 16};
        wireSubmit.manifest_seq = firstLogicalID + 10;
        require(submitJob(wireSubmit, &compute, sizeof(compute)) == kIOReturnBadArgument,
                "over-deep child IB chain must fail before acceptance");
    }

    const auto records = readTrace(); // The original mapping and BO are already gone.
    const auto& attempt = findRecord(records, 1, DMTraceKind::attempt);
    const auto& accepted = findRecord(records, 1, DMTraceKind::acceptance);
    const auto& finished = findRecord(records, 1, DMTraceKind::completion);
    require(attempt.meta.engine == unsigned(DirectHostOp::render) && attempt.payload.logicalID == firstLogicalID &&
            !(attempt.payload.flags & DMTraceCaptureLimit) &&
            accepted.payload.parent == attempt.index + 1 &&
            finished.payload.parent == accepted.index + 1 && accepted.payload.fence == finished.payload.fence,
            "graphics trace engine, logical ID or parent/completion link");
    const auto& manifest = findRecord(records, 1, DMTraceKind::manifest);
    require(manifest.meta.handle == handle && manifest.meta.length == bytes && manifest.payload.cpuTag == cpuTag &&
            manifest.payload.pagesAndFlags == (uint32_t(bytes / page) | NativeAdrenoAccessFlagRead | NativeAdrenoAccessFlagWrite),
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

    const auto& vertexSlot = findRecord(records, 1, DMTraceKind::slot);
    const auto& typedSlot = findRecord(records, 1, DMTraceKind::slot, 1 * sizeof(tex::TextureDescriptor));
    const auto& storageSlot = findRecord(records, 1, DMTraceKind::slot, 2 * sizeof(tex::TextureDescriptor));
    const auto& mip = findRecord(records, 1, DMTraceKind::slot, 3 * sizeof(tex::TextureDescriptor));
    const auto& texture = findRecord(records, 1, DMTraceKind::slot, 6 * sizeof(tex::TextureDescriptor));
    const auto& badTail = findRecord(records, 2, DMTraceKind::attempt);
    const auto& badFlag = findRecord(records, 3, DMTraceKind::attempt);
    const auto& badChild = findRecord(records, 4, DMTraceKind::attempt);
    const auto& badHole = findRecord(records, 5, DMTraceKind::attempt);
    const auto& badSampler = findRecord(records, 6, DMTraceKind::attempt);
    const auto& npotAttempt = findRecord(records, 7, DMTraceKind::attempt);
    const auto& compute = findRecord(records, 8, DMTraceKind::attempt);
    const auto& computeTexture = findRecord(records, 8, DMTraceKind::slot, 6 * sizeof(tex::TextureDescriptor));
    const auto& badSentinel = findRecord(records, 9, DMTraceKind::attempt);
    const auto& cycleAttempt = findRecord(records, 10, DMTraceKind::attempt);
    const auto& depthAttempt = findRecord(records, 11, DMTraceKind::attempt);
    const auto& truncatedChild = findRecord(records, 11, DMTraceKind::ib, depthChainBase + 8 * 16);
    // Both stage roots begin at logical slot zero.
    const auto fragmentHole = std::ranges::find_if(records, [](const Record& record) {
        return record.meta.seq == 1 && record.meta.kind == uint32_t(DMTraceKind::slot) &&
               record.payload.root == fragmentIdentity && record.payload.slot == 0;
    });
    const auto mipLayout = layout.mips().front();
    require(fragmentHole != records.end() && fragmentHole->payload.slotKind == 0 &&
            matches(*fragmentHole, tex::TextureDescriptor{}) && vertexSlot.payload.root == vertexIdentity &&
            vertexSlot.payload.generation == 17 && matches(vertexSlot, sampler) && matches(mip, sampler) &&
            typedSlot.payload.slotKind == 4 && typedSlot.payload.dataHandle == handle &&
            typedSlot.payload.dataOffset == typedBufOffset && typedSlot.payload.dataBytes == 8 * 16 &&
            matches(typedSlot, typedDesc) &&
            storageSlot.payload.slotKind == 2 && storageSlot.payload.dataHandle == handle &&
            storageSlot.payload.dataOffset == storageTexOffset + mipLayout.offset &&
            storageSlot.payload.flagHandle == handle &&
            storageSlot.payload.flagOffset == storageTexOffset + mipLayout.flag_offset &&
            matches(storageSlot, storageDesc) &&
            texture.payload.root == fragmentIdentity && texture.payload.generation == 19 &&
            texture.payload.set == 1 && texture.payload.stage == 3 && texture.payload.bind == 0 &&
            texture.payload.slotKind == 1 && texture.payload.slot == 6 && matches(texture, descriptor) &&
            texture.payload.dataHandle == handle && texture.payload.dataOffset == textureOffset + mipLayout.offset &&
            texture.payload.flagHandle == handle && texture.payload.flagOffset == textureOffset + mipLayout.flag_offset &&
            texture.payload.dataAddress == address + texture.payload.dataOffset &&
            texture.payload.flagAddress == address + texture.payload.flagOffset,
            "indexed layout trace lost a root, hole, typed buffer, storage texture, trilinear sampler or UBWC offset");
    require(badTail.payload.status == kIOReturnBadArgument && badFlag.payload.status == kIOReturnBadArgument &&
            badChild.payload.status == kIOReturnBadArgument && (badChild.payload.flags & DMTraceUnmapped) &&
            badHole.payload.status == kIOReturnBadArgument && badSampler.payload.status == kIOReturnBadArgument &&
            npotAttempt.payload.status == kIOReturnSuccess &&
            badSentinel.payload.status == kIOReturnBadArgument &&
            cycleAttempt.payload.status == kIOReturnBadArgument && (cycleAttempt.payload.flags & DMTraceCycle) &&
            depthAttempt.payload.status == kIOReturnBadArgument && (depthAttempt.payload.flags & DMTraceCaptureLimit) &&
            (truncatedChild.payload.flags & DMTraceCaptureLimit) && truncatedChild.payload.capturedBytes == 0 &&
            readStats().retired == 3,
            "corrupt tail, flag, child, hole, sampler, sentinel, cycle or depth-truncated child failed check");
    require(compute.meta.method == NativeAdrenoMethodSubmitJob && compute.meta.engine == unsigned(DirectHostOp::compute) &&
            compute.meta.tag == computeTag && compute.payload.logicalID == firstLogicalID + 7 &&
            computeTexture.payload.root == 0 && computeTexture.payload.bind == 0 &&
            computeTexture.payload.stage == 1 && computeTexture.payload.flagOffset == texture.payload.flagOffset &&
            matches(computeTexture, descriptor), "SubmitJob compute routing or indexed layout disagrees with the graphics mock");
    puts("Sparse roots, trilinear sampler, UBWC offsets, copied IBs, cycle/depth limits and negative controls passed");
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

void hold(id<MTLDevice> device)
{
    auto command = blitCommand(device);
    [command commit];
    const auto waiting = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    const auto release = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
    require(waiting() && command.status != MTLCommandBufferStatusCompleted && !readStats().retired,
            "hold mode did not park fence wait before release");
    release();
    [command waitUntilCompleted];
    const auto records = readTrace();
    const auto& attempt = findRecord(records, 1, DMTraceKind::attempt);
    const auto& accepted = findRecord(records, 1, DMTraceKind::acceptance);
    const auto& finished = findRecord(records, 1, DMTraceKind::completion);
    require(command.status == MTLCommandBufferStatusCompleted && !command.error && readStats().retired == 1 &&
            accepted.payload.parent == attempt.index + 1 && finished.payload.parent == accepted.index + 1 &&
            finished.payload.status == kIOReturnSuccess, "hold mode did not complete cleanly after release");
    puts("Hold mode parked fence wait and completed after release");
}

void timeout(id<MTLDevice> device)
{
    auto command = blitCommand(device);
    auto completed = dispatch_semaphore_create(0);
    [command addCompletedHandler:^(id<MTLCommandBuffer>) { dispatch_semaphore_signal(completed); }];
    [command commit];
    require(dispatch_semaphore_wait(completed, dispatch_time(DISPATCH_TIME_NOW, 7 * NSEC_PER_SEC)) == 0,
            "the held blit exceeded the command retirement deadline");
    const auto records = readTrace();
    const auto& accepted = findRecord(records, 1, DMTraceKind::acceptance);
    const auto& finished = findRecord(records, 1, DMTraceKind::completion);
    require(command.status == MTLCommandBufferStatusError && command.error && !readStats().retired &&
            finished.payload.parent == accepted.index + 1 && finished.payload.status == kIOReturnTimeout,
            "timeout mode did not record a timed-out completion without retirement");
    puts("Timeout mode failed wait cleanly without retiring");
}

void busy()
{
    const auto layout = tex::TextureLayout::create({
        .format = tex::Format::rgba8_unorm, .mode = tex::LayoutMode::ubwc, .width = 64, .height = 32});
    const auto descriptor = tex::pack_texture(layout, {}, {address + textureOffset, layout.size_bytes()}).sampled;
    const auto sampler = tex::sampler_slot(tex::pack_sampler({
        .min_filter = tex::Filter::linear, .mag_filter = tex::Filter::linear, .mip_filter = tex::MipFilter::linear}));
    Mapping buffer;
    buffer.open();
    auto* slots = buffer.at<tex::TextureDescriptor>(fragmentTable);
    slots[3] = sampler;
    slots[6] = descriptor;
    const auto program = computeProgram(buffer);
    std::ranges::copy(program, buffer.at<uint32_t>(computeRootOffset));
    NativeAdrenoSubmitCommands submit{};
    submit.buffer_count = 1;
    submit.buffers[0] = {buffer.bo.handle, address + computeRootOffset, program.size() * sizeof(uint32_t)};
    constexpr std::array<uint8_t, 7> kinds{0, 0, 0, 3, 0, 0, 1};
    dmSetSingleLayout(0, kinds.size(), kinds.data());
    NativeAdrenoAbiSubmitReply first{}, second{};
    require(submitJob(submit, &first, sizeof(first)) == kIOReturnSuccess && first.fence,
            "busy mode first compute submission");
    require(submitJob(submit, &second, sizeof(second)) == kIOReturnBusy && !second.fence,
            "busy mode second concurrent submission must return busy");
    require(wire(NativeAdrenoMethodWaitFence, NativeAdrenoAbiWaitFence{first.fence, 1'000'000}) == kIOReturnSuccess,
            "busy mode retire first submission");
    dmSetSingleLayout(0, kinds.size(), kinds.data());
    require(submitJob(submit, &second, sizeof(second)) == kIOReturnSuccess && second.fence &&
            wire(NativeAdrenoMethodWaitFence, NativeAdrenoAbiWaitFence{second.fence, 1'000'000}) == kIOReturnSuccess,
            "busy mode retry after draining slot");
    const auto records = readTrace();
    const auto& busyAttempt = findRecord(records, 2, DMTraceKind::attempt);
    const auto busyAcceptances = std::ranges::count_if(records, [](const Record& record) {
        return record.meta.seq == 2 && record.meta.kind == uint32_t(DMTraceKind::acceptance);
    });
    require(busyAttempt.meta.method == NativeAdrenoMethodSubmitJob &&
            busyAttempt.meta.engine == unsigned(DirectHostOp::compute) &&
            busyAttempt.payload.status == kIOReturnBusy && !busyAcceptances &&
            readStats().busy == 1 && readStats().retired == 2,
            "busy mode trace or stats mismatch");
    puts("Busy mode rejected the second slot, traced busy attempt and retired after drain");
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
    else if (name.ends_with("+hold"))
        withinTwoSeconds(^{ dm05Fixture::hold(device); });
    else if (name.ends_with("+timeout"))
        dm05Fixture::timeout(device);
    else if (name.ends_with("+busy"))
        dm05Fixture::busy();
    else if (name.find('+') == std::string_view::npos || name.ends_with("+real") || name.ends_with("+stub"))
        dm05Fixture::sparseLayoutAndTrace();
}
