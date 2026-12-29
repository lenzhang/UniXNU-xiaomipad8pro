/* SPDX-License-Identifier: BSD-2-Clause-Patent */

// Which memory the tiles of sparse resources (DirectSparse.inc) have: Metal 3's resource state encoder, and what Metal 4's queue
// asks of it. The GPU can neither change where a tile's memory is nor take a tile from a heap, and what it wrote may say which: the
// changes are the driver's work between two parts of the command buffer, after the jobs before them.
//
// Adapted from https://github.com/yzddmr6/onepluspad-2pro-macos b0ce91f9 and 5d6a7e1a, userland/metal/driver/ResourceStateEncoder.mm
// and metal4/Queue4.mm (BSD-2-Clause-Patent; tooling/metal/UPSTREAM). Changed: Direct's own tasks, and a move keeps what is in tiles
// whose halves the hardware swaps.

static void directSparseIgnored(const char* cause)
{
    char detail[96];
    std::snprintf(detail, sizeof(detail), "op=sparse_mapping cause=%.60s", cause);
    piano::direct::record_failure(piano::direct::FailureReason::texture_span_invalid, detail);
}

static tex::TileRegion directTileRegion(MTLOrigin at, MTLSize size)
{
    return {at.x, at.y, at.z, size.width, size.height, size.depth};
}
static tex::TileRegion directTileRow(NSRange range) { return {range.location, 0, 0, range.length, 1, 1}; }

// The tiles of a region of one level and slice of a texture, which may be a view. Metal ignores one that reaches beyond the level.
static std::vector<tex::SparseTile> directTilesOf(NAMDirectTexture* texture, const tex::TileRegion& region, NSUInteger level, NSUInteger slice)
{
    const auto& view = texture->_absoluteView;
    if (level < texture.mipmapLevelCount && slice < texture.numFaces * texture.arrayLength)
        if (auto tiles = texture->_sparse->tiles.within(region, view.base_mip + u32(level), view.base_layer + u32(slice)))
            return std::move(*tiles);
    directSparseIgnored("beyond_level");
    return {};
}

static void directMapTiles(NAMDirectTexture* texture, MTLSparseTextureMappingMode mode, MTLRegion region, NSUInteger level, NSUInteger slice)
{
    auto& sparse = *texture->_sparse;
    const uint32_t first = texture->_absoluteView.base_mip;
    // The levels of the tail get their memory together, whichever of them is named.
    if (level < texture.mipmapLevelCount && first + level >= sparse.tiles.tail_level) {
        if (sparse.tiles.tail_level < first)
            return directSparseIgnored("tail_outside_view");
        level = sparse.tiles.tail_level - first;
        region = MTLRegionMake2D(0, 0, sparse.tiles.tail_tiles, 1);
    }
    for (const auto& tile : directTilesOf(texture, directTileRegion(region.origin, region.size), level, slice)) {
        if (mode == MTLSparseTextureMappingModeUnmap) {
            sparse.unmap(tile);
        } else if (!sparse.map(tile)) {
            const NSUInteger bytes = sparse.heap->tileBytes;
            piano::direct::record_heap_full(bytes, render::unwrap(sparse.heap->backing.get()).size(), 0);
            return;
        }
    }
}

static void directMoveTiles(DirectSparse& source, const std::vector<tex::SparseTile>& from,
                            DirectSparse& destination, const std::vector<tex::SparseTile>& to)
{
    std::vector<uint32_t> swapped;
    for (size_t i = 0; i < std::min(from.size(), to.size()); ++i) {
        const auto place = source.tiles.place_of(from[i]);
        if (!place.memory || destination.tiles.place_of(to[i]).memory)
            continue;
        source.tiles.put(from[i], {});
        destination.tiles.put(to[i], place);
        if (source.tiles.swaps_halves(from[i]) != destination.tiles.swaps_halves(to[i]))
            swapped.push_back(place.tile);
    }
    if (swapped.empty())
        return;
    // While nothing has these tiles. The memory of a heap has a CPU view, whatever its storage mode is.
    source.bind();
    const NSUInteger bytes = source.heap->tileBytes;
    for (const uint32_t tile : swapped)
        DirectSparse::Tiles::swap_halves(render::unwrap(source.heap->backing.get()).contents().subspan(tile * bytes, bytes));
}

