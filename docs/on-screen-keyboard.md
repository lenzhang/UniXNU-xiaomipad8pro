# The on-screen keyboard

Without the keyboard cover and without an external keyboard, `PianoTouchKeyboard` serves the desktop, the login window and the lock
screen: on the desktop a finger or a tap of the pen in a text field raises it across the bottom of the screen (a mouse click or a stroke of the
pen does not);
at the login window and on the password lock screen it is always there, in a SkyLight space above `loginwindow`'s: at the top of the screen
over Apple's pages, whose field is in the lower half, and at the bottom over our own password page. The code is `tooling/native/piano-osk`, taken from the sister tablet port (`NOTICE` there: repository, commits, what was changed).

| Where | Keyboard |
| --- | --- |
| the cover attached, or a USB or Bluetooth keyboard | by its menu bar icon alone (`OSK_HARDWARE`) |
| a USB or Bluetooth device that describes a keyboard and is a mouse or a trackpad too | as if it were not there, until a letter comes from it: then it is a keyboard, for good ("A mouse that describes a keyboard", below; W-666) |
| locked or at the login window with a USB or Bluetooth keyboard alone | down until a finger touches the screen (`OSK_FINGER`): the keyboard may be in the next room, and there is no menu bar icon (W-654) |
| desktop, no physical keyboard | `PianoTouchKeyboard` (`OSK_AUTO`), in `/Library/Input Methods`, raised by a finger or a tap of the pen in a text field |
| the same, with "only from the keyboard icon in the menu bar" chosen | `PianoTouchKeyboard` by its menu bar icon alone (`OSK_MANUAL`, below) |
| Apple's login window, lit password lock screen | `PianoTouchKeyboard` (`OSK_ALWAYS`), at the top of the screen in a space above `loginwindow` |
| the touch lock's page for the PIN or the pattern | none |
| that page after "使用系统密码" | `PianoTouchKeyboard` (`OSK_ALWAYS`), at the bottom of the screen: the page keeps its clock, the field and the way back to the PIN above it (W-489); while it is not there, the page's own keyboard |
| display off, display-dim grace shield (keybag unlocked), or no word of the cover in the first 5 s | none |
| Switch Control on | none of ours: it draws its own |

The system's Accessibility Keyboard is no part of this. It is the user's, in System Settings and in the accessibility menu of the login
window.

**`PianoTouchKeyboard.app`** is started by `PianoHelper session` in both `LoginWindow` and `Aqua` sessions (`tasks.h`). On the desktop
it is an input method of the palette kind as well: it works beside the user's own input method (Pinyin composes as with a real
keyboard), and the text system tells it when the focus enters or leaves a text. It types as a HID keyboard made with
`IOHIDUserDevice`, one bit for each key, so several fingers count at once, a held key repeats as the system does it, a tapped
modifier holds for the next key, and a modifier tapped twice sends a release before its second press (so double-Control shortcuts such
as Dictation work). When the text would be under it, and always over Apple's login window and lock screen, it stands at the top;
where the text is it asks when the focus comes and again each time it is raised.
Tapping its hide key at the lower right lowers it; in landscape, **holding** the hide key splits the keyboard at `6|7`, `T|Y`, `G|H`
and `B|N` into two thumb halves at the screen edges with square keys (remembered across sessions), and holding it again joins them;
portrait always shows the whole keyboard. Each half is a window and gets its own fingers. From macOS 27 on, AppKit keeps the fingers
that follow from every other view's gesture recognizer while one view's has a finger, in other windows too, so up to v1.3.8 a thumb on
one half made the other half dead; the boards now opt out (`NSView.exclusiveGestureBehavior`, `W-580`). The left half counts the
fingers of both, so a pinch can have one on each. On the desktop, tapping inside an already-focused field (when it moves the caret or
taps an empty field, not when scrolling or selecting text) raises a lowered keyboard again, and the keyboard symbol in the menu bar
raises or lowers it at any time. A program made with UIKit (Maps, Weather) is one text client for its whole window, with a field in the
focus or not. Without one it tells no length, and the system gives an input method 0 for that, the length of an empty field; up to
v1.3.9 the keyboard came up when such a program was opened, and again after every tap in it (`W-607`). Now such a window counts as a text
only with text, a selection or a caret, and a finger in it looks again, as UIKit does not tell when one of its fields gets the focus.

