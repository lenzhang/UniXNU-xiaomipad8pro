/* SPDX-License-Identifier: MIT */

// Reflection of AIR "visible" (stitchable) functions: -[MTLFunction returnType]
// and -[MTLFunction arguments] for what Core Image compiles from CIKL source.
//
// Core Image's Metal-side CIKernelReflection::reflect() reads those two
// properties from the function it gets back from newFunctionWithName:, then
// consolidate()s them with its own FOSL reflection of the same kernel. The
// Direct function used to answer neither, so the Metal side had zero arguments
// and type 2: Photo Booth logged `CIKernel type reflection is not consistent
// across Metal (2) and FOSL (1) for fishEye kernel` and then stored into the
// empty argument vector (SIGSEGV at consolidate+184, Step 74). Real Metal fills
// them from the stitching descriptor the compiler leaves in the AIR
// (!air.visible -> !air.stitching_info), which is all this file decodes: a
// bounds-checked reader for the few LLVM bitcode records that hold metadata, a
// metallib function lookup, and the MSL type descriptors (struct with its type
// name, vector, matrix, texture, sampler, reference) mapped onto the same
// MTLType family real Metal returns.

#include <CommonCrypto/CommonDigest.h>
#include <map>
#include <string>

namespace directVisible {

struct BitReader {
    const uint8_t* data = nullptr;
    size_t bits = 0, pos = 0;
    bool bad = false;
    uint64_t read(unsigned n)
    {
        if (n > 64 || pos + n > bits) {
            bad = true;
            pos = bits;
            return 0;
        }
        uint64_t value = 0;
        for (unsigned done = 0; done < n;) {
            const unsigned shift = unsigned(pos & 7), take = std::min(8u - shift, n - done);
            value |= uint64_t((data[pos >> 3] >> shift) & ((1u << take) - 1)) << done;
            done += take;
            pos += take;
        }
        return value;
    }
    uint64_t vbr(unsigned n)
    {
        if (n < 2 || n > 32) {
            bad = true;
            return 0;
        }
        const uint64_t high = uint64_t(1) << (n - 1);
        uint64_t value = 0;
        for (unsigned shift = 0; !bad; shift += n - 1) {
            const uint64_t piece = read(n);
            if (shift < 64)
                value |= (piece & (high - 1)) << shift;
            if (!(piece & high))
                break;
            if (shift > 64)
                bad = true;
        }
        return value;
    }
    void align32()
    {
        pos = (pos + 31) & ~size_t(31);
        if (pos > bits) {
            bad = true;
            pos = bits;
        }
    }
};

struct AbbrevOp {
    uint8_t kind; // 0 literal, 1 fixed, 2 vbr, 3 array, 4 char6, 5 blob
    uint64_t value;
};
using Abbrev = std::vector<AbbrevOp>;

struct Record {
    uint32_t code = 0;
    std::vector<uint64_t> ops;
    const uint8_t* blob = nullptr;
    size_t blobSize = 0;
};

struct Value {
    uint8_t kind = 0; // 1 function, 2 other global, 3 constant
    bool integer = false;
    uint64_t offset = 0, length = 0; // strtab range of a global
    int64_t number = 0;
};

struct MD {
    uint8_t kind = 0; // 0 string, 1 node, 2 value
    std::string text;
    std::vector<uint64_t> ops; // node operands: metadata id + 1, 0 is null
    uint64_t value = 0;
};

struct Module {
    std::vector<Value> values;
    std::vector<MD> metadata;
    std::map<std::string, std::vector<uint64_t>> named;
    std::map<uint64_t, std::vector<Abbrev>> blockInfo;
    std::string strtab;
    unsigned version = 0;
    bool unsupported = false;
};

static Abbrev readAbbrev(BitReader& r)
{
    Abbrev result;
    const uint64_t count = r.vbr(5);
    for (uint64_t i = 0; i < count && !r.bad; ++i) {
        if (r.read(1)) {
            result.push_back({0, r.vbr(8)});
            continue;
        }
        const unsigned encoding = unsigned(r.read(3));
        if (encoding == 1 || encoding == 2)
            result.push_back({uint8_t(encoding), r.vbr(5)});
        else if (encoding >= 3 && encoding <= 5)
            result.push_back({uint8_t(encoding), 0});
        else
            r.bad = true;
    }
    return result;
}

static void readAbbreviated(BitReader& r, const Abbrev& abbrev, Record& record)
{
    auto scalar = [&](const AbbrevOp& op) -> uint64_t {
        switch (op.kind) {
        case 0:
            return op.value;
        case 1:
            if (op.value > 64) {
                r.bad = true;
                return 0;
            }
            return r.read(unsigned(op.value));
        case 2:
            return op.value ? r.vbr(unsigned(op.value)) : 0;
        case 4: {
            static const char table[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._";
            return uint8_t(table[r.read(6)]);
        }
        default:
            r.bad = true;
            return 0;
        }
    };
    bool first = true;
    auto put = [&](uint64_t value) {
        if (first) {
            record.code = uint32_t(value);
            first = false;
        } else {
            record.ops.push_back(value);
        }
    };
    for (size_t i = 0; i < abbrev.size() && !r.bad; ++i) {
        const auto& op = abbrev[i];
        if (op.kind == 3) { // array: the element encoding is the last operand
            if (i + 2 != abbrev.size()) {
                r.bad = true;
                return;
            }
            const uint64_t count = r.vbr(6);
            if (count > r.bits - r.pos) {
                r.bad = true;
                return;
            }
            for (uint64_t n = 0; n < count && !r.bad; ++n)
                put(scalar(abbrev[i + 1]));
            return;
        }
        if (op.kind == 5) {
            const uint64_t size = r.vbr(6);
            r.align32();
            if (r.bad || size > (r.bits - r.pos) / 8) {
                r.bad = true;
                return;
            }
            record.blob = r.data + (r.pos >> 3);
            record.blobSize = size_t(size);
            r.pos += size_t(size) * 8;
            r.align32();
            continue;
        }
        put(scalar(op));
    }
}

static void handleRecord(Module& m, uint64_t block, const Record& rec, uint64_t& infoTarget, std::string& pendingName)
{
    switch (block) {
    case 0: // BLOCKINFO
        if (rec.code == 1 && !rec.ops.empty())
            infoTarget = rec.ops[0];
        break;
    case 8: // MODULE
        if (rec.code == 1 && !rec.ops.empty()) {
            m.version = unsigned(rec.ops[0]);
        } else if (rec.code == 7 || rec.code == 8 || rec.code == 9 || rec.code == 14 || rec.code == 15) {
            Value v;
            v.kind = rec.code == 8 ? 1 : 2;
            if (rec.ops.size() >= 2) {
                v.offset = rec.ops[0];
                v.length = rec.ops[1];
            }
            m.values.push_back(v);
        }
        break;
    case 11: // module-level CONSTANTS
        if (rec.code != 1) {
            Value v;
            v.kind = 3;
            if (rec.code == 4 && !rec.ops.empty()) {
                const uint64_t raw = rec.ops[0];
                v.integer = true;
                v.number = (raw & 1) ? -int64_t(raw >> 1) : int64_t(raw >> 1);
            }
            m.values.push_back(v);
        }
        break;
    case 15: // METADATA
        switch (rec.code) {
        case 35: { // STRINGS: [count, offset of characters] + blob of vbr6 lengths and characters
            if (rec.ops.size() < 2 || !rec.blob || rec.ops[1] > rec.blobSize || rec.ops[0] > rec.blobSize * 8) {
                m.unsupported = true;
                break;
            }
            BitReader lengths;
            lengths.data = rec.blob;
            lengths.bits = size_t(rec.ops[1]) * 8;
            size_t at = size_t(rec.ops[1]);
            for (uint64_t i = 0; i < rec.ops[0]; ++i) {
                const uint64_t n = lengths.vbr(6);
                if (lengths.bad || n > rec.blobSize - at) {
                    m.unsupported = true;
                    break;
                }
                MD md;
                md.text.assign(reinterpret_cast<const char*>(rec.blob) + at, size_t(n));
                at += size_t(n);
                m.metadata.push_back(std::move(md));
            }
            break;
        }
        case 2: // VALUE: [type, value id]
            if (rec.ops.size() == 2) {
                MD md;
                md.kind = 2;
                md.value = rec.ops[1];
                m.metadata.push_back(std::move(md));
            } else {
                m.unsupported = true;
            }
            break;
        case 3: // NODE
        case 5: { // DISTINCT_NODE
            MD md;
            md.kind = 1;
            md.ops = rec.ops;
            m.metadata.push_back(std::move(md));
            break;
        }
        case 4: // NAME
            pendingName.clear();
            for (uint64_t c : rec.ops)
                pendingName.push_back(char(c));
            break;
        case 10: // NAMED_NODE
            m.named[pendingName] = rec.ops;
            pendingName.clear();
            break;
        case 6: // KIND
        case 36: // GLOBAL_DECL_ATTACHMENT
        case 38: // INDEX_OFFSET
        case 39: // INDEX
            break;
        default: // anything else defines a node this reader does not model: numbering would drift
            m.unsupported = true;
        }
        break;
    case 23: // STRTAB
        if (rec.code == 1 && rec.blob)
            m.strtab.assign(reinterpret_cast<const char*>(rec.blob), rec.blobSize);
        break;
    }
}

static void walk(BitReader& r, Module& m, uint64_t block, unsigned width, unsigned depth)
{
    std::vector<Abbrev> abbrevs;
    if (auto found = m.blockInfo.find(block); found != m.blockInfo.end())
        abbrevs = found->second;
    uint64_t infoTarget = ~uint64_t(0);
    std::string pendingName;
    while (!r.bad && r.pos < r.bits) {
        if (depth > 8) {
            r.bad = true;
            return;
        }
        const uint64_t id = r.read(width);
        if (id == 0) { // END_BLOCK
            r.align32();
            return;
        }
        if (id == 1) { // ENTER_SUBBLOCK
            const uint64_t sub = r.vbr(8);
            const unsigned subWidth = unsigned(r.vbr(4));
            r.align32();
            const uint64_t words = r.read(32);
            if (r.bad || subWidth < 2 || subWidth > 32 || words > (r.bits - r.pos) / 32) {
                r.bad = true;
                return;
            }
            if (sub == 0 || sub == 8 || sub == 11 || sub == 15 || sub == 23)
                walk(r, m, sub, subWidth, depth + 1);
            else
                r.pos += size_t(words) * 32;
            continue;
        }
        if (id == 2) { // DEFINE_ABBREV
            Abbrev abbrev = readAbbrev(r);
            if (block == 0 && infoTarget != ~uint64_t(0))
                m.blockInfo[infoTarget].push_back(std::move(abbrev));
            else if (block != 0)
                abbrevs.push_back(std::move(abbrev));
            else
                r.bad = true;
            continue;
        }
        Record rec;
        if (id == 3) { // UNABBREV_RECORD
            rec.code = uint32_t(r.vbr(6));
            const uint64_t count = r.vbr(6);
            if (count > r.bits - r.pos) {
                r.bad = true;
                return;
            }
            for (uint64_t i = 0; i < count && !r.bad; ++i)
                rec.ops.push_back(r.vbr(6));
        } else if (id - 4 < abbrevs.size()) {
            readAbbreviated(r, abbrevs[size_t(id - 4)], rec);
        } else {
            r.bad = true;
        }
        if (!r.bad)
            handleRecord(m, block, rec, infoTarget, pendingName);
    }
}

// Parses one bitcode module (raw or in the 0x0B17C0DE wrapper).
static bool parseModule(const uint8_t* data, size_t size, Module& m)
{
    if (size >= 20 && data[0] == 0xDE && data[1] == 0xC0 && data[2] == 0x17 && data[3] == 0x0B) {
        uint32_t offset, length;
        std::memcpy(&offset, data + 8, 4);
        std::memcpy(&length, data + 12, 4);
        if (offset > size || length > size - offset)
            return false;
        data += offset;
        size = length;
    }
    if (size < 8 || data[0] != 'B' || data[1] != 'C' || data[2] != 0xC0 || data[3] != 0xDE)
        return false;
    BitReader r;
    r.data = data;
    r.bits = size * 8;
    r.pos = 32;
    walk(r, m, ~uint64_t(0), 2, 0);
    return !r.bad && !m.unsupported && m.version >= 2;
}

// The bitcode of one function inside a metallib container ("MTLB"), or the
// whole buffer when it already is a single module.
static bool functionBitcode(const uint8_t* data, size_t size, const std::string& name,
                            const uint8_t*& bitcode, size_t& bitcodeSize, const uint8_t** hash = nullptr)
{
    if (hash)
        *hash = nullptr;
    if (size < 4 || std::memcmp(data, "MTLB", 4)) {
        bitcode = data;
        bitcodeSize = size;
        return true;
    }
    auto u64 = [&](size_t at) -> uint64_t {
        uint64_t v = 0;
        if (at <= size && size - at >= 8)
            std::memcpy(&v, data + at, 8);
        return v;
    };
    if (size < 0x58)
        return false;
    const uint64_t listAt = u64(0x18), bitcodeAt = u64(0x48), bitcodeLength = u64(0x50);
    if (bitcodeAt > size || bitcodeLength > size - bitcodeAt || listAt > size || size - listAt < 4)
        return false;
    uint32_t count;
    std::memcpy(&count, data + listAt, 4);
    size_t at = size_t(listAt) + 4;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t entry;
        // The entry size counts its own four bytes; the tag list ends at ENDT,
        // which (unlike the other tags) carries no length.
        if (size - at < 4)
            return false;
        std::memcpy(&entry, data + at, 4);
        if (entry < 4 || entry > size - at)
            return false;
        const size_t end = at + entry;
        at += 4;
        std::string entryName;
        uint64_t bitcodeOffset = 0, moduleSize = 0;
        bool haveOffset = false, haveSize = false;
        const uint8_t* entryHash = nullptr;
        for (size_t p = at; end - p >= 4;) {
            if (!std::memcmp(data + p, "ENDT", 4))
                break;
            if (end - p < 6)
                return false;
            uint16_t length;
            std::memcpy(&length, data + p + 4, 2);
            if (length > end - p - 6)
                return false;
            const uint8_t* payload = data + p + 6;
            if (!std::memcmp(data + p, "NAME", 4))
                entryName.assign(reinterpret_cast<const char*>(payload), strnlen(reinterpret_cast<const char*>(payload), length));
            else if (!std::memcmp(data + p, "HASH", 4) && length == 32)
                entryHash = payload;
            else if (!std::memcmp(data + p, "OFFT", 4) && length >= 24) {
                std::memcpy(&bitcodeOffset, payload + 16, 8);
                haveOffset = true;
            } else if (!std::memcmp(data + p, "MDSZ", 4) && length >= 8) {
                std::memcpy(&moduleSize, payload, 8);
                haveSize = true;
            }
            p += 6 + length;
        }
        if (entryName == name && haveOffset && haveSize && bitcodeOffset <= bitcodeLength &&
            moduleSize <= bitcodeLength - bitcodeOffset) {
            bitcode = data + bitcodeAt + bitcodeOffset;
            bitcodeSize = size_t(moduleSize);
            if (hash)
                *hash = entryHash;
            return true;
        }
        at = end;
    }
    return false;
}

} // namespace directVisible