// Metal 4: the tiles get those of a heap from the one at `offset` on, or lose what they have.
static void directPlaceTiles(DirectSparse& sparse, const std::vector<tex::SparseTile>& tiles,
                             const std::shared_ptr<DirectSparseMemory>& memory, MTLSparseTextureMappingMode mode, NSUInteger offset)
{
    const bool maps = mode == MTLSparseTextureMappingModeMap;
    const uint64_t room = maps && memory ? render::unwrap(memory->backing.get()).size() / sparse.tiles.tile_bytes : 0;
    if (maps && (offset > room || tiles.size() > room - offset))
        return directSparseIgnored("beyond_heap");
    for (const auto& tile : tiles)
        sparse.tiles.put(tile, maps ? DirectSparse::Tiles::Place{memory, u32(offset++)} : DirectSparse::Tiles::Place{});
}
// Metal 4: the same memory at two places. Texels below 16 bytes read back in order only where both tiles are in columns and rows of
// pages of the same parity (SparseTiles::swaps_halves); no page table can change that.
static void directCopyTiles(const DirectSparse& source, const std::vector<tex::SparseTile>& from,
                            DirectSparse& destination, const std::vector<tex::SparseTile>& to)
{
    if (from.size() != to.size() || source.tiles.tile_bytes != destination.tiles.tile_bytes)
        return directSparseIgnored("tiles_of_another_size");
    std::vector<DirectSparse::Tiles::Place> places;   // first, for the two may be one resource's and overlap
    places.reserve(from.size());
    for (const auto& tile : from)
        places.push_back(source.tiles.place_of(tile));
    for (size_t i = 0; i < to.size(); ++i)
        destination.tiles.put(to[i], std::move(places[i]));
}

@interface NAMDirectResourceStateEncoder : NAMDirectEncoder <MTLResourceStateCommandEncoder>
// `change` runs on the worker, under the lock; then the resources of `sparse` get the memory it gave their tiles.
- (void)change:(std::vector<std::shared_ptr<DirectSparse>>)sparse by:(dispatch_block_t)change;
@end

