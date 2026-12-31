// SPDX-License-Identifier: BSD-2-Clause-Patent
// Controls.m's two scroll switches with and without the Accessibility permission. macOS is not asked and no event tap is made: the
// three calls that would are replaced here, and the choices stay in memory.
#import <AppKit/AppKit.h>
#include <ApplicationServices/ApplicationServices.h>

static BOOL allowed;
static unsigned asked;
static Boolean trusted(void) { return allowed; }
static Boolean ask(CFDictionaryRef options) { (void)options; ++asked; return allowed; }
static CFMachPortRef tap(CGEventTapLocation where, CGEventTapPlacement place, CGEventTapOptions options, CGEventMask events, CGEventTapCallBack call, void *info) {
    (void)where; (void)place; (void)options; (void)events; (void)call; (void)info;
    return allowed ? CFMachPortCreate(NULL, NULL, NULL, NULL) : NULL;
}
#define AXIsProcessTrusted trusted
#define AXIsProcessTrustedWithOptions ask
#define CGEventTapCreate tap
#define CGEventTapEnable(port, on) ((void)(port))
#include "../Controls.m"
#undef NDEBUG
#include <assert.h>

@implementation ErhaiPrefStore {
    ErhaiPrefs _prefs;
}
- (instancetype)initWithProfileDefaults:(NSDictionary<NSString *, id> *)profileDefaults { (void)profileDefaults; return [super init]; }
- (ErhaiPrefs)prefs { return _prefs; }
- (void)save:(ErhaiPrefs)prefs { _prefs = prefs; }
- (BOOL)controlInBar:(NSString *)identifier { (void)identifier; return NO; }
- (void)setControl:(NSString *)identifier inBar:(BOOL)shown { (void)identifier; (void)shown; }
- (void)reset {}
@end

int main(void) {
    @autoreleasepool {
        ErhaiPrefStore *store = [[ErhaiPrefStore alloc] initWithProfileDefaults:@{}];
        NSArray<ErhaiControl *> *controls = ErhaiMakeControls([ErhaiProfile new], store);
        ErhaiControl *mouse = controls[controls.count - 2], *trackpad = controls.lastObject;
        for (ErhaiControl *c in controls) [c refresh];
        assert(mouse.state == ErhaiControlOff && trackpad.state == ErhaiControlOff && !asked);
        [mouse toggle];     // chosen: shown as chosen, macOS is asked
        assert(mouse.state == ErhaiControlNeedsAuthorization && trackpad.state == ErhaiControlOff && store.prefs.flags[ErhaiFlagReverseMouse] && asked == 1);
        [mouse toggle];     // taken back, without another question
        assert(mouse.state == ErhaiControlOff && !store.prefs.flags[ErhaiFlagReverseMouse] && asked == 1 && !gReverse);
        [mouse toggle];
        allowed = YES;      // allowed in System Settings
        [mouse refresh];
        assert(mouse.state == ErhaiControlOn && gTap && gReverse == kReverseMouse);
        [mouse toggle];
        assert(mouse.state == ErhaiControlOff && !gTap && !gReverse);
        ErhaiStopControls(controls);
        puts("PASS scroll switches: chosen without the permission, taken back, allowed later, off");
    }
}
