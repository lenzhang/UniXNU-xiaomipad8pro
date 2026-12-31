# piano-ux-goals: everyday speed against fixed targets

One command on the tablet, about 3 minutes, one line per scene: the value, the target, OK, MISS or VOID, and where the time went.
VOID is what was not measured; it is never OK. First runs: tablet 1, 1.3.3-61d8fbed, 2026-12-31, 2 and 11 minutes after a start.

```sh
bash tooling/native/piano-ux-goals/build.sh out/piano-ux-goals      # on the Mac; copy that folder to the tablet, then there as root:
bash piano-ux-goals.sh --trust                                      # everything but unlock
bash piano-ux-goals.sh --trust --only scroll,menus --keep /private/var/tmp/ux-traces
bash piano-ux-goals.sh --trust --against /private/var/tmp/ux-traces # under each scene stands what it was in that run (or print-out)
```

Before it: the panel at 120 Hz, unlocked, nobody touching it, the start storm over (`load` in the first line; Safari's second start took 1.12 s at
a load of 53 and 0.76 s at 1.4). An app of the list that is open is asked to quit and opened again at the end. When one of its windows has
unsaved work, or it does not quit, or this test runs in it, it is left alone and its line is VOID.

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
| `scroll:*` | swipes of 120 events a second with momentum, in a local page (Safari), 600 files as a list (Finder), the list of System Settings, 6000 lines (TextEdit); down to 2.5 points an event; how long the first movement takes to show | whether each picture moved evenly; the trackpad's own part |
| `anim:*` | Mission Control, a window of our own to the Dock and back, full screen and back; from the first picture until the screen stands still | the time from the request to the first picture |
| `app:*` | from the request to the first picture after the first normal window; the second start; its parts; when the main thread answers an Accessibility request again | whether that window is already filled |
| `touch` | from the first moved frame of an injected finger in PianoTouch to the picture after the app took it; needs a PianoTouch from 2026-12-31 on, or `piano-touch-inject=1` before | the interrupt and the read of the glass before that frame. `--finger`: real taps, from the driver's report |
| `menu:*` | from the posted click to the first picture after the menu or panel is on screen. When Piano Monitor's item cannot be clicked, its button's own action opens the panel, and the line says so | the trackpad or touch before the click |
| `wake` | from the power key (`piano-input-sim=1`) or else a declared user activity to the first picture with the backlight lit | without that argument the key itself; the backlight is known only when its driver reports it |
| `unlock` | from the session's "unlocked" to the picture after the lock screen's windows are gone, its fade included; somebody has to unlock | the check of the password, PIN or face |

Posted clicks and swipes pass by our input drivers, and with them the notice that raises the processor's clocks for 200 ms and ends a still
picture's 30 Hz. `uxtrace report` sends that notice (the word `report` to `machdep.piano_touch_inject`) as long as a hand would; with an
older PianoTouch the first lines say that it is missing. The `cpu:*` lines are not graded: the mean clock of both clusters during the
scenes, what they were allowed, and for how long an app start or an input raised them. An app's line has the processor time of the app and of all others until
its window: an app near its whole time is at work itself, much from others is a busy tablet, little of both is waiting.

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
CDHash until the next start, a new window of an app that was opened again, Safari's history entry for the test page, and whatever an app writes by itself when it is started and quit.

Tests: `tests/run-tests.sh` (macOS; recorded traces of W-203, made ones, and the script against stubs).
