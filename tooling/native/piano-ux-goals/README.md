# piano-ux-goals: everyday speed against fixed targets

One command on the tablet, about 3 minutes, one line per scene: the value, the target, OK, MISS or VOID, and where the time went.
**Not run on a tablet yet** (2026-12-31). VOID is what was not measured; it is never OK.

```sh
bash tooling/native/piano-ux-goals/build.sh out/piano-ux-goals      # on the Mac; copy that folder to the tablet, then there as root:
bash piano-ux-goals.sh --trust                                      # everything but unlock
bash piano-ux-goals.sh --trust --only scroll,menus --keep /private/var/tmp/ux-traces
```

Before it: the panel at 120 Hz, unlocked, the listed apps closed, nobody touching it. An app that is open is left alone and its line is VOID.

`uxtrace` (root: the flip trace, the display off and on, injected touches, the grades) needs nothing. `uxact` (the user's session: apps,
windows, events) carries `kTCCServicePostEvent` and `kTCCServiceAccessibility`, so AMFI runs it only with its CDHash in the trust cache.
`--trust` adds it to the run-time one (`machdep.piano_dev_trustcache_add`), where it stays until the tablet starts again. Without it
`uxact-plain` runs, and what needs events is VOID.

## What each scene measures

All times are `mach_absolute_time`. A picture is a present in `machdep.native_gop_flip_trace` with a new swap that the panel latched; the
time the panel then takes to draw its lines (up to 8 ms) is in no value.

| Scene | Measured | Not seen |
| --- | --- | --- |
| `drag` | `piano-window-drag` moves its window at every refresh; the middle 8.3 s | a drag by the pointer |
| `scroll:*` | swipes of 120 events a second with momentum, in a local page (Safari), 600 files as a list (Finder), the list of System Settings, 6000 lines (TextEdit); down to 2.5 points an event | whether each picture moved evenly; the trackpad's own part |
| `anim:*` | Mission Control, a window of our own to the Dock and back, full screen and back; from the first picture until the screen stands still | the time from the request to the first picture |
| `app:*` | from the request to the first picture after the first normal window; the second start; its parts; when the main thread answers an Accessibility request again | whether that window is already filled |
| `touch` | from the first moved frame of an injected finger in PianoTouch to the picture after the app took it; needs `piano-touch-inject=1` | the interrupt and the read of the glass before that frame. `--finger`: real taps, from the driver's report |
| `menu:*` | from the posted click to the first picture after the menu or panel is on screen | the trackpad or touch before the click |
| `wake` | from the power key (`piano-input-sim=1`) or else a declared user activity to the first picture with the backlight lit | without that argument the key itself; the backlight is known only when its driver reports it |
| `unlock` | from the session's "unlocked" to the picture after the lock screen's windows are gone, its fade included; somebody has to unlock | the check of the password, PIN or face |

A capture proves itself: presents missed between two readings, a list that did not scroll, a menu without a window, a screen that moved
before a touch and a display that did not go dark make the line VOID. The cause named behind pictures a second is the rule of W-203: the
share of pictures that followed the completion of the one before within 1.5 ms waited for the display driver.

## The targets

| Target | Against a source |
| --- | --- |
| drag 115/s, scroll 110/s, animations 100/s of 120 | looser than Apple: [under 5 ms of hitches a second is good, 10 and more needs action](https://developer.apple.com/videos/play/wwdc2020/10077/), at 120 Hz about 119 pictures a second. A first step, not the end |
| no gap of 80 ms (drag) or 50 ms | no source; 10 and 6 refreshes. Apple reports [hangs from 250 ms](https://developer.apple.com/videos/play/wwdc2023/10248/) |
| second start 0.6 s, big apps 1.0 s | between Apple's [400 ms to the first frame](https://developer.apple.com/videos/play/wwdc2019/423/) (iOS) and Android's ["excessive" from 2 s warm](https://developer.android.com/google/play/vitals/launch-time) |
| first start after a boot 1.5 s, 3 s | Android: excessive from 5 s cold |
| touch 40 ms, 95 % within 60 ms | people notice about [11 ms while dragging, 69 ms at a tap](https://www.academia.edu/71207892/How_Much_Faster_is_Fast_Enough) (CHI 2015, which is quoted with under 40 ms as the aim; read in excerpts only) |
| menus 100 ms | [Apple](https://developer.apple.com/videos/play/wwdc2023/10248/) and [RAIL](https://web.dev/articles/rail): a click feels instant below about 100 ms |
| wake and unlock 0.5 s | no published number found |

## What it leaves behind

It closes its windows, quits the apps it started, puts the pointer back and removes its folder, also when it is stopped. What stays: the
CDHash until the next start, Safari's history entry for the test page, and whatever an app writes by itself when it is started and quit.

Tests: `tests/run-tests.sh` (macOS; recorded traces of W-203, made ones, and the script against stubs).
