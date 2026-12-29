# The on-screen keyboard

Without the keyboard cover and without an external keyboard, a tap into a text field raises a keyboard across the bottom of the
screen; a tap elsewhere, or a keyboard, sends it away. The code is `tooling/native/piano-osk`, taken from the sister tablet port
(`NOTICE` there: repository, commit, what was changed).

| Where | Keyboard |
| --- | --- |
| the cover attached, or a USB or Bluetooth keyboard | menu bar toggle on the desktop, no automatic keyboard |
| desktop | `PianoTouchKeyboard`, in `/Library/Input Methods` |
| login window, lit password lock screen | the system's Accessibility Keyboard: no input method runs there |
| display off, or display-dim grace shield (keybag unlocked) | none: Accessibility Keyboard stays off while dark and when no password is asked |
| desktop, when `PianoTouchKeyboard` does not start or dies | the system's Accessibility Keyboard, until ours is back |
| Switch Control on | left alone: it draws its own |

**`PianoTouchKeyboard.app`** is an input method of the palette kind: it works beside the user's own input method (Pinyin composes as
with a real keyboard), and the text system tells it when the focus enters or leaves a text. It types as a HID keyboard made with
`IOHIDUserDevice`, one bit for each key, so several fingers count at once, a held key repeats as the system does it, and a tapped
shift holds for the next key. When the text would be under it, it stands at the top. Its key at the lower right sends it away until
the focus changes; the keyboard symbol in the menu bar raises it or sends it away. A tap into the field that already has the focus
does not raise it again: the menu bar does.

**The look** is that of a large iPad's keyboard (`TouchBoard.m`): the full width of the screen, light or dark with the system, caps
over one blurred backdrop, a sign and its shifted one on the same key. A Mac needs more keys: esc, control, option, command, arrows.
There is one command key, on the left. At 1600 x 1068 points a letter key is 15 x 12.6 mm, in portrait 10 x 10 mm.

- A letter held shows its accented forms above it; slide to one and lift. Only forms the current layout can type are there (ABC:
  those of Western Europe; ABC Extended: the rest too), because they go out as its own keystrokes. With an input method such as
  Pinyin a held letter is the input method's.
- The space bar held is a trackpad for the text cursor: it sends arrow keys. A space is typed when its finger lifts or the next key
  goes down.
- The Globe key is a Mac's: what it does is the user's choice in System Settings, Keyboard.

Every cap and legend is a picture that is drawn once for a size and an appearance; a key press swaps one. At rest nothing runs. The
window server blurs what is behind the keyboard again when that changes.

**`piano-osk`** decides which keyboard there is. It is a task of PianoHelper in the desktop session and at the login window
([startup-jobs.md](startup-jobs.md)); its rules are `OskPolicy.h`. It waits for events: the cover driver's
`piano-keyboard-attached`, keyboards that come and go, the screen's lock, Universal Access's change notice. A mouse with programmable keys and no lock LED outputs
leaves automatic keyboard display enabled. With a physical keyboard the desktop keeps the menu bar app running and deselects its input source.
At startup the daemon waits for the first cover report before enabling a keyboard automatically. After five seconds without a report
it proceeds as if the cover were absent. At the login window it also looks at the switch every 2 s for the first 30 s, because
`universalaccessd` clears it there about 8 s after the start. After each write of the switch it reads it back from the preferences'
server. One that did not take, or that the server did not confirm, is tried again four times, 2 s apart; after that a keyboard that
should go waits for the next event, and one that is the only way to type is tried every 5 s until it is there. Once it is, no timer
runs. On waking, and when a session gets the screen back from another user's, it looks at the lock, the cover and the keyboards again;
a session behind another one switches nothing.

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
