/* SPDX-License-Identifier: MIT */

// Photo Booth's log (Step 75) carries, once each: "Unable to find a compatible slice for binary
// archive at …/ubershader_archive_bin.metallib" and "… at …/ci_uberwrapper_bin.metallib".
// `+[CIKernelLibrary(Internal) internalBinaryArchiveWithName:device:]` asks
// `+[_MTLBinaryArchive archiveTypeAtURL:device:error:]` what the file is: Metal reads it, composes
// this device's slice id (`+[MTLLoader sliceIDForDevice:…]`, from `targetDeviceArchitecture`) and
// looks for a slice with that id. Apple's archives carry Apple GPU slices only and Direct's id is
// its own, so nothing matches, the type is not the one Core Image needs, and it logs the line and
// returns nil. Core Image then builds its kernel archive without the file and compiles from
// source, which the Direct compiler serves (cases dm-94 and dm-95). Claiming an Apple slice here
// would hand Apple AIR to the compiler instead.
// This case pins that fallback: the system device loads both archives, Core Image's loader claims
// neither on Direct, and the archive API beneath it fails cleanly on Direct for the same file.

namespace dm102Fixture {

NSArray<NSString*>* archiveNames()
{
    return @[@"ubershader_archive_bin", @"ci_uberwrapper_bin"];
}

NSURL* archiveURL(NSString* name)
{
    return [[NSBundle bundleForClass:CIContext.class] URLForResource:name withExtension:@"metallib"];
}

} // namespace dm102Fixture

static void dm102(id<MTLDevice> device, char**)
{
    id<MTLDevice> system = MTLCreateSystemDefaultDevice();
    require(system != nil && ![NSStringFromClass(object_getClass(system)) containsString:@"NAMDirect"],
            "dm102 needs the real system device as the oracle");
    using namespace dm102Fixture;

    // 1. Core Image's own loader, the one that logs the line.
    Class library = NSClassFromString(@"CIKernelLibrary");
    SEL load = sel_registerName("internalBinaryArchiveWithName:device:");
    require(library != Nil && [library respondsToSelector:load],
            "dm102 +[CIKernelLibrary(Internal) internalBinaryArchiveWithName:device:]");
    for (NSString* name in archiveNames()) {
        id systemArchive = ((id (*)(Class, SEL, id, id))objc_msgSend)(library, load, name, system);
        id directArchive = ((id (*)(Class, SEL, id, id))objc_msgSend)(library, load, name, device);
        printf("dm102 Core Image archive %s: system=%s direct=%s\n", name.UTF8String,
               systemArchive ? class_getName(object_getClass(systemArchive)) : "nil",
               directArchive ? class_getName(object_getClass(directArchive)) : "nil");
        require(systemArchive != nil, "dm102 the system device must load Apple's binary archive");
        require(directArchive == nil, "dm102 Core Image must not claim a slice of Apple's archive for Direct");
    }

    // 2. The API beneath it: the same file loads on the system device and is refused on Direct with
    //    a Metal archive error, not a crash and not an archive.
    for (NSString* name in archiveNames()) {
        NSURL* url = archiveURL(name);
        require(url != nil, "dm102 Apple's binary archive is in the Core Image bundle");
        auto* descriptor = [MTLBinaryArchiveDescriptor new];
        descriptor.url = url;
        NSError* systemError = nil;
        NSError* directError = nil;
        id<MTLBinaryArchive> systemArchive = [system newBinaryArchiveWithDescriptor:descriptor error:&systemError];
        id<MTLBinaryArchive> directArchive = [device newBinaryArchiveWithDescriptor:descriptor error:&directError];
        printf("dm102 newBinaryArchiveWithDescriptor: %s: system=%s direct=%s direct error=%s:%ld\n", name.UTF8String,
               systemArchive ? "loaded" : "nil", directArchive ? "loaded" : "nil",
               directError ? directError.domain.UTF8String : "-", directError ? (long)directError.code : 0L);
        require(systemArchive != nil && !systemError, "dm102 the system device loads Apple's binary archive");
        require(directArchive == nil && directError != nil &&
                    [directError.domain isEqualToString:MTLBinaryArchiveDomain],
                "dm102 Direct must refuse Apple's binary archive with a Metal archive error");
    }
    puts("dm102-archive-fallback: Core Image falls back from Apple's device-slice archives on Direct");
}
