# The on-screen keyboard

Without the keyboard cover and without an external keyboard, `PianoTouchKeyboard` serves the desktop, the login window and the lock
screen: on the desktop a finger or the pen in a text field raises it across the bottom of the screen (a mouse click alone does not);
at the login window and on the password lock screen it stands at the top of the screen in a SkyLight space above `loginwindow`'s. The
code is `tooling/native/piano-osk`, taken from the sister tablet port (`NOTICE` there: repository, commits, what was changed).

| Where | Keyboard |
| --- | --- |
| the cover attached, or a USB or Bluetooth keyboard | manual mode (`OSK_MANUAL`): menu bar toggle on the desktop, no automatic keyboard |
| desktop, no physical keyboard | `PianoTouchKeyboard` (`OSK_AUTO`), in `/Library/Input Methods`, raised by a finger or the pen in a text field |
| login window, lit password lock screen | `PianoTouchKeyboard` (`OSK_ALWAYS`), at the top of the screen in a space above `loginwindow` |
| display off, or display-dim grace shield (keybag unlocked) | none: neither keyboard rises behind a dark screen or when no password is asked |
| `PianoTouchKeyboard` does not start or show within 5 s | the system's Accessibility Keyboard, until ours is back |
| Power + Volume Down pressed at login window or lock screen | toggles to the system's Accessibility Keyboard, and back on the next press |
| Switch Control on | left alone: it draws its own |

**`PianoTouchKeyboard.app`** is started by `PianoHelper session` in both `LoginWindow` and `Aqua` sessions (`tasks.h`). On the desktop
it is an input method of the palette kind as well: it works beside the user's own input method (Pinyin composes as with a real
keyboard), and the text system tells it when the focus enters or leaves a text. It types as a HID keyboard made with
`IOHIDUserDevice`, one bit for each key, so several fingers count at once, a held key repeats as the system does it, a tapped
modifier holds for the next key, and a modifier tapped twice sends a release before its second press (so double-Control shortcuts such
as Dictation work). When the text would be under it — and always at the login window and on the lock screen — it stands at the top.
Tapping its hide key at the lower right lowers it; in landscape, **holding** the hide key splits the keyboard at `6|7`, `T|Y`, `G|H`
and `B|N` into two thumb halves at the screen edges with square keys (remembered across sessions), and holding it again joins them;
portrait always shows the whole keyboard. On the desktop, tapping inside an already-focused field (when it moves the caret or taps an
empty field, not when scrolling or selecting text) raises a lowered keyboard again, and the keyboard symbol in the menu bar raises or
lowers it at any time. When unlocked on the desktop, pressing **Power + Volume Down** (`PianoInput`'s `"piano-input-screenshots"`)
types `⇧⌘3` through `PianoTouchKeyboard`'s HID device so the system's screenshot shortcut stays the user's to customize.

**The look** is that of a large iPad's keyboard (`TouchBoard.m`): light or dark with the system, caps over a frosted blurred backdrop,
a sign and its shifted one on the same key. A Mac needs more keys: esc, control, option, command, arrows. There is one command key, on
the left. At 1600 x 1068 points a letter key is 15 x 12.6 mm whole, or 10.2 x 10.2 mm in landscape split mode and portrait.

- A letter held shows its accented forms above it; slide to one and lift. Only forms the current layout can type are there (ABC:
  those of Western Europe; ABC Extended: the rest too), because they go out as its own keystrokes. With an input method such as
  Pinyin a held letter is the input method's.
- Flicking downward on the three letter rows types secondary digits and common symbols in one stroke without switching modes
  (`Q..P` → `1..0`, `A..L` → `@ # $ & * ( ) ' "`, `Z..M` → `% - + = / ; :`, shown as subtle top-corner legends when the active
  layout can type them).
- Two-finger pinch-in on the keyboard shrinks it into a draggable **Floating Mini Keyboard** (~410 pt wide with a bottom grabber bar
  and right-corner expand button, clamped inside `visibleFrame` across rotations); two-finger pinch-out or tapping the expand button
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
  None of it is there at the login window, on a locked screen, during secure input (a password field) or while the glass is a virtual
  trackpad (`machdep.piano_touch_mode` = 1). The touch screen's reports are in the panel's axes, so they are turned by the display's
  rotation before they are compared with windows and text.

Every cap and legend is a picture that is drawn once for a size and an appearance; a key press swaps one. At rest nothing runs. The
window server blurs what is behind the keyboard again when that changes.

**`piano-osk`** decides which mode `PianoTouchKeyboard` runs in (`OSK_MANUAL`, `OSK_AUTO`, `OSK_ALWAYS` via Darwin notification state
`user.uid.<uid>.com.unixnu.piano.osk.mode`) and whether the fallback system Accessibility Keyboard is needed. It is a task of
PianoHelper in the desktop session and at the login window ([startup-jobs.md](startup-jobs.md)); its rules are `OskPolicy.h`. At the
login window and on the lock screen `PianoTouchKeyboard` confirms via `user.uid.<uid>.com.unixnu.piano.osk.seen` once its window stands
in front of `loginwindow`; if its HID device or that confirmation does not arrive within 5 s, `piano-osk` turns on the system's
Accessibility Keyboard (`UAVirtualKeyboardIsEnabled` and `_UniversalAccessAssistiveControlIsRunning`). Pressing **Power + Volume Down**
at the login window or on the lock screen also toggles to the system's Accessibility Keyboard immediately, and back on a second press.

**Settings.** It writes the system keyboard's switch (`com.apple.universalaccess` `virtualKeyboardOnOff`, through Apple's
`UAVirtualKeyboardSetEnabled`), only where the table says that keyboard is needed or was, and its own input source. It
adds none of the system's and removes none: Pinyin is there where the user has added it in System Settings, Keyboard. Apple's call also takes the user's setting for clicking by resting the pointer
(`dwellEnabled`) and gets the value that is there. It never changes that setting. The watcher before this one passed 1 each time and
left no record of whose choice it was: where it is on and nobody wants it, System Settings turns it off (Accessibility, Pointer
Control, Alternate Control Methods). That watcher's marks and settings (`osk...` in `com.unixnu.piano`) are removed at the first
start; its round button and the setup script are gone. To do without the keyboard, switch the task off
([startup-jobs.md](startup-jobs.md), "Switching a task off").

**Sleep.** While the display is off, at the login window, or in the active locked session, `piano-osk` reports local user
activity (a new finger on the native screen, a key press on the magnetic cover or an external keyboard, pointer movement or
clicks, and when dark a power/wake button or kernel user-active request) so `IOMobileFramebuffer` lights the dark panel and
the idle lock screen reveals the password prompt. Keyboard, pointer and button HID devices are opened only while locked, at
the login window or while the display is off, so normal desktop typing and pointer movement have zero overhead. It reports
at most once a second and releases each successful assertion immediately. Holding a finger down does not renew activity.
The keyboard's window stands above the lock screen, so before a
lock, sleep and a change of session it goes at once, without its slide: keys that are down are released and no further touch counts.
After the unlock it is there again where it was.

**Look and test.** `piano-osk --probe` prints what it sees and would do; `PianoTouchKeyboard --layout` prints where the keys of the
running keyboard are; `log show --predicate 'subsystem == "com.unixnu.piano" AND category == "osk"'` has every switch with its cause.
Host tests: `tooling/native/piano-osk/tests/run-osk-host.sh`; with `PICTURES=FOLDER` it leaves pictures of the keyboard there.