// What real Metal returns: returnType is an MTLType (typeName is a Core Image
// SPI read), every argument is a by-value binding (type 29 struct, 18
// scalar/vector) whose dataTypeDescription is the MSL type, and a Core Image
// Sampler/Destination struct carries its type name and members.
@interface NAMDirectVisibleType : MTLType {
@public
    MTLDataType _dataType;
}
@end

@implementation NAMDirectVisibleType
- (MTLDataType)dataType { return _dataType; }
- (NSString*)typeName { return nil; }
@end

@interface NAMDirectVisibleStructType : NAMDirectStructType {
@public
    NSString* _typeName;
}
@end

@implementation NAMDirectVisibleStructType
- (NSString*)typeName { return _typeName; }
@end

@interface NAMDirectVisibleArgument : NAMDirectArgument {
@public
    MTLType* _typeDescription;
}
@end

@implementation NAMDirectVisibleArgument
- (MTLType*)dataTypeDescription { return _typeDescription; }
- (NSUInteger)arrayLength { return 0; }
@end

@interface NAMDirectVisibleSignature : NSObject {
@public
    MTLType* returnType;
    NSArray<MTLArgument*>* arguments;
}
@end

@implementation NAMDirectVisibleSignature
@end

namespace directVisible {

static const MD* operand(const Module& m, const MD& node, size_t index)
{
    if (node.kind != 1 || index >= node.ops.size() || node.ops[index] == 0 || node.ops[index] - 1 >= m.metadata.size())
        return nullptr;
    return &m.metadata[size_t(node.ops[index] - 1)];
}

static std::string text(const Module& m, const MD& node, size_t index)
{
    const MD* md = operand(m, node, index);
    return md && md->kind == 0 ? md->text : std::string();
}

static int64_t integer(const Module& m, const MD& node, size_t index)
{
    const MD* md = operand(m, node, index);
    if (!md || md->kind != 2 || md->value >= m.values.size() || !m.values[size_t(md->value)].integer)
        return 0;
    return m.values[size_t(md->value)].number;
}

static MTLDataType scalarBase(const std::string& tag)
{
    static const std::pair<const char*, MTLDataType> table[] = {
        {"air.float_type", MTLDataTypeFloat}, {"air.half_type", MTLDataTypeHalf},
        {"air.int_type", MTLDataTypeInt},     {"air.uint_type", MTLDataTypeUInt},
        {"air.short_type", MTLDataTypeShort}, {"air.ushort_type", MTLDataTypeUShort},
        {"air.char_type", MTLDataTypeChar},   {"air.uchar_type", MTLDataTypeUChar},
        {"air.bool_type", MTLDataTypeBool},
    };
    for (const auto& entry : table)
        if (tag == entry.first)
            return entry.second;
    return MTLDataTypeNone;
}

struct Converted {
    MTLDataType dataType = MTLDataTypeNone;
    NSUInteger size = 0, alignment = 0;
    NAMDirectVisibleStructType* structType = nil;
    NAMDirectPointerType* pointerType = nil;
    NAMDirectTextureReferenceType* textureType = nil;
};

static bool convert(const Module& m, const MD& desc, unsigned depth, Converted& out)
{
    if (depth > 6)
        return false;
    const std::string kind = text(m, desc, 0);
    out.size = NSUInteger(integer(m, desc, 1));
    out.alignment = NSUInteger(integer(m, desc, 2));
    if (const auto base = scalarBase(kind)) {
        out.dataType = base;
        return true;
    }
    if (kind == "air.vector_type") {
        const MD* element = operand(m, desc, 4);
        const int64_t count = integer(m, desc, 5);
        const auto base = element ? scalarBase(text(m, *element, 0)) : MTLDataTypeNone;
        if (!base || count < 2 || count > 4)
            return false;
        out.dataType = MTLDataType(base + count - 1);
        return true;
    }
    if (kind == "air.matrix_type") {
        const MD* element = operand(m, desc, 4);
        const int64_t columns = integer(m, desc, 5), rows = integer(m, desc, 6);
        const auto base = element ? scalarBase(text(m, *element, 0)) : MTLDataTypeNone;
        if ((base != MTLDataTypeFloat && base != MTLDataTypeHalf) || columns < 2 || columns > 4 || rows < 2 || rows > 4)
            return false;
        out.dataType = MTLDataType((base == MTLDataTypeFloat ? MTLDataTypeFloat2x2 : MTLDataTypeHalf2x2) +
                                   (columns - 2) * 3 + (rows - 2));
        return true;
    }
    if (kind == "air.sampler_type") {
        out.dataType = MTLDataTypeSampler;
        return true;
    }
    if (kind == "air.texture_2d_type") {
        const MD* element = operand(m, desc, 4);
        const std::string access = text(m, desc, 5);
        auto* type = [NAMDirectTextureReferenceType new];
        type->_textureDataType = element ? scalarBase(text(m, *element, 0)) : MTLDataTypeNone;
        type->_textureType = MTLTextureType2D;
        type->_access = access == "write" ? MTLBindingAccessWriteOnly
                        : access == "read_write" ? MTLBindingAccessReadWrite : MTLBindingAccessReadOnly;
        type->_depthTexture = NO;
        out.dataType = MTLDataTypeTexture;
        out.textureType = type;
        return true;
    }
    if (kind == "air.lvalue_reference_type") {
        const MD* pointee = operand(m, desc, 4);
        Converted inner;
        if (!pointee || !convert(m, *pointee, depth + 1, inner))
            return false;
        auto* type = [NAMDirectPointerType new];
        type->_elementType = inner.dataType;
        type->_dataSize = inner.size;
        type->_alignment = inner.alignment;
        type->_access = MTLBindingAccessReadOnly;
        type->_elementIsArgumentBuffer = NO;
        out.dataType = MTLDataTypePointer;
        out.pointerType = type;
        return true;
    }
    if (kind == "air.struct_type") {
        const MD* fields = operand(m, desc, 5);
        auto* type = [NAMDirectVisibleStructType new];
        type->_typeName = [NSString stringWithUTF8String:text(m, desc, 4).c_str()] ?: @"";
        NSMutableArray* members = [NSMutableArray array];
        NSMutableDictionary* byName = [NSMutableDictionary dictionary];
        for (size_t i = 0; fields && i < fields->ops.size(); ++i) {
            const MD* field = operand(m, *fields, i);
            const MD* fieldType = field ? operand(m, *field, 3) : nullptr;
            Converted inner;
            if (!field || text(m, *field, 0) != "air.record_field" || !fieldType || !convert(m, *fieldType, depth + 1, inner))
                return false;
            auto* member = [NAMDirectStructMember new];
            member->_memberName = [NSString stringWithUTF8String:text(m, *field, 4).c_str()] ?: @"";
            member->_offset = NSUInteger(integer(m, *field, 1));
            member->_dataType = inner.dataType;
            member->_structType = inner.structType;
            member->_pointerType = inner.pointerType;
            member->_textureReferenceType = inner.textureType;
            [members addObject:member];
            byName[member->_memberName] = member;
        }
        type->_members = members;
        type->_byName = byName;
        out.dataType = MTLDataTypeStruct;
        out.structType = type;
        return true;
    }
    return false;
}

// The type behind a stitching_type node (its operand 1 is the MSL descriptor).
static MTLType* typeOf(const Module& m, const MD* stitching, bool& isStruct)
{
    const MD* desc = stitching && text(m, *stitching, 0) == "air.stitching_type" ? operand(m, *stitching, 1) : nullptr;
    Converted converted;
    isStruct = false;
    if (!desc || !convert(m, *desc, 0, converted))
        return nil;
    if (converted.structType) {
        isStruct = true;
        return converted.structType;
    }
    auto* type = [NAMDirectVisibleType new];
    type->_dataType = converted.dataType;
    return type;
}

static NAMDirectVisibleSignature* decode(NAMDirectFunction* function)
{
    NSData* bytes = function.libraryBytes;
    NSString* name = function.entryName ?: function.name;
    if (!bytes.length || !name.length)
        return nil;
    const std::string wanted = name.UTF8String;
    const uint8_t* bitcode = nullptr;
    size_t bitcodeSize = 0;
    Module m;
    const bool found = functionBitcode(static_cast<const uint8_t*>(bytes.bytes), bytes.length, wanted, bitcode, bitcodeSize);
    const bool parsed = found && parseModule(bitcode, bitcodeSize, m);
    if (!parsed)
        return nil;
    auto named = m.named.find("air.visible");
    if (named == m.named.end())
        return nil;
    for (uint64_t id : named->second) {
        if (id >= m.metadata.size() || m.metadata[size_t(id)].kind != 1)
            continue;
        const MD& visible = m.metadata[size_t(id)];
        const MD* symbol = operand(m, visible, 0);
        if (!symbol || symbol->kind != 2 || symbol->value >= m.values.size())
            continue;
        const Value& global = m.values[size_t(symbol->value)];
        if (global.kind != 1 || global.offset > m.strtab.size() || global.length > m.strtab.size() - global.offset ||
            m.strtab.compare(size_t(global.offset), size_t(global.length), wanted) != 0 || global.length != wanted.size())
            continue;
        for (size_t i = 1; i < visible.ops.size(); ++i) {
            const MD* info = operand(m, visible, i);
            if (!info || text(m, *info, 0) != "air.stitching_info")
                continue;
            auto* signature = [NAMDirectVisibleSignature new];
            bool isStruct = false;
            signature->returnType = typeOf(m, operand(m, *info, 1), isStruct);
            NSMutableArray* arguments = [NSMutableArray array];
            for (size_t a = 2; a < info->ops.size(); ++a) {
                const MD* argument = operand(m, *info, a);
                if (!argument || text(m, *argument, 0) != "air.stitching_argument")
                    return nil;
                MTLType* type = typeOf(m, operand(m, *argument, 1), isStruct);
                if (!type)
                    return nil;
                auto* result = [NAMDirectVisibleArgument new];
                result->binding = {};
                result->binding.type = isStruct ? 29 : 18;
                result->argumentName = [NSString stringWithUTF8String:text(m, *argument, 2).c_str()] ?: @"";
                result->_typeDescription = type;
                [arguments addObject:result];
            }
            signature->arguments = arguments;
            return signature;
        }
    }
    return nil;
}

} // namespace directVisible