@implementation NAMDirectResourceStateEncoder {
    std::vector<render::Blit> _arguments;   // of the indirect mappings, to where the CPU reads them
    std::vector<dispatch_block_t> _changes;
    std::vector<std::shared_ptr<DirectSparse>> _changed;
}
- (NSUInteger)getType { return 6; }   // as IOGPU.framework's own encoder answers
- (void)change:(std::vector<std::shared_ptr<DirectSparse>>)sparse by:(dispatch_block_t)change
{
    if (self.ended)
        return [self fail:@"Direct resource state encoder already ended"];
    for (auto& one : sparse)
        if (std::ranges::find(_changed, one) == _changed.end())
            _changed.push_back(std::move(one));
    _changes.push_back([change copy]);
}
// Only the textures of a sparse heap get their tiles from the driver.
- (NAMDirectTexture*)texture:(id<MTLTexture>)texture __attribute__((objc_direct))
{
    verifyObject((NAMDirectObject*)texture, NAMDirectTexture.class, self.device);
    auto* one = (NAMDirectTexture*)texture;
    if (!one || !one->_sparse || !one->_sparse->heap)
        throw std::invalid_argument("a mapping of a texture that is not from a sparse heap");
    [self.commandBuffer holdReference:one];
    return one;
}
- (void)updateTextureMapping:(id<MTLTexture>)texture mode:(MTLSparseTextureMappingMode)mode region:(MTLRegion)region
                    mipLevel:(NSUInteger)level slice:(NSUInteger)slice
{
    try {
        auto* one = [self texture:texture];
        [self change:{one->_sparse} by:^{ directMapTiles(one, mode, region, level, slice); }];
    } catch (const std::exception& error) {
        [self fail:@(error.what())];
    }
}
- (void)updateTextureMappings:(id<MTLTexture>)texture mode:(MTLSparseTextureMappingMode)mode regions:(const MTLRegion*)regions
                    mipLevels:(const NSUInteger*)levels slices:(const NSUInteger*)slices numRegions:(NSUInteger)count
{
    for (NSUInteger i = 0; i < count; ++i)
        [self updateTextureMapping:texture mode:mode region:regions[i] mipLevel:levels[i] slice:slices[i]];
}
- (void)updateTextureMapping:(id<MTLTexture>)texture mode:(MTLSparseTextureMappingMode)mode indirectBuffer:(id<MTLBuffer>)indirect
        indirectBufferOffset:(NSUInteger)offset
{
    try {
        auto* one = [self texture:texture];
        verifyObject((NAMDirectObject*)indirect, NAMDirectBuffer.class, self.device);
        auto* buffer = (NAMDirectBuffer*)indirect;
        if (!buffer || offset % 4 || offset > buffer.length || buffer.length - offset < sizeof(uint32_t))
            throw std::invalid_argument("invalid buffer of an indirect sparse mapping");
        // A count, then as many places, as they are at this point of the command buffer.
        const NSUInteger bytes = (buffer.length - offset) & ~NSUInteger(3);
        const auto read = allocateMetal(bytes);
        [self.commandBuffer holdReference:buffer];
        [self.commandBuffer trackRange:[buffer directRange].region(offset, bytes) write:false];
        const auto source = [buffer viewAt:offset length:bytes];
        const auto copy = render::Blit{source, {render::unwrap(read.get()), 0, bytes}, u32(bytes)};
        if (self.ended)
            return [self fail:@"Direct resource state encoder already ended"];
        _arguments.push_back(copy);
        [self change:{one->_sparse} by:^{
            const auto* words = static_cast<const std::byte*>(piano_render_buffer_contents(read.get()));
            const NSUInteger most = (bytes - sizeof(uint32_t)) / sizeof(MTLMapIndirectArguments);
            uint32_t count;
            std::memcpy(&count, words, sizeof(count));
            if (count > most)
                directSparseIgnored("indirect_beyond_buffer");
            for (NSUInteger i = 0; i < std::min<NSUInteger>(count, most); ++i) {
                MTLMapIndirectArguments at;
                std::memcpy(&at, words + sizeof(count) + i * sizeof(at), sizeof(at));
                directMapTiles(one, mode, MTLRegionMake3D(at.regionOriginX, at.regionOriginY, at.regionOriginZ, at.regionSizeWidth,
                                                          at.regionSizeHeight, at.regionSizeDepth), at.mipMapLevel, at.sliceId);
            }
        }];
    } catch (const std::exception& error) {
        [self fail:@(error.what())];
    }
}
- (void)moveTextureMappingsFromTexture:(id<MTLTexture>)source sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel
                          sourceOrigin:(MTLOrigin)sourceOrigin sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)destination
                      destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel
                     destinationOrigin:(MTLOrigin)destinationOrigin
{
    try {
        auto* from = [self texture:source];
        auto* to = [self texture:destination];
        if (from->_sparse->heap != to->_sparse->heap)
            throw std::invalid_argument("a move of mappings between two sparse heaps");
        [self change:{from->_sparse, to->_sparse} by:^{
            directMoveTiles(*from->_sparse, directTilesOf(from, directTileRegion(sourceOrigin, size), sourceLevel, sourceSlice),
                            *to->_sparse, directTilesOf(to, directTileRegion(destinationOrigin, size), destinationLevel, destinationSlice));
        }];
    } catch (const std::exception& error) {
        [self fail:@(error.what())];
    }
}
- (void)updateFence:(id<MTLFence>)fence { [self recordUpdateFence:fence]; }
- (void)waitForFence:(id<MTLFence>)fence { [self recordWaitForFence:fence]; }
- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before {}   // the changes wait for all jobs before them
- (void)insertSplit {}
- (void)endEncoding
{
    if (![self finish])
        return;
    if (!_changes.empty()) {
        const auto changes = std::move(_changes);
        const auto changed = std::move(_changed);
        [self.commandBuffer recordEncoderTask:^{
            // Compute work of this window is not among the render engine's pending jobs.
            directResyncWork();
            std::lock_guard lock(directSparseLock());
            for (dispatch_block_t change : changes)
                change();
            for (const auto& sparse : changed)
                sparse->bind();
        } afterCompute:nullptr uploads:nullptr blits:&_arguments];
    }
    [self.commandBuffer endEncoder:nil];
}
@end

static std::shared_ptr<DirectPassSampling> directResourceStatePassSampling(MTLResourceStatePassDescriptor* descriptor, id<MTLDevice> device)
{
    return directPassSampling(descriptor.sampleBufferAttachments, device,
        [](MTLResourceStatePassSampleBufferAttachmentDescriptor* a) {
            return std::array<std::pair<NSUInteger, DirectSamplePoint>, 2>{{
                {a.startOfEncoderSampleIndex, DirectSamplePoint::start}, {a.endOfEncoderSampleIndex, DirectSamplePoint::end}}};
        });
}