An empty field that already has the focus is told by no caret that moves, so up to v1.3.11 a finger anywhere in the program raised the
keyboard again as long as, say, an empty search field had the focus (`W-647`). On an iPad and on Android only a finger in the field does
(Android: `TextView.onTouchEvent`). Now the program in front is asked, by accessibility, where the element in the focus is, and a finger
more than 8 points beside it raises nothing (Android's touch slop, `View.pointInView`). It is asked only when nothing but the empty field
would raise the keyboard. As before, the keyboard comes when the place is not known: the program does not tell, no finger was reported,
the element is narrower than 24 points (a terminal or an editor made of a web page types into such a one) or on no screen. A field that
*gets* the focus raises the keyboard wherever the finger was, as on an iPad: a button for a new note, a new tab.

**A mouse that describes a keyboard** (`W-666`, upstream's issues 831 and 1364). Mice with programmable buttons, and the 2.4 GHz receivers
of many, describe a whole keyboard, some with its lock lights, and cannot be told from a keyboard by that. So an external keyboard that is
also a mouse or a trackpad, by any of its collections or by another interface with the same vendor, product and transport, counts once it
has typed: a letter went down and up without Control, Alt or Command. Shortcuts and digits do not count, mouse buttons send those.
`piano-osk` listens to the keys of such a device alone, and only until that letter. The user types it with our keyboard still up, which
then goes away as for any keyboard.

- *It is remembered* as `oskTyped VENDOR:PRODUCT TRANSPORT` in the account's `com.unixnu.piano` preferences, without a serial number, an
  address or a name. Each account learns it by itself, and so does the login window. A device without a vendor number is not remembered.
- *A keyboard that does not point* counts at once, as before, whatever mouse is connected beside it.
- *A receiver that had a keyboard once* counts as one from then on, with its mouse alone too: the numbers are the receiver's. Then the menu
  bar icon raises our keyboard, or `defaults delete com.unixnu.piano "oskTyped 046d:c52b USB"` (the numbers from `piano-osk --probe`) and
  connecting it again make it forget.
- *In a password field* macOS lets no other program hear the keys, so there a first letter should not count; the next one elsewhere does
  (inferred, not tried).

**By the icon alone** (`W-657`). Piano Monitor has the choice, on the panel's keyboard page and in the settings under Touch & Keyboard:
the keyboard comes up by itself (the default), or only from its icon in the menu bar. One place keeps it: `byHand` in the user's
`com.unixnu.piano-osk` preferences, written by Piano Monitor, which then posts `com.unixnu.piano-osk.by-hand`; `piano-osk` reads it when
it starts and at that word, so it counts at once and after a restart. The icon raises the keyboard, the icon or the hide key lowers it. No
finger, pen, focus, new program, wake or cover that comes off raises it, and while it is up the focus may go anywhere. It is lowered as
ever when a real keyboard comes or the screen locks. The login window, the lock screen and our password page do not look at the choice:
the keyboard is there, or nobody could type the password. The layout (whole, halves, floating) is another choice and stays.

- *The icon* is there in every desktop session, with the cover on or off. By hand it is 52 points wide with macOS's margin (7.7 mm on this
  screen), else 38 (5.6 mm; both widths measured on macOS 27.2).
- *A crowded menu bar.* macOS puts an item that does not fit behind "«" at the left of the menu bar items. That is a button (its label is
  "Show Hidden Menu Bar Items"): a tap on it shows the icon. A new item goes to the left of those that are there (measured on macOS 27.2),
  so programs started after the keyboard should lose their place first (inferred). Piano Monitor's item gives way by itself beside the Dynamic Island
  ([island.md](island.md)).
- *A full-screen app* hides the menu bar. The small bar that comes with a text field (the quick pill, below) is in full screen too, and
  its last button raises the keyboard. Other ways: a pen button set to "keyboard" ([stylus.md](drivers/stylus.md)), three fingers down
  from the top to leave full screen, or System Settings, Menu Bar, "Automatically hide and show the menu bar": Never.
- After each tap the program in front is still sent the empty event that makes it look for its text, so that the keyboard does not come up over
  a web page's field. Nothing more is asked of it.

**A password dialog on the desktop** (SecurityAgent, "wants to make changes"). `SecurityAgent` runs in the user's own login session
(its launchd agent), the keyboard's windows stand above its dialog, and the keys are a HID keyboard's, which a password field takes as from any
keyboard. So typing works in both choices once the keyboard is up, and the icon raises it (from the code, not seen on a tablet). Whether the
keyboard comes up there by itself is open: a password field allows only input sources for Roman letters, and macOS may not tell an input
method of it.

**Where it still comes up by itself without a field to be seen**, in automatic mode, by the code:

| Case | Programs | Why |
| --- | --- | --- |
| a tap anywhere while an *empty* text has the focus whose place is not known | no answer by accessibility within 0.18 s, a field narrower than 24 points or off the screen: editors and terminals made of web pages (Electron, online documents), remote desktops, games with a hidden text field | `focusedFieldMissed` says false when it knows nothing |
| a tap that moves the caret of such a hidden text | the same | `osk_looked`: a caret that moves is a tap in the text |
| the program puts the focus in a text by itself: it opens, comes to the front, closes a dialog | any with a field it selects at the start | `osk_focused` asks only whether the last press was a finger's, however long ago |
| the cover comes off, the screen is lit or unlocked with the focus in a text | any | `osk_set_mode` |

None of these can be told from a wanted field by what the code knows now, so nothing was changed. A report should say: which program, what was
tapped, whether the keyboard came at the tap or about half a second after it, and whether typed letters appeared anywhere. The log of
`piano-osk` has only the modes, and problem reports leave out everything of the keyboard's processes, so this has to be written down by hand.

**The pen** (`PenPolicy.h`, `W-620`) writes without the keyboard. Up to v1.3.10 each contact of it counted as a finger: the program in
front was asked for its caret up to three times and sent two empty Apple events, and when a stroke on a canvas brought the focus to the
program's text, or its drawing moved the caret, the keyboard came up. Now a contact is a stroke until the pen lifts, and then a tap if the
touch driver did not see it wander 1.27 mm at any time (the end of a press that did has a click count of 0, `PenEvents.h`), if it was no
longer than 0.4 s, and if no stroke ended in the second before it (the dot of an i). A stroke asks nobody and raises nothing; a tap does
what a finger does, and the next contact ends its looks. What a tap compares the caret with is read when the pen comes near, when the focus
comes and after each look. A stroke makes it unknown, as it may move the caret itself: the first tap after writing raises the keyboard if it
goes to another field or an empty one, or if the pen was away from the glass in between. Nothing the pen does lowers the keyboard,
but for a button the user gave that to ([stylus.md](drivers/stylus.md), `W-621`).

When unlocked on the desktop, pressing **Power + Volume Down** (`PianoInput`'s
`"piano-input-screenshots"`) types `⇧⌘3` through `PianoTouchKeyboard`'s HID device so the system's screenshot shortcut stays the user's
to customize.

**The look** is that of a large iPad's keyboard (`TouchBoard.m`): light or dark with the system, caps over a frosted blurred backdrop,
a sign and its shifted one on the same key. A Mac needs more keys: esc, control, option, command, arrows. There is one command key, on
the left. At 1600 x 1068 points a letter key is 15 x 12.6 mm whole, or 10.2 x 10.2 mm in landscape split mode and portrait.

- A letter held shows its accented forms above it; slide to one and lift. Only forms the current layout can type are there (ABC:
  those of Western Europe; ABC Extended: the rest too), because they go out as its own keystrokes. With an input method such as
  Pinyin a held letter is the input method's.
- Flicking downward on the three letter rows types secondary digits and common symbols in one stroke without switching modes
  (`Q..P` → `1..0`, `A..L` → `@ # $ & * ( ) ' "`, `Z..M` → `% - + = / ; :`, shown as subtle top-corner legends when the active
  layout can type them). The finger has to go down by three fifths of a key, 7.6 mm on the whole keyboard in landscape and at least
  30 points on the floating one; back by more than half of that it is the letter again. An iPad asks for 45 points, 8.7 mm, and for
  three fifths of the key for one kind of key (read in UIKitCore 27.2.1). Up to v1.3.7 it was 1.5 to 2.5 mm, which a finger that
  rolls while it lifts reaches, so fast typing gave symbols (`W-580`). With two fingers on one key only the later one's way counts.
- Two-finger pinch-in on the keyboard shrinks it into a draggable **Floating Mini Keyboard** (~410 pt wide with a bottom grabber bar
  and right-corner expand button, clamped inside `visibleFrame` across rotations, and where the user left it after a restart); two-finger pinch-out or tapping the expand button
  restores full-width docked mode. `PianoMonitor` and scripts can also switch modes via distributed or Darwin notification
  `com.piano.osk.setMode` (or `com.unixnu.piano-osk.mode`) accepting string names (`docked`, `split`, `floating`, `collapsed`,
  `toggle`, `restore`, `pill-on`, `pill-off`) and numeric codes (`0` = docked, `1` = split, `2` = floating, `3` = collapsed), and
  every transition keeps `com.piano.osk` preferences (`mode` = `"docked"|"split"|"floating"`, `modeCode`, `floating`, `split`,
  `collapsed`, `quickPill`) synchronized.
- When minimized while focus remains inside an editable text field on the desktop, a draggable **Collapsed Floating Quick Pill**
  (`Undo | Copy | Paste | Show Keyboard`, rendered purely with `CALayer`s) offers one-tap editing actions and instant keyboard restore.
- The space bar held is a trackpad for the text cursor: it sends arrow keys. A space is typed when its finger lifts or the next key
  goes down.
- The Globe key is a Mac's: what it does is the user's choice in System Settings, Keyboard.
- **Desktop touch selection & 3-finger fullscreen pull (`TouchAssist.m`)**: in desktop sessions, selecting text by direct touch on
  `Piano Touch Screen (native)` (inspected via `AXSelectedTextRange` / `AXBoundsForRange` and WebKit `AXSelectedTextMarkerRange`)
  presents draggable start/end **teardrop selection handles** and a Liquid Glass floating **`剪切 | 复制 | 粘贴 | 全选`** action bar
  above the selection, which auto-hides immediately on scrolling, typing, or physical mouse/trackpad takeover. Swiping 3 fingers
  downward from the top quarter of a full-screen window reveals a pull pill that exits full-screen directly on a deep pull (`≥ 82` pt)
  or expands an Exit / Split tiling card (`左半屏 | 右半屏 | 填充 | 退出全屏`) on a short pull (`24..82` pt), without interfering with
  1- or 2-finger scrolling.
- **Two fingers sideways = the trackpad's swipe between pages (`TouchSwipe.h`, W-524)**: AppKit turns no touch into a swipe; its article
  "Adopting gesture recognizers in your app" leaves that to each application. WebKit has done it, for one finger, so Safari goes back
  with one finger as on Apple's touch displays. An application that follows the trackpad's swipe (`trackSwipeEventWithOptions:`) got
  nothing. Two fingers that go sideways now reach the window below them as what a trackpad sends: the scroll with its phases, and beside
  it the gesture stream from which AppKit reads the distance. Without that stream AppKit cancels every such swipe (measured on macOS
  27.2.1, `tests/touch_swipe.m`). Nothing is sent over a web page, over something that scrolls sideways (the touch moves it already), or
  with Touch Display › Swipe between pages off. An application without a trackpad swipe has none with the fingers either.

  None of this is there at the login window, on a locked screen, during secure input (a password field) or while the glass is a virtual
  trackpad (`machdep.piano_touch_mode` = 1). The touch screen's reports are in the panel's axes, so they are turned by the display's
  rotation before they are compared with windows and text.

Every cap and legend is a picture that is drawn once for a size and an appearance; a key press swaps one. At rest nothing runs. The
window server blurs what is behind the keyboard again when that changes.

**`piano-osk`** decides the mode `PianoTouchKeyboard` runs in, and nothing else does: the state of the Darwin notification
`user.uid.<uid>.com.unixnu.piano.osk.mode`, which `PianoTouchKeyboard` also reads when it starts. It is a task of PianoHelper in the
desktop session and at the login window ([startup-jobs.md](startup-jobs.md)); its rules are `OskPolicy.h`. Either program may start
first or start again. When `PianoTouchKeyboard` ends, PianoHelper starts it again: at once, or with 1, 2, 3 ... s between the starts
when it ends within that time.

**The page for the PIN or the pattern** (`tooling/native/piano-unlock`) tells `piano-unlockd` that it stands on the login window and
whether it asks for the system password. `piano-unlockd` holds that as the state of `user.uid.0.com.unixnu.piano.unlock.page`
(`PianoUnlockPage.h`; 0 no page, 1 PIN or pattern, 2 system password), so it does not matter which of the programs comes up first. The
page repeats it every 5 s, beside the password every second; it ends with the page or its process, and 180 s after an accepted secret,
when the login is over. The answer to the page is what `piano-osk` decided and whether `PianoTouchKeyboard` is there: while it is not,
and no physical keyboard is, the page shows its own.

**In a running session** the lock screen is Apple's, with `PianoTouchKeyboard` above it. With the touch lock on, `piano-unlock-ctl
watch-session` goes to the login window as soon as a password is asked for: a new login window session, with its own `piano-osk` and
`PianoTouchKeyboard` and the page.

**From a wake to that page** (W-553). The switch takes 1.6 s and never runs while the display is dark, because it can stop a system sleep.
So `watch-session` puts a cover above Apple's lock screen and above the keyboard (`LockCover.h`, a SkyLight space at level 401) while the
display is dark: a picture of the page, faint where it takes no touch yet, once a password is due; black when the system goes to sleep
before that, since only the wake tells. `NativeGopDisplay`'s power message, sent just before the backlight, takes a black cover away
(inside the password delay, the desktop is next) or starts the switch under the page's picture. The cover never comes up over a lit display.
It goes when the login window is there, at an unlock, and 4 s after the display is lit at the latest: then Apple's lock screen is there. If
the program hangs, it ends itself a second later, and its windows with it. `log show --predicate 'eventMessage CONTAINS
"piano-unlock-session"'` has each step with its time. Tests: `tests/watch_session_host_test.mm`, `tests/lock_cover_host_test.mm`.

**Settings.** `piano-osk` adds none of the system's input sources and removes none: Pinyin is there where the user has added it in
System Settings, Keyboard. Up to v1.3 it turned the system's Accessibility Keyboard on when ours did not show, and could leave it on.
It turns that switch (`com.apple.universalaccess` `virtualKeyboardOnOff`) off once for each account, root's at the login window among
them, notes that as `systemKeyboardTurnedOff` in `com.unixnu.piano`, and never looks at it again. The user's setting for clicking by
resting the pointer (`dwellEnabled`) stays as it is, and with Switch Control on nothing is changed. The marks of the watcher before this
one (`oskSessionProvisioned` and six more in `com.unixnu.piano`) are removed at the first start. To do without the keyboard, switch the task off
([startup-jobs.md](startup-jobs.md), "Switching a task off").

**Sleep.** While the display is off, at the login window, or in the active locked session, `piano-osk` reports local user
activity (a new finger on the native screen, a key press on the magnetic cover or an external keyboard, pointer movement or
clicks, and when dark a power/wake button or kernel user-active request) so `IOMobileFramebuffer` lights the dark panel and
the idle lock screen reveals the password prompt. Keyboard, pointer and button HID devices are opened only while locked, at
the login window or while the display is off, so normal desktop typing and pointer movement have zero overhead (the one exception: the
keys of a mouse that describes a keyboard, until it has typed). It reports
at most once a second and releases each successful assertion immediately. Holding a finger down does not renew activity.
The keyboard's window stands above the lock screen, so before a
lock, sleep and a change of session it goes at once, without its slide: keys that are down are released and no further touch counts.
After the unlock it is there again where it was.

**Look and test.** `piano-osk --probe` prints what it sees and would do; `PianoTouchKeyboard --layout` prints where the keys of the
running keyboard are; `log show --predicate 'subsystem == "com.unixnu.piano" AND category == "osk"'` has every switch with its cause.
Host tests: `tooling/native/piano-osk/tests/run-osk-host.sh`; with `PICTURES=FOLDER` it leaves pictures of the keyboard there.
