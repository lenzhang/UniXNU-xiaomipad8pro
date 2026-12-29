/* SPDX-License-Identifier: BSD-2-Clause-Patent */

// Buffers and textures that get their memory tile by tile while they are in use: Metal 3's from a sparse heap, Metal 4's from a
// placement heap. DirectSparseEncoder.inc has the calls that change it.
//
// Adapted from https://github.com/yzddmr6/onepluspad-2pro-macos b0ce91f9 and 5d6a7e1a (BSD-2-Clause-Patent; tooling/metal/UPSTREAM).

static constexpr NSUInteger kDirectSparseTileBytes = 16384;   // of MTLSparsePageSize16, which a heap has that names none

// The memory of a heap, in tiles.
struct DirectSparseMemory {
    BufferHandle backing;
    std::vector<uint32_t> free;   // the tiles of a sparse heap that nothing has, the next one last
    NSUInteger tileBytes = 0;     // of a sparse heap
    // A move can leave two resources referring to a tile until the source
    // unbind succeeds. Count both, including changes still awaiting a reply.
    std::vector<uint32_t> references = {};
    struct Released {
        std::function<bool()> reclaimed;
        std::vector<uint32_t> tiles;
    };
    std::vector<Released> released = {};

    void drop(uint32_t tile)
    {
        if (!--references[tile])
            free.push_back(tile); // capacity for the whole heap was allocated at creation
    }
    void collect()
    {
        std::erase_if(released, [&](const Released& batch) {
            if (!batch.reclaimed())
                return false;
            for (auto tile : batch.tiles)
                drop(tile);
            return true;
        });
    }
};

static bool directSparseSupported()
{
    return render::unwrap(gDirectDeviceState->backend->render).sparse_supported();
}

// Held while a tile changes its owner: the worker maps, and a texture that goes away gives its tiles back on any thread.
static std::mutex& directSparseLock()
{
    static auto* lock = new std::mutex;   // never destroyed: objects outlive the exit handlers
    return *lock;
}

// What the views of one texture, or a buffer, have in common.
struct DirectSparse {
    using Tiles = tex::SparseTiles<DirectSparseMemory>;

    Tiles tiles;
    BufferHandle addresses;                     // the resource's own, which has no memory but the tiles
    std::shared_ptr<DirectSparseMemory> heap;   // the sparse heap that a texture's tiles come from; none for placement sparse

    DirectSparse(auto&& shape, uint32_t tileBytes) : tiles(shape, tileBytes) {}
    DirectSparse(const DirectSparse&) = delete;
    DirectSparse& operator=(const DirectSparse&) = delete;
    std::vector<uint32_t> retiring; // heap tiles still reachable through the old leaves

    ~DirectSparse()
    {
        if (!heap)
            return;
        std::lock_guard lock(directSparseLock());
        // Other views or jobs can keep the address BO alive. Even its last
        // release can be deferred by the kernel. Never recycle on a failed free.
        try {
            tiles.take_all([&](const Tiles::Place& place) { retiring.push_back(place.tile); });
            if (!retiring.empty()) {
                heap->collect();
                heap->released.push_back({render::unwrap(addresses.get()).sparse_reclaimed(), std::move(retiring)});
            }
        } catch (...) {
            // Without a retirement record the heap must keep the tiles reserved.
        }
    }

    // The rest is for the worker, under the lock.
    void place(const tex::SparseTile& tile, uint32_t index)
    {
        tiles.put(tile, {heap, index});
        ++heap->references[index];
    }
    bool map(const tex::SparseTile& tile)
    {
        if (tiles.place_of(tile).memory)
            return true;
        if (heap->free.empty())
            heap->collect();
        if (heap->free.empty())
            return false;
        place(tile, heap->free.back());
        heap->free.pop_back();
        return true;
    }
    void unmap(const tex::SparseTile& tile)
    {
        const auto old = tiles.place_of(tile);
        if (!old.memory)
            return;
        retiring.push_back(old.tile);
        try {
            tiles.put(tile, {});
        } catch (...) {
            retiring.pop_back();
            throw;
        }
    }
    void bind()
    {
        auto& engine = render::unwrap(gDirectDeviceState->backend->render);
        for (const auto& change : tiles.changes())
            engine.bind_pages(render::unwrap(addresses.get()),
                              change.memory ? render::unwrap(change.memory->backing.get()) : render::RenderBuffer{}, change.pages);
        // A throw from any BoBind, including a later batch, leaves both
        // lists intact. Replaying the desired mappings is idempotent.
        tiles.acknowledge();
        for (auto tile : retiring)
            heap->drop(tile);
        retiring.clear();
    }
};

