#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the cross-library Metal function lookup without an Apple device or Direct backend.

Provenance: the reproduction shipped with the S47 review (REVIEW-innergors-codex.md, 2026-12-16,
P1 "unrelated executable shader entries can satisfy a library-local miss"), extended with the
cases the scope fix must keep: an absent optional entry stays nil, own-library hits still work,
Core Image TYPE 4/5 entries still resolve across libraries, a same-name TYPE 4 stitchable
entry wins over an earlier TYPE 5 precompiled kernel, and explicit dependencies keep their
precedence.

Run with a revision argument (default HEAD). The Objective-C classes and lookup body are
extracted from that revision; the fixture supplies the metadata that metalLibrary() normally
populates. A case that needs a mechanism the revision does not have (the library registry, the
dependency loop) reports SKIP instead of failing. Expected: the pre-fix branch fails case (a);
the fixed branch and claude/next exit 0.
"""
import os
import pathlib
import subprocess
import sys
import tempfile

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

revision = sys.argv[1] if len(sys.argv) > 1 else "HEAD"
repo_root = pathlib.Path(__file__).resolve().parents[5]
source_path = "tooling/metal/c179/direct/DirectMetal.inc"
source = subprocess.check_output(["git", "show", f"{revision}:{source_path}"], env=GIT_ENV, text=True, cwd=repo_root)
current = (repo_root / source_path).read_text()

objects = current[current.index("@interface NAMDirectDynamicLibrary :"):
                  current.index("static NSData* directFunctionBitcode")]
lookup = source[source.index("@interface NAMDirectLibrary :"):
                source.index("- (id<MTLFunction>)newFunctionWithName:(NSString*)name constantValues:")]
registration = "" if "static void registerDirectLibrary(" in lookup else (
    "static void registerDirectLibrary(NAMDirectLibrary*) {}\n")
features = ("static const bool kCrossLibraryRegistry = %s;\n"
            "static const bool kDependencyLookup = %s;\n") % (
    "true" if "directLibrarySnapshot" in lookup else "false",
    "true" if "NAMDirectDynamicLibrary* dependency in _dependencies" in lookup else "false")

program = r'''
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstring>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <utility>
#include <cstdint>
@interface NAMDirectObject : NSObject
@property(nonatomic,strong) id<MTLDevice> device;
@end
@implementation NAMDirectObject
@end
using DirectAirLibrary = std::shared_ptr<struct PianoNamAirLibrary>;
''' + objects + r'''
@implementation NAMDirectDynamicLibrary
@end
@implementation NAMDirectFunction
@end
''' + lookup + "\n@end\n" + registration + features + r'''
// A well-formed MTLB with an empty raw name table: only the entries dictionary can answer.
static NSData* emptyRawTable()
{
    auto* bytes = [NSMutableData dataWithLength:88];
    auto* header = static_cast<uint8_t*>(bytes.mutableBytes);
    memcpy(header, "MTLB", 4);
    uint64_t listAt = 80;
    memcpy(header + 24, &listAt, sizeof(listAt));
    return [bytes copy];
}

// A well-formed MTLB whose raw type table carries the given (name, TYPE) entries. The walker reads:
// magic at 0, a uint64 list offset at 24, a uint32 count there, then per entry a uint32 size,
// NAME/TYPE tags (tag, uint16 length, value) and ENDT.
static NSData* metallibRawTable(const std::vector<std::pair<std::string, uint8_t>>& list)
{
    size_t entriesBytes = 0;
    for (const auto& item : list)
        entriesBytes += 4 + (4 + 2 + item.first.size()) + (4 + 2 + 1) + 4;
    const uint64_t listAt = 88;
    const size_t length = listAt + 4 + entriesBytes;
    auto* bytes = [NSMutableData dataWithLength:length];
    auto* header = static_cast<uint8_t*>(bytes.mutableBytes);
    memcpy(header, "MTLB", 4);
    memcpy(header + 24, &listAt, sizeof(listAt));
    const uint32_t count = uint32_t(list.size());
    memcpy(header + listAt, &count, sizeof(count));
    size_t at = listAt + 4;
    for (const auto& item : list) {
        const uint32_t size = uint32_t(4 + (4 + 2 + item.first.size()) + (4 + 2 + 1) + 4);
        memcpy(header + at, &size, sizeof(size));
        size_t t = at + 4;
        memcpy(header + t, "NAME", 4); t += 4;
        const uint16_t nameLength = uint16_t(item.first.size());
        memcpy(header + t, &nameLength, sizeof(nameLength)); t += 2;
        memcpy(header + t, item.first.data(), nameLength); t += nameLength;
        memcpy(header + t, "TYPE", 4); t += 4;
        const uint16_t one = 1;
        memcpy(header + t, &one, sizeof(one)); t += 2;
        header[t] = item.second; t += 1;
        memcpy(header + t, "ENDT", 4);
        at += size;
    }
    return [bytes copy];
}

static NAMDirectLibrary* fixtureWithBytes(id<MTLDevice> device, NSDictionary* entries, NSData* bytes)
{
    auto* library = [NAMDirectLibrary new];
    library.device = device;
    library.bytes = bytes;
    library.entries = entries;
    registerDirectLibrary(library);
    return library;
}

static NAMDirectLibrary* fixture(id<MTLDevice> device, NSDictionary* entries)
{
    return fixtureWithBytes(device, entries, emptyRawTable());
}

int main()
{
    @autoreleasepool {
        auto device = (id<MTLDevice>)[NSObject new];
        int failures = 0;
        // (a) An unrelated executable library's ordinary entry must not answer a library-local miss:
        // Apple's newFunctionWithName: returns nil when THAT library lacks the function.
        auto* unrelated = fixture(device, @{@"optional_kernel": @(MTLFunctionTypeKernel)});
        auto* requested = fixture(device, @{@"baseline_kernel": @(MTLFunctionTypeKernel)});
        auto* function = (NAMDirectFunction*)[requested newFunctionWithName:@"optional_kernel"];
        if (function) {
            fprintf(stderr, "FAIL (a): absent optional_kernel resolved from unrelated executable; "
                    "functionType=%lu carryingUnrelatedBytes=%d\n",
                    (unsigned long)function.functionType, function.libraryBytes == unrelated.bytes);
            ++failures;
        } else {
            puts("PASS (a): missing optional function remains nil despite unrelated library");
        }
        // (b) The own library's ordinary entry still resolves, with the library's own bytes.
        auto* own = (NAMDirectFunction*)[requested newFunctionWithName:@"baseline_kernel"];
        if (own && own.functionType == MTLFunctionTypeKernel && own.libraryBytes == requested.bytes)
            puts("PASS (b): own-library ordinary entry resolves with the library's own bytes");
        else { fprintf(stderr, "FAIL (b): own-library ordinary entry did not resolve\n"); ++failures; }
        // (c) Core Image raw TYPE 5 (kernel, Apple answers functionType 4) and TYPE 4 (visible)
        // entries still resolve across libraries, carrying the resolving library's bytes.
        if (kCrossLibraryRegistry) {
            auto* carrier = fixtureWithBytes(device, @{},
                metallibRawTable({{"ci_kernel_alpha", 5}, {"visible_beta", 4}}));
            auto* alpha = (NAMDirectFunction*)[requested newFunctionWithName:@"ci_kernel_alpha"];
            if (alpha && alpha.functionType == 4 && alpha.libraryBytes == carrier.bytes)
                puts("PASS (c): Core Image TYPE 5 entry resolves across libraries with the carrying bytes");
            else { fprintf(stderr, "FAIL (c): TYPE 5 entry did not resolve across libraries\n"); ++failures; }
            auto* beta = (NAMDirectFunction*)[requested newFunctionWithName:@"visible_beta"];
            if (beta && beta.functionType == MTLFunctionTypeVisible && beta.libraryBytes == carrier.bytes)
                puts("PASS (c): TYPE 4 visible entry resolves across libraries with the carrying bytes");
            else { fprintf(stderr, "FAIL (c): TYPE 4 entry did not resolve across libraries\n"); ++failures; }
            auto* precompiled = fixtureWithBytes(device, @{}, metallibRawTable({{"ci_dual_kind", 5}}));
            (void)precompiled;
            auto* stitchable = fixtureWithBytes(device, @{}, metallibRawTable({{"ci_dual_kind", 4}}));
            auto* dual = (NAMDirectFunction*)[requested newFunctionWithName:@"ci_dual_kind"];
            if (dual && dual.functionType == MTLFunctionTypeVisible && dual.libraryBytes == stitchable.bytes)
                puts("PASS (c): TYPE 4 stitchable entry wins over an earlier same-name TYPE 5 kernel");
            else { fprintf(stderr, "FAIL (c): registry selected precompiled AIR for a stitchable name\n"); ++failures; }
        } else {
            puts("SKIP (c): revision has no cross-library registry; Core Image names stay library-local");
        }
        // (d) An explicitly supplied dependency still resolves with the dependency's bytes, and the
        // own library keeps precedence over it.
        if (kDependencyLookup) {
            auto* dependency = [NAMDirectDynamicLibrary new];
            dependency.bytes = metallibRawTable({{"dep_kernel", 5}, {"dep_visible", 4}});
            dependency.dependencies = @[];
            auto* withDep = fixture(device, @{});
            withDep.dependencies = @[dependency];
            auto* fn = (NAMDirectFunction*)[withDep newFunctionWithName:@"dep_kernel"];
            if (fn && fn.functionType == 4 && fn.libraryBytes == dependency.bytes)
                puts("PASS (d): explicit dependency still resolves with the dependency's bytes");
            else { fprintf(stderr, "FAIL (d): explicit dependency did not resolve\n"); ++failures; }
            auto* ownDep = fixture(device, @{@"dep_kernel": @(MTLFunctionTypeKernel)});
            ownDep.dependencies = @[dependency];
            auto* fn2 = (NAMDirectFunction*)[ownDep newFunctionWithName:@"dep_kernel"];
            if (fn2 && fn2.functionType == MTLFunctionTypeKernel && fn2.libraryBytes == ownDep.bytes)
                puts("PASS (d): own-library entry keeps precedence over the dependency");
            else { fprintf(stderr, "FAIL (d): own entry did not win over the dependency\n"); ++failures; }
        } else {
            puts("SKIP (d): revision has no dependency lookup");
        }
        if (failures) {
            fprintf(stderr, "FAIL: %d lookup case(s) failed\n", failures);
            return 1;
        }
        puts("PASS: lookup scope cases complete");
        return 0;
    }
}
'''

with tempfile.TemporaryDirectory(prefix="innergors-lookup-") as directory:
    path = pathlib.Path(directory)
    test_source = path / "lookup.mm"
    binary = path / "lookup"
    test_source.write_text(program)
    subprocess.run(["xcrun", "--sdk", "macosx", "clang++", "-std=c++20", "-O2",
                    "-fobjc-arc", "-Wno-protocol", "-Wno-objc-protocol-property-synthesis", str(test_source),
                    "-framework", "Foundation", "-framework", "Metal", "-o", str(binary)], check=True)
    sys.exit(subprocess.run([str(binary)]).returncode)
