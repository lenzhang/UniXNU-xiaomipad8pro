/* SPDX-License-Identifier: MIT */
// DYLD_INSERT_LIBRARIES redirect for one ad-hoc-signed probe process. IOGPU
// 27.3 imports +[NSBundle bundleWithPath:] and principalClass for Metal plugins.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

static id (*pianoOriginalBundleWithPath)(id, SEL, NSString*);

static id pianoRedirectBundleWithPath(id self, SEL selector, NSString* path)
{
    const char* replacement = getenv("PIANO_NAM_REDIRECT_BUNDLE");
    if (replacement && *replacement) {
        NSString* redirected = @(replacement);
        if ([path.lastPathComponent isEqual:redirected.lastPathComponent] && ![path isEqual:redirected]) {
            fprintf(stderr, "piano-nam-redirect: %s -> %s\n", path.fileSystemRepresentation, replacement);
            return pianoOriginalBundleWithPath(self, selector, redirected);
        }
    }
    return pianoOriginalBundleWithPath(self, selector, path);
}

__attribute__((constructor)) static void pianoInstallNAMBundleRedirect(void)
{
    if (!getenv("PIANO_NAM_REDIRECT_BUNDLE"))
        return;
    Class meta = object_getClass(NSBundle.class);
    Method method = class_getClassMethod(NSBundle.class, @selector(bundleWithPath:));
    if (!meta || !method) {
        fprintf(stderr, "piano-nam-redirect: +[NSBundle bundleWithPath:] is unavailable\n");
        return;
    }
    pianoOriginalBundleWithPath = (id (*)(id, SEL, NSString*))method_getImplementation(method);
    class_replaceMethod(meta, @selector(bundleWithPath:), (IMP)pianoRedirectBundleWithPath,
                        method_getTypeEncoding(method));
}