static uint64_t directSparsePlaced(const DirectSparse& sparse)
{
    std::lock_guard lock(directSparseLock());
    return sparse.tiles.placed_bytes();
}

static BufferHandle directSparseAddresses(uint64_t bytes)
{
    return {render::wrap(render::unwrap(gDirectDeviceState->backend->render).allocate_sparse(bytes)), piano_render_buffer_destroy};
}

// Zero for no sparse page size.
static uint32_t directSparseTileBytes(NSInteger page)
{
    return page < MTLSparsePageSize16 || page > MTLSparsePageSize256 ? 0 : 16384u << 2 * (page - MTLSparsePageSize16);
}

// In texels; zero for a texture that cannot be sparse.
static MTLSize directSparseTileSize(MTLTextureType type, MTLPixelFormat pixelFormat, NSUInteger samples, NSInteger page)
{
    const auto format = directFormat(pixelFormat);
    const uint32_t bytes = directSparseTileBytes(page);
    if (!format || !bytes || samples > 8 || !directSparseSupported())
        return MTLSizeMake(0, 0, 0);
    const bool oneRow = type == MTLTextureType1D || type == MTLTextureType1DArray || type == MTLTextureTypeTextureBuffer;
    const auto& info = tex::format_info(format->texture);
    const auto shape = tex::sparse_tile_shape(info, oneRow ? tex::TextureType::d1 : tex::TextureType::d2, uint32_t(samples), bytes);
    return shape ? MTLSizeMake(shape->width * info.block_width, shape->height * info.block_height, 1) : MTLSizeMake(0, 0, 0);
}

static std::optional<tex::TextureLayout> tryDirectTextureLayout(MTLTextureDescriptor* desc, tex::Format format,
    const char*& error, bool owned, uint64_t offset, NSUInteger pitch, uint32_t surfaceCode, NSUInteger plane);

static std::optional<tex::TextureLayout> directSparseLayout(MTLTextureDescriptor* desc, tex::Format format, uint32_t tileBytes,
                                                            const char*& error)
{
    const auto plain = tryDirectTextureLayout(desc, format, error, false, 0, 0, 0, 0);
    if (!plain)
        return std::nullopt;
    auto spec = plain->spec();
    if (tex::video_codec(format) || !tex::sparse_tile_shape(tex::format_info(format), spec.type, spec.samples, tileBytes)) {
        error = "a texture of this pixel format or type cannot be sparse";
        return std::nullopt;
    }
    spec.mode = tex::LayoutMode::tiled;
    spec.every_level_tiled = true;
    auto layout = tex::TextureLayout::try_create(spec, error);
    if (!layout)
        return std::nullopt;
    try {
        (void)tex::pack_texture(*layout, {}, {uint64_t{1} << 32, layout->size_bytes()});
    } catch (const std::exception&) {
        // The planes of small levels lie whole pages apart; a volume's descriptor has no room for as many as some would need.
        error = "the GPU cannot address the small levels of this sparse volume";
        return std::nullopt;
    }
    return layout;
}

// A driver's own words into a buffer that may have no CPU view, between the jobs before it and those after it.
[[maybe_unused]] static void directStoreWords(const render::BufferView& view, const void* words, size_t bytes)
{
    if (const auto memory = view.buffer.contents(); !memory.empty()) {
        std::memcpy(memory.data() + view.offset, words, bytes);
        return;
    }
    auto& engine = render::unwrap(gDirectDeviceState->backend->render);
    auto staging = engine.allocate(bytes);
    std::memcpy(staging.contents().data(), words, bytes);
    engine.blit(render::Blit{{staging}, view, uint32_t(bytes)}, "sparse store");
}

static std::shared_ptr<DirectSparseMemory> directSparseMemory(id<MTLHeap> heap);   // none for another object
