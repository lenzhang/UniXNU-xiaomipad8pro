// SPDX-License-Identifier: BSD-2-Clause-Patent
// Retina offscreen CGImage renderer for the ErhaiStatus menu bar item.
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import "Prefs.h"
#import "SystemMetrics.h"

NS_ASSUME_NONNULL_BEGIN

// The first to go when the menu bar is short of room, then the next.
enum { kPianoBarGivesWayCount = 7 };
extern const ErhaiFlag PianoBarGivesWay[kPianoBarGivesWayCount];

@interface ErhaiMenuBarRenderer : NSObject
@property (nonatomic, copy) NSString *pianoText;
@property (nonatomic, copy) NSString *pianoWidthSample;

// Computes a deduplication key for the current bar state; if unchanged from
// lastSignature (along with appearance and backing scale), callers can skip
// regenerating the menu bar image.
- (NSString *)signatureForPrefs:(ErhaiPrefs)prefs
                            cpu:(ErhaiCpuSample)cpu
                         memory:(ErhaiMemSample)mem
                        network:(ErhaiNetSample)net
                          power:(ErhaiPowerSample)power;

// PREFS without the readings that do not fit into ROOM points. They go one after the other in the order of PianoBarGivesWay; the
// cover's warning (⌨⚠) and the item itself stay, at the least as the gauge. PIANO_WIDTHS: the widest clocks and temperature for some
// preferences. Decided from the widths the readings reserve, not from their digits, so that no reading comes and goes.
- (ErhaiPrefs)fitPrefs:(ErhaiPrefs)prefs
                 power:(ErhaiPowerSample)power
                  room:(CGFloat)room
           pianoWidths:(NSString * (^)(ErhaiPrefs prefs))pianoWidths;
// The width of the item for these preferences, as reserved.
- (CGFloat)reservedWidthForPrefs:(ErhaiPrefs)prefs power:(ErhaiPowerSample)power pianoWidths:(NSString *)pianoWidths;

// Rasterizes the menu bar content directly to a Retina CGImageRef for the given
// NSAppearance and backing scale factor, returning the logical width in points.
- (nullable CGImageRef)createBarCGImageForPrefs:(ErhaiPrefs)prefs
                                            cpu:(ErhaiCpuSample)cpu
                                         memory:(ErhaiMemSample)mem
                                        network:(ErhaiNetSample)net
                                          power:(ErhaiPowerSample)power
                                     appearance:(nullable NSAppearance *)appearance
                                          scale:(CGFloat)scale
                                       outWidth:(CGFloat *)outWidth CF_RETURNS_RETAINED;

@end

NS_ASSUME_NONNULL_END
