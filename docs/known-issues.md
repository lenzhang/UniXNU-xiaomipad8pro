# Known issues

What you can run into with `v1.3.12`, and what has changed since `v1.3.7`. Checked on 2027-01-03 against the code, our two
tablets and the reports users sent. Older entries are in Git's history. What works: [Support status](STATUS.md).

"Since v1.3.8", and the same for a later version, means: the change is in that version and tested on a computer. It has run on a tablet only where it says "verified".

## Installation

- **Memory that loses writes** (seen on two 24 GB / 1 TB tablets, one of them with replaced chips): `v1.3.7` stops at "assemble system
  files", or its page stays still for good. Since v1.3.8 the installer does only the wrong parts again, slows the memory down, takes no more
  memory for its test than there is, and starts again by itself when it was ended, with a page that says so; not verified on a tablet yet. macOS can still be affected on
  such a tablet: apps that quit, a restart, a damaged file. Keep copies of important files.
- **The installer stops with code 132, 135 or 139**: most likely the memory returned wrong data. Up to v1.3.9 it went on at the same speed of
  the memory and could stop again. Since v1.3.10 the page says so, and the memory runs one step slower after each such stop (`W-605`, GitHub
  #56); not verified on a tablet yet.
- **The online update stops with "Pre-Download Did Not Complete … python3 is not available"** up to v1.3.10, on a tablet without Apple's
  developer tools. Choose "Restart into Wizard Anyway", then "Check for update", join the Wi-Fi and follow the steps. Repaired since v1.3.11,
  which brings its own Python (`W-617`); updating to v1.3.11 can still show the message this once.
- **In the installer, one tap can type several characters** up to v1.3.10. Changed since v1.3.11 (`W-606`, GitHub #55): the new installer starts
  and draws right on tablet 1, with no false touches; typing with a real finger is not verified yet.
- **A tablet with replaced memory crashes about 33 s after the installed system starts** and ends in Fastboot (one 24 GB / 1 TB tablet, GitHub #58),
  up to v1.3.10. Since v1.3.11 the memory's faulty speeds are off before macOS is loaded (`W-613`): verified on tablet 1, which starts
  normally and never used the speed above its limit; whether it ends the restarts has to be seen on that tablet.
- **A Focus Pen Pro gets no power at the side of a tablet with HyperOS 4**, so it cannot be paired (GitHub #57), up to v1.3.10. Since
  v1.3.11 the chip that charges the pen is looked for up to three times, as HyperOS does now (`W-614`); whether that was the cause is open.
- **8 GB / 128 GB tablets**: the storage errors of earlier installers are addressed in `v1.3.7`, but nobody has told us yet that an
  installation on this model succeeded.
- **Touch may not react on the installer's pages.** Choose with the volume keys and hold the power key for 2 seconds; a USB mouse works too.
  Since v1.3.8 touch comes back by itself when its program stops, verified on a tablet (`W-529`).

## Battery, sleep and charging

- **The battery falls by about 2 to 3 % an hour while the tablet sleeps** up to v1.3.7. Since v1.3.8 the chip's main supply is off for
  94.3 % of the time asleep, verified on a tablet in sleeps of 30 to 710 seconds (`W-522`). Since v1.3.12 the tablet wakes less often, and on
  battery a program such as a remote desktop keeps it awake for ten minutes at most (`W-649`); not verified on a tablet yet. A whole night is not
  measured yet.
- **After a sleep, AirDrop, Handoff and Find My may no longer see the tablet, and Bluetooth uses power for nothing**, until you restart,
  up to v1.3.7. Changed since v1.3.8, verified on tablet 2 (`W-534`).
- **After a sleep a Bluetooth mouse or keyboard may not connect again** up to v1.3.11, until you restart. On battery the tablet sleeps soon
  after its display goes off. Changed since v1.3.12: the Bluetooth chip keeps its power, so the connections last (`W-639`, `W-672`). On a
  tablet, headphones stayed connected over a sleep; a keyboard or mouse is not verified yet, and what the chip uses in a night is not measured.
- **A Bluetooth keyboard that keeps changing its address may not connect again by itself** after it slept or was switched off. Few keyboards
  do that. The Bluetooth chip does not get the key it needs to recognise one (`W-672`); not tried with such a keyboard yet.
- **A Bluetooth keyboard or mouse does not wake a sleeping tablet.** Press the power key. The Bluetooth chip would have to go to its light
  sleep by itself, and on our tablet it does not; the cause is being looked for (`W-639`).
- **Connecting USB does not wake a sleeping tablet, and neither does a USB keyboard or mouse.** Press the power key or a key on the keyboard
  cover. With a USB device connected the tablet does not fall asleep by itself, and there its keys and movements light the display; only
  after a sleep you asked for do they do nothing (`W-639`).
- **After a sleep Wi-Fi needs about 4 seconds to connect again** up to v1.3.7. Since v1.3.8 it is 2.26 to 2.43 seconds, verified on a
  tablet with 5 wakes (`W-020`).
- **Near 100 %, or at the 80 % limit, the percentage can fall a little and "charging" can flip** up to v1.3.7. Changed since v1.3.8
  (`W-495`); not verified on a tablet yet.
- **A tablet that is switched off starts macOS when a charger is connected** instead of charging, up to v1.3.7. Changed since v1.3.8
  (`W-516`; it needs a complete HyperOS and one update with the installer); not verified on a tablet yet.
- **Some Xiaomi chargers with a USB-A to C cable charge at only 15 W.** Being worked on.
- **On the official HyperOS 4 the original Xiaomi charger stops at about 21 W** up to v1.3.9: the installer did not recognise the table of keys
  in that HyperOS. Changed since v1.3.10 (`W-525`; it needs one update with the installer); checked with 17 official firmwares, not verified on
  a tablet yet.
- **The original Xiaomi charger may stay at 9 V and about 14 W although it was verified**, up to v1.3.11. Plugging it in again below 90 % charge
  may help. Changed since v1.3.12 (`W-633`, GitHub #40); not verified on a tablet yet.
- **Some PD and PPS chargers charge at 5 V only (about 5 W)** up to v1.3.7, so the battery can fall while the tablet is in use. Most likely these tablets have a newer HyperOS 4 charger firmware (seen in 4.0.6), which numbers part of its values differently; macOS read the wrong ones. Plugging in again does not help. Since v1.3.8 macOS recognizes that firmware; the numbering is verified on both tablets (`W-525`).
- **Some third-party PPS chargers need about 20 s before fast charging begins**, and may fall back to 5 V for some seconds, up to v1.3.7. Since v1.3.8 it should begin after about 5 s (`W-556`); not verified on a tablet yet.
- **The tablet gets warm under long heavy load** (3D, large language models, some animated backgrounds such as Weather). It lowers its
  speed while it is hot and returns to full speed by itself.

## Sound, video and apps

- **Opening Stocks ends the desktop**: the picture freezes and the lock screen comes back, up to v1.3.10. Repaired since v1.3.11 (`W-622`);
  verified on tablet 1.
- **Apple Music and other protected (FairPlay) content does not play.** It needs keys that only Apple's hardware has. Not planned.
- **The speakers are 4.5 dB quieter than in HyperOS** up to v1.3.7. Since v1.3.8 the installer reads this tablet's own speaker values from its
  HyperOS, and the driver plays as loud with speaker protection on ([Audio §12.2](drivers/audio.md)); not verified on a tablet yet.
- **Weather and Photos drop pictures while they scroll, and use much power**: about 65 to 70 pictures a second in Weather on a 90 Hz screen.
  The GPU runs at its top clock and still needs more time than there is: the desktop takes about 9 ms a picture, and Weather's moving
  background 10 ms more, 30 times a second. Choosing 60 Hz should give an even picture and use less power; that is calculated from a user's report,
  not measured. Being worked on (`W-636`, `W-547`).
- **UU Remote can stay at "transferring the picture"** when it connects to another computer: our video decoder driver got no first answer
  from the decoder chip. Why is **not known**. Changed since v1.3.12, not verified on a tablet yet: after an error every frame in flight is
  answered, so an app can start again; the driver goes on feeding while it waits for that answer, without the one-second limit; an H.264 stream
  that does not begin with a key picture is refused at once (`W-641`); and an app gets the hardware encoder in each of the ways it can ask for
  it (`W-651`, GitHub #65). If it still happens, send a problem report right after it.
- **Videos in Safari, on pages with many short videos, sometimes stand still while the sound goes on, or begin again**. Neither Safari nor the
  video decoder reported an error in the one report there is, and the cause is not known (`W-637`). Since v1.3.12 a few stray bytes behind a
  picture no longer end a web video, and reports count refused pictures; whether this was the cause is not proven.
- **The Bilibili client uses much power for a video**: while its home window is open, it redraws at the display's rate all the time. Minimise
  that window and switch the comments off: about 7.5 W became about 5.5 W, measured on tablet 1 (`W-533`).
- **Noise from the speakers in Soda Music** (`W-599`), up to v1.3.11. It did not happen on our tablet. One possible cause is changed since v1.3.12: at
  full volume the peaks of very loud music were cut off; not verified on a tablet yet. If you still hear noise, please send a problem report while the
  music plays: its summary shows the counters of playback.
- **There is no Dolby processing**, so the speakers still sound different from HyperOS.
- **GoodNotes closes when a PDF is opened** up to v1.3.7. Changed since v1.3.8 (`W-531`); not tried with GoodNotes itself yet.
- **The wallpaper cannot be changed or downloaded, and dictation and voices do not download** up to v1.3.7. Changed since v1.3.8,
  verified on a tablet with a 605 MB wallpaper (`W-530`).
- **Large apps such as WPS Office and System Settings take about 1 to 1.7 seconds to open again.**
- **Bluetooth headphones may crackle for a moment while a video plays** (GitHub #64). Open. In the one report we have, the chip gave up a few
  sound packets that it could not get across in time; why is not known yet. Since v1.3.12 a report counts this: right after a crackle, send a
  problem report (`W-638`).
- **A pen's line changes its width more slowly during a call with a Bluetooth headset** (GitHub #60). Open. Strokes still begin and end where the
  pen touches. Connecting the pen anew can help for a while. Why is not known yet; since v1.3.12 a report has the pen's link, so send one while
  it is slow (`W-660`).
- **Microphone during a Bluetooth call, and left and right in Bluetooth headphones**, were wrong in November and were not measured
  again. Tell us what you hear.
- **Wi-Fi without a password, or with a login page, drops about every 11 seconds** up to v1.3.9. Changed since v1.3.10 (`W-603`); not verified
  on a tablet yet.
- **The camera picture goes dark for a moment when a small lamp comes into view** up to v1.3.9. Changed since v1.3.10 (`W-601`); not verified
  on a tablet yet.
- **Photo Booth shows the rear camera mirrored as well.** Apple's Photo Booth flips every camera's picture, and a camera cannot tell it not
  to. For text and for the rear camera use Piano Camera, which does not mirror it. For pictures taken in Photo Booth,
  Edit › Auto Flip New Items turns the saved ones round (`W-634`).
- **A tap does not focus the rear camera in Piano Camera, and in dim light a far subject often stays blurred** up to v1.3.11. Changed
  since v1.3.12 (`W-635`); not verified on a tablet yet. Other apps have no tap to focus: macOS offers none for such a camera.
- **USB sticks are not recognised** up to v1.3.7 when the tablet was started or woken with nothing in its USB-C port: no power reaches the
  stick. Unplugging a computer or charger right before plugging the stick in may help. Changed since v1.3.8 (`W-585`); not
  verified on a tablet yet.
- **USB sticks and disks with exFAT or FAT do not open** ("no mountable file systems") up to v1.3.7: the part of macOS that reads
  these two formats was off in this port. Found with disk images of both formats on tablet 2 (2027-01-01). Changed since
  v1.3.8 (`W-548`), verified on tablet 2 with disk images of both formats.
- **NTFS disks do not open.** macOS 27 itself has no driver for them, on any Mac.
- **A disk that macOS cannot read at all shows no window.** Open Disk Utility to see it or to erase it.
- **Programs that compute with OpenCL fail** up to v1.3.7 (error -11). Changed since v1.3.8, verified on tablet 2 with our check program
  (`W-549`); its speed is not measured.
- **A part of DaVinci Resolve's window, such as the timeline, stays black** up to v1.3.7. Since v1.3.8 the kind of shader
  that failed there works, verified on tablet 1; DaVinci Resolve itself has not been tried (`W-574`). Up to v1.3.11 a second feature it
  draws with is refused; changed since v1.3.12, not verified on a tablet yet (`W-632`).
- **Video that a camera recorded in 4:2:2 (HEVC, 10 bits) has no picture in DaVinci Resolve** up to v1.3.11. Changed since v1.3.12, not
  verified on a tablet yet. **Its playback stuttered for one user**; that cause is open. The tablet's video decoder takes 4:2:0 only, so the processor
  decodes it: a 4K test file took 11 ms a frame on tablet 1, which is fast enough, but it uses more power. If it stutters, record in
  4:2:0, or convert the file to HEVC 4:2:0 with 10 bits first, for example with `ffmpeg -i in.mov -pix_fmt yuv420p10le -c:v libx265 -tag:v hvc1 -c:a copy out.mov`
  (`W-632`).
- **The installer of the Doubao input method vanishes right after it opens** up to v1.3.7. It refuses the folder our graphics driver
  was in. Changed since v1.3.8, verified on tablet 1 (`W-581`).
- **Chess closes right after it starts** up to v1.3.7. Changed since v1.3.8, verified on tablet 2 (`W-550`).
- **Games made with Unreal Engine quit as soon as they open** up to v1.3.11: they did not find the graphics chip. Changed since v1.3.12
  (`W-648`); whether a game can be played has to be tested.
- **`ANECompilerService` keeps a processor core busy for hours** up to v1.3.11. Changed since v1.3.12 (`W-659`, GitHub #70); not verified on a
  tablet yet.
- **Not checked lately**: Blender's 3D view, VLC, Telegram, Zoom, fast zoom in Maps, rain and snow in Weather,
  and VP9 / AV1 video after hours of use. They had faults in December; changes for some of them are in, but nobody has looked again.

## Display, touch and pen

- **Touch does not answer at all, until the screen was off and on again** up to v1.3.11. Changed since v1.3.12 (`W-656`); not verified on
  a tablet yet. Why the look of the glass changes is not known. If it happens, press the power key to turn the screen off, and again to turn it on.
- **Touches land beside the finger for a while, and then all is well again** up to v1.3.11. Two causes are changed since v1.3.12 (`W-646`); not
  verified on a tablet yet. If the whole screen moves only the pointer, it is in trackpad mode: a double tap with four fingers leaves it.
- **In trackpad mode the pointer moves off its place when the finger lifts** up to v1.3.10. Changed since v1.3.11 (`W-615`): verified on
  tablet 1 with a program acting as the lifting finger, not with a real one yet.
- **The screen goes black about 2 seconds after the start and the power key does not light it; only a restart helps** up to v1.3.11, seldom.
  Repaired since v1.3.12 (`W-627`, GitHub #62); verified on tablet 1 with a change made to fail.
- **With two fingers on the keyboard cover's trackpad, a slide sometimes clicks** up to v1.3.11 (`W-618`, GitHub #49). Changed since v1.3.12: the
  pad leaves out one report when the second finger lands, and the driver took that for a tap. Pending user verification.
- **The trackpad of another maker's keyboard may do nothing** (`W-661`, one report). Open; the cause is not known yet. Since v1.3.12 a report says
  what the keyboard itself declares: please send one with it connected.
- **The sound stops for about 1.6 s when a charger is connected** up to v1.3.11; one user then heard distorted sound
  until the speakers had been fully off once (`W-667`, GitHub #72). Since v1.3.12 a charger no longer stops the sound (`W-629`, `W-667`); not
  verified on a tablet yet. Why the sound was distorted is not proven.
- **A second mouse pointer, or patches near the pointer** (some users, `W-597`). Open; the cause is not found yet.
- **Solid patches in the App Store icon, the battery icon and others** up to v1.3.9. Repaired since v1.3.10 (`W-609`); verified on tablet 1.
- **The on-screen keyboard comes up by itself in Maps, Weather and other programs made with UIKit** up to v1.3.9. Changed since v1.3.10
  (`W-607`); not verified on a tablet yet. Up to v1.3.11 a tap on an empty place could raise it too; changed since v1.3.12 (`W-647`), which also
  lets you choose that it comes up only from its icon in the menu bar (`W-657`).
- **The picture trembles while a finger is held still** up to v1.3.9. Smaller since v1.3.10 (`W-598`): with
  a simulated finger on tablet 1 the longest step went from 0.37 to 0.22 mm. Not checked with a real finger yet.
- **An external display stays black while it mirrors** up to v1.3.9. Changed since v1.3.10 (`W-593`, GitHub #45); not verified on a tablet yet.
- **AirPlay mirroring, or a program that adds a virtual display and mirrors the desktop to it, ends the desktop session** up to v1.3.11: the
  login window comes up and unsaved work is lost. Changed since v1.3.12 (`W-663`); not verified on a tablet yet.
- **A monitor on one USB-C cable charges the tablet but stays without a picture** (`W-652`, one report with v1.3.11). Open; the cause is not known
  yet. Since v1.3.12 the tablet no longer sends Xiaomi's charger messages to a monitor, and a problem report says at which step the picture
  stopped. Connect the monitor, wait half a minute, and send a report while it is connected.
- **On a 4K monitor the pointer is visible in the upper left part only, and a monitor may stay black after a failed change of resolution** up to
  v1.3.11. Changed since v1.3.12 (`W-658`); not verified on a tablet yet.
- **With some display sizes ("More Space" and others) moving windows is less smooth** than with the default size. Being worked on.
- **An external display at 60 Hz may show fewer than 60 pictures a second** up to v1.3.7. Changed since v1.3.8 (`W-511`); not verified on
  a tablet yet.
- **On the split on-screen keyboard, letters are lost when one thumb comes down before the other is up** up to v1.3.8. Since v1.3.9
  none is lost, verified on tablet 1 (`W-580`).
- **On the password page the on-screen keyboard covers part of the clock** up to v1.3.7. Changed since v1.3.8 (`W-489`); not verified on a
  tablet yet.
- **Xiaomi Focus Pen**: up to v1.3.10 a stroke could begin late, and go on after the pen was lifted, when Bluetooth was slow. Changed since
  v1.3.11 (`W-619`, GitHub #60). We have no such pen and wait for a user's word.
- **The on-screen keyboard comes up while you write with the pen** up to v1.3.10. Changed since v1.3.11 (`W-620`, GitHub #61); not verified on a
  tablet yet.
- **The menu bar flickers when the picture comes to rest or moves again**, on tablets with the BOE panel (GitHub #63), from v1.3.8 to v1.3.11.
  Changed since v1.3.12 (`W-631`): a still picture is shown at 60 Hz, as HyperOS does, and not at 30; not verified by eye yet. If it still flickers,
  `sudo sysctl machdep.piano_dpu_still=0` stops it until the next start; please tell us.
- **The display may flicker a few times after unlocking** (one user). Record it once with `Report a Problem`; `v1.3.7` keeps what we need.
- **Fingerprint unlock** is new in `v1.3.9`. Adding a finger and unlocking are not verified on a tablet yet.
  One user could not add a finger; the cause is not known yet, and since v1.3.12 a report says how each attempt ended (`W-661`). It needs one
  update with the installer. App Store purchases and
  Apple Pay ask for the password. A photo can fool the face unlock.

## Not available

- **Infrared remote control**: sending is off, because it never worked on a tablet.
- **The NPU for every Core ML model**: Live Text and lifting a subject from its background use it, other models run on the CPU or GPU.

## Not a fault

- **A report lists `softwareupdated`, `iconservicesd` or `AppleIDSettings` with `EXC_GUARD`**: the program wrote a note about itself and
  went on. An ordinary Mac writes the same kind of note. Since v1.3.8 a report no longer lists it as a crash (`W-534`); not verified on a tablet yet.
- **`visualintelligenced` is ended now and then**: macOS ends it at its own memory limit, and starts it again when needed.
- **An app cannot reach other devices at home**: allow it in System Settings → Privacy & Security → Local Network.

## Report a problem

`Piano Monitor → Report a Problem`. When an installation fails, tap "Submit feedback" on the error page.