static NAMDirectVisibleSignature* directVisibleSignature(NAMDirectFunction* function)
{
    static char key;
    @synchronized(function) {
        id cached = objc_getAssociatedObject(function, &key);
        if (!cached) {
            cached = directVisible::decode(function) ?: (id)[NSNull null];
            objc_setAssociatedObject(function, &key, cached, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        return cached == [NSNull null] ? nil : cached;
    }
}

@interface NAMDirectFunction (NAMDirectVisibleReflection)
- (MTLType*)returnType;
- (NSArray<MTLArgument*>*)arguments;
@end

@implementation NAMDirectFunction (NAMDirectVisibleReflection)
- (MTLType*)returnType
{
    NAMDirectVisibleSignature* signature = directVisibleSignature(self);
    return signature ? signature->returnType : nil;
}
- (NSArray<MTLArgument*>*)arguments
{
    NAMDirectVisibleSignature* signature = directVisibleSignature(self);
    return signature ? signature->arguments : nil;
}
@end

// -[MTLFunction bitCodeHash] is a pointer to 32 bytes (r^{?=[32C]}) that Core
// Image copies into its pipeline cache key for every kernel it builds; the
// missing selector answered NULL and CI::MetalKernel::MetalKernel dereferenced
// it (the crash that follows the reflection fix). Real Metal returns the
// SHA-256 the compiler stored for the function; take the library's own HASH tag
// and hash the function name and library bytes when the library has none.
typedef struct {
    unsigned char bytes[32];
} NAMDirectBitCodeHash;

static NSData* directFunctionHash(NAMDirectFunction* function)
{
    static char key;
    @synchronized(function) {
        NSData* cached = objc_getAssociatedObject(function, &key);
        if (!cached) {
            NSData* bytes = function.libraryBytes;
            NSString* name = function.entryName ?: function.name;
            unsigned char digest[CC_SHA256_DIGEST_LENGTH] = {};
            const uint8_t *bitcode = nullptr, *stored = nullptr;
            size_t bitcodeSize = 0;
            if (bytes.length && name.length &&
                directVisible::functionBitcode(static_cast<const uint8_t*>(bytes.bytes), bytes.length, name.UTF8String,
                                               bitcode, bitcodeSize, &stored) && stored) {
                std::memcpy(digest, stored, sizeof(digest));
            } else {
                CC_SHA256_CTX context;
                CC_SHA256_Init(&context);
                if (name.length)
                    CC_SHA256_Update(&context, name.UTF8String, CC_LONG(strlen(name.UTF8String)));
                if (bytes.length)
                    CC_SHA256_Update(&context, bytes.bytes, CC_LONG(bytes.length));
                CC_SHA256_Final(digest, &context);
            }
            cached = [NSData dataWithBytes:digest length:sizeof(digest)];
            objc_setAssociatedObject(function, &key, cached, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        return cached;
    }
}

@interface NAMDirectFunction (NAMDirectBitCodeHash)
- (const NAMDirectBitCodeHash*)bitCodeHash;
@end

@implementation NAMDirectFunction (NAMDirectBitCodeHash)
- (const NAMDirectBitCodeHash*)bitCodeHash
{
    return reinterpret_cast<const NAMDirectBitCodeHash*>(directFunctionHash(self).bytes);
}
@end
