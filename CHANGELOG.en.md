[简体中文](CHANGELOG.md) | English

# Changelog

Format after [Keep a Changelog](https://keepachangelog.com/en/1.1.0/); versions are `MAJOR.MINOR.PATCH`. Each entry says where it was checked: **verified on the tablet** (unit and date), **host / out-of-process only**, or
**pending tablet verification**. Full notes in `docs/release-notes/`.

## [Unreleased]

## [v1.3.7] — 2027-01-01

Every user should update (see [docs/release-notes/v1.3.7.en.md](docs/release-notes/v1.3.7.en.md)). The GPU driver is now DirectMetal `v1.3.4`.

- **The picture follows the finger sooner at 120 Hz (`W-494`)**: after a touch an app's picture used to miss the nearest refresh by about 2 ms and waited for the next one. The system now starts on it earlier, and the time from touch to picture went from about 20 ms to 15 to 17 ms. Dragging windows and animations are as smooth as before, and the other rates are unchanged. **Verified on a tablet** (tablet 1, 01-01, measured with simulated touches).
- **A system file that goes wrong loses only its wrong parts (`W-514`)**: the largest system file of an installation has 10.5 GB. One wrong place in it used to throw the whole file away: the installation stopped on the error page and a retry began from zero, which happened twice in a row on a 24 GB / 1 TB tablet. The installer now has the checksum of every 32 MiB of that file. Each part is checked before it is written; when the whole file is not right, it is read back from the storage part by part, and only the wrong parts are fetched again, with a line on the page that says so. If it is still wrong after five checks, the error says that the tablet's memory or storage returned wrong data; "Try again" goes on from there and keeps what is downloaded. The log names the wrong part, whether it was wrong on arrival or once stored, and how many bytes differed, never any content. The system images and the system components copied after them are now also read back from the storage and compared; a difference is reported in the same way, and "Try again" writes them again without a new download. This is expected to take half a minute to a minute more on a tablet. Why that tablet's data went wrong is not known yet. **The download part is verified on a tablet** (tablet 1, 01-01, the maintenance system of 1.3.7 and a system file of 2.3 GB): with one byte of an arriving part and one byte of a stored part damaged on purpose, only the damaged part was fetched again each time. The comparison after the system images are written is **host tested only**.
- **Wrong data found while a system file is decrypted is put right, and the installation goes on (`W-523`)**: the 24 GB / 1 TB tablet of the entry above stopped once more: everything was right when the download was checked, and a minute or two later, while it was decrypted, one segment had changed. That segment is now read again from the storage; if it is wrong there too, only the 32 MiB around it are downloaded again, and the decryption goes on without a stop and without a retry. Only when the same place is still wrong the fifth time does the error say that the tablet's memory or storage returned wrong data. The first time an installation finds wrong data it also tests the free memory, about half a minute, with a line on the page that says so. Bad pages are taken out of use until the next restart, and the log gets where they are and how they fail. A tablet whose data is right never runs this test. **Verified on a tablet** (tablet 1, 01-01): a byte damaged after everything had been checked was found while decrypting, only its 32 MiB were fetched again, and the decrypted image was right; the test of 11.9 GB of free memory took 13 s. Taking bad pages out of use is tested on a host and in a virtual machine only.
- **Piano Camera shows its picture and the front / rear switch at once, without a visit to System Settings (`W-515`).** The camera extension was installed and running, but one word in our entry for macOS was wrong, so macOS told Piano Camera that there is no such extension: no picture, no switch, and a request to activate and approve it again. The entry is right now, and the first start after the update repairs existing tablets. **Verified on a tablet** (tablet 1, 01-01): after an update from 1.3.6 the entry was right by itself, Piano Camera opened with the front / rear switch, and the front camera's picture came as soon as access was allowed.
- **Front or Rear in Piano Camera now applies to every app without a camera choice of its own (`W-515`).** The choice could have no effect: by macOS's rules Piano Camera could not ask for the camera, so the camera ran without a picture and without a word, and each start of the app went back to the front. It now asks first, leaves the camera off and says so without permission, opens with the camera that is the default at present, and the choice stays after a restart. A camera chosen in Photo Booth stays: change it there, in the "Camera" menu of the menu bar; a line in Piano Camera's window says so. After the camera extension is switched on in System Settings, the picture and the switch appear when you return to Piano Camera, without opening it again. **Host only, pending tablet verification**.
- **The flashlight button is more exact when there is no light (`W-515`).** If the LED chip is one the driver does not know, or does not belong to macOS, the button says the tablet is not supported yet, instead of "not ready" for ever or the advice to restart. It also says when the light is on but the chip finds no lamp. **Host only, pending tablet verification**.
- **WindowServer no longer reports colour errors over and over (`W-513`)**: during an animation such as unlocking, the system sent colour conversions to the display driver with every picture. The driver does not support them and refused each one; one unlock left about 1,900 error lines in under 2 seconds. The driver now says so at the start, and the system sends none. Colours are the same as before. Night Shift takes another path and is not affected; a gamma curve set by an app still has no effect. External displays are treated the same way. **Verified on a tablet** (tablet 1, 01-01): about 27,000 lines in the hour before the update, none after it; Night Shift and the picture are right. An external display is pending.
- **The Focus Pen can write, and fingers land better near the edges (`W-512`)**: in `v1.3.6` and every earlier release the Focus Pen could be paired but could not write. The touch driver lacked the numbers of the panel: they are in a file of Xiaomi's that may not be in our packages, and nothing read them from the tablet. Fingers used an approximate map, which is further off towards the edges. The installer now reads the numbers from the tablet's own HyperOS at each installation and update, and macOS hands them to the driver at each start. Where they cannot be read everything stays as it was, and the "Stylus" row of Piano Monitor says that they are missing. **Verified on a tablet** (16 GB, 01-01): the update read the numbers, the driver uses them and macOS has opened the pen service; writing (we have no such pen) and the accuracy at the edges are still to be checked.
- **An app's first scroll loses a stop of about 0.1 s, and the app about 180 MB of memory (`W-449`)**: for its first accelerated drawing an app needs a graphics library of the system, 188.6 MB, of which only 2.8 MB are for this GPU. Our Metal driver used to read the whole file into the app's memory and keep it there; that is where TextEdit's first scroll stopped for about 0.1 s. It now reads the needed part only: the first load takes 6 ms instead of 66 ms, and 8 MiB of memory instead of 188 MiB. Needs DirectMetal `v1.3.4`. **Verified on a tablet** (16 GB, 01-01): the longest stop at TextEdit's first scroll went from 106 ms to 17 to 25 ms (three runs).
- **"Record the problem" in a report can now show a flicker (`W-510`)**: a recording held only the counters at its start and end, the display driver remembers just the last 2 seconds, and the system log lost its first seconds, so "it flickers after unlocking" could not be explained. A recording now notes the time and number of every picture given to the panel, and each change of the refresh rate and the backlight. The log is kept whole and has the display drivers' own lines. No picture content is recorded. **Checked on the host only, not yet on a tablet**.
- **Storage errors while installing on 8 GB / 128 GB tablets (`W-503`)**: at least some of this model have UFS 3.1 storage, which takes fewer commands at a time. The installer's kernel sent too many, and the refused ones became read and write errors. The installer now keeps to the number the storage itself gives; nothing changes on UFS 4.x tablets. A processor that is busy for a while no longer restarts the tablet either, and the log names the storage part and its state (no serial number). The limit and the log are **verified on a tablet** (tablet 1, UFS 4.1, 01-01); a UFS 3.1 tablet is still to be checked.
- **A tablet that restarts in the middle of an installation no longer loses the log (`W-503`)**: the log, the running operation and the kernel's last lines are kept on the EFI partition. The next start of the installer says where the last one stopped, and offers to send the report or to continue. The clearing of 40 GiB in one operation is now done 1 GiB at a time, with progress. **Verified on a tablet** (tablet 1, 01-01): the installer was made to crash while it wrote the boot files, the tablet restarted into macOS by itself, and the next start of the installer said where it had stopped; the clearing in a fresh installation is host only. It is not proven yet that the storage errors above are what restarts 8 GB / 128 GB tablets at this point.
- **The installer's screens have their current texts (`W-508`)**: v1.3.1 to v1.3.6 carried an old copy of the interface program. The button on the error page said "Restart to Android to charge" where it should say "Reboot to Android", and the text for a slot A that could not be made active was missing. Every release now compiles it. **Verified on a tablet** (tablet 1, 01-01).
- **With an external display, brightness and sensors keep to the built-in panel (`W-508`)**: the published brightness and sensor drivers were compiled before 12-30 and could take an external display for the built-in one. Every release now checks the sources of every driver and compiles what changed. **Host tested only, not yet verified on a tablet**.
- **The touch controller goes back to its idle state when the finger is gone (`W-490`, #29)**: after one touch it used to report at full rate for good, and the kernel took about 40 % of a core on an idle desktop. It now idles 3 seconds after the last touch: 45 frames a minute instead of 7,200, about 7 % of a core; while touching, a frame costs 0.38 ms of processor time instead of 2.8 ms. **Verified on a tablet** (tablet 1, 01-01).
- **Pictures come at the chosen refresh rate at 60, 90 and 144 Hz (`W-496`)**: whatever the rate, the desktop used to plan its next picture 1/120 s ahead, which gave about 48 pictures a second at 60 Hz and 119 at 144 Hz. The display driver now tells the system the frame interval of the current rate. **Verified on a tablet** (tablet 1, 01-01, a window being dragged): 59 pictures a second at 60 Hz, 89 at 90 Hz, 118 at 120 Hz, 143 at 144 Hz.
- **The Focus Pen writes with 144 Hz chosen too (`W-509`, #37)**: while the panel runs at 144 Hz the touch controller reports no pen data at all. About a second after a connected pen is lifted, the panel now goes to 120 Hz; it is back at 144 Hz when the pen is on its charger or disconnected. The rate you chose is not overwritten, nothing changes at 60, 90 or 120 Hz, and the screen does not switch while the pen lies charging. Piano Monitor's control centre says "120 Hz while the pen is in use". Without a pen, 120 and 144 Hz are unaffected: **verified on a tablet** (16 GB, 01-01). The change when the pen is lifted is **host tested only** (we have no such pen).
- **"More Space" with 144 Hz no longer runs at about 25 pictures a second (`W-518`)**: at the display size 1800×1202 the display chip's clock is too slow to scale such a large picture at 144 Hz, and the processor drew every picture instead. About a second after you choose that size the panel now goes to 120 Hz, the highest rate that runs smoothly there; with another size 144 Hz comes back. The rate you chose is remembered, also across a restart; while the pen is in use it comes back once the pen is put away too. Piano Monitor says "120 Hz at this display size", and System Settings shows 120 Hz. External displays are not affected. The program that looks after the rate used to look only once, at login, because the notices of later changes never reached it; that is fixed too, so a rate picked in System Settings is remembered at once. **Verified on a tablet** (tablet 1, 01-01): with 144 Hz chosen, "More Space" went to 120 Hz within 2 s, and 144 Hz was back about 1 s after the usual size was chosen again.
- **The Windows script no longer takes a Xiaomi Pad 8 Pro for another tablet (`W-505`)**: since `v1.2.0` `install.cmd` read the model with a leading blank and stopped every tablet; nothing was written. The Windows bundle of `v1.3.6` was replaced with the corrected script on 01-01. **Verified on Windows 11** (01-01, with a stand-in for fastboot, no tablet connected).
- **A shorter way when HyperOS is in slot B (`W-502`)**: any official update moves it to slot A; the full package is needed only when no update is offered. The scripts do not switch to slot A while it holds an unfinished update. **Host only, pending tablet verification**.

- **A warm battery or a low charge no longer keeps the flashlight dark (`W-504`).** At 45 °C on the battery, or when the LED module reported a low supply or a current limit, the light was switched off or refused. The stock driver has no such limit, so it is gone. **Host only, pending tablet verification**.

- **The flashlight button says why there is no light (`W-504`).** A press without effect used to say nothing, and without the driver the button could not be pressed. One line under its name now gives the reason, and the feedback bundle holds the flashlight's state. **Host only, pending tablet verification**.

- **Photo Booth and other apps start with the front camera, for existing users too (`W-504`).** An account that had never chosen a camera got the rear one, and kept it after the first use. The first login after the update switches to the front, once. A camera chosen in Photo Booth's menu stays, and so does the one QuickTime remembers. To change it, use the "Camera" menu in the menu bar at the top of the screen. **Verified on a tablet** (tablet 1, 01-01: the default is the front camera after the first login).

## [v1.3.6] — 2027-01-01

Every user should update (see [docs/release-notes/v1.3.6.en.md](docs/release-notes/v1.3.6.en.md)). The GPU driver is still DirectMetal `v1.3.3`.

- **The PIN on the lock page can be typed on a keyboard (`W-486`).** The page only knew fingers. Now the digits work right after a restart, before anything has touched the screen, and the delete key takes one back. There were two causes: the page did nothing with keys, and after a restart the system's own installation process stands in front, so the page never got the keyboard. **Verified on a tablet** (16 GB, 12-31).
- **Apple's old Accessibility Keyboard no longer covers the PIN page (`W-487`).** This project's on-screen keyboard does not use it any more. Where we had switched it on, it is switched off once; after that the system's switch is yours. No on-screen keyboard appears on the PIN and pattern pages; "use the system password" brings this project's own keyboard. **Verified on a tablet** (16 GB, 01-01, keyboard cover taken off).
- **No charging limit stricter than stock (`W-485`).** Fast charging starts at once, without the 15 seconds of waiting; the current goes down when the battery is at 48 °C (before: in steps from 42 °C, and no fast charging from 45 °C); a fast charge that was interrupted starts again by itself, without a replug. The ceilings of current and voltage, no charging at 55 °C and the protection of a hot connector are stock's. A charger with only a fixed 9 V still gives about 14 W, as with stock; one with PPS is faster. **Verified on a tablet** (16 GB, 01-01, Xiaomi charger with its own cable, battery at 81 %): fast charging at once, 28 to 29 W into the battery; after 20 seconds the charger itself went back to 5 V, and fast charging was on again 0.6 seconds later; the battery reached 42 °C at most.
- **The Xiaomi Focus Pen can be paired in Piano Monitor (`W-481`, from public pull request #32, from the community).** Put the pen on the tablet's side, open All Settings → Touch & Keyboard, and choose Pair. **Host only, not checked on the tablet yet** (no such pen here).
- **The touch controller's bus runs at the stock 19.2 MHz (`W-481`, from public pull request #35, from the community).** Reading a frame took 5.0 ms and a pen has one every 4.17 ms, so its data could not be read whole. When the controller does not start at that speed, the driver goes back to 9.6 MHz by itself. **Verified on a tablet** (16 GB, 01-01: a frame takes 2.4 ms; 5 of 64,546 frames failed their checksum and were dropped; not with a pen).
- **Safer external displays (`W-483`).** When the display controller's address cache is not cleared in time, a picture's memory is kept until that is certain. **Host only, not checked on the tablet yet.**
- **The notice of a new version shows what changed (`W-484`).** Piano Monitor's notice and its update page have a button for it. **Verified on a tablet** (16 GB, 12-31).
- **The tablet's installer goes on by itself when the computer has left (`W-488`).** After a complete transfer and one more connection by the computer it stayed on "a computer is working on this tablet". It is now back at the first page about 30 seconds after the computer left. **Verified on a tablet** (16 GB, 12-31).

## [v1.3.5] — 2026-12-31

A repair release; every user should update (see [docs/release-notes/v1.3.5.en.md](docs/release-notes/v1.3.5.en.md)). The GPU driver is still DirectMetal `v1.3.3`.

- **An update by a computer needs no Wi-Fi on the tablet (`W-476`).** Apple's kernel file (about 31 MiB) is fetched by the computer too, from Apple's server, and goes to the tablet over USB with the other files. When it cannot be fetched nothing stops: the tablet downloads it from Apple itself. Windows needs no Python for it. **Verified on a tablet** (16 GB, 12-31).
- **After the computer has sent its files the tablet always goes on (`W-482`).** When the computer connected before the tablet's interface was up, or the transfer stopped in the middle (cable out, window closed), the tablet stayed on "a computer is working on this tablet". It now goes on at the end of the transfer, and in the second case is back at the first page after about 30 seconds with the files it already has. **Host only, not checked on the tablet yet.**
- **System Settings offers larger and smaller desktops again (`W-478`).** 3600×2403, 2800×1869, 2400×1602 and 2000×1335 were missing: their list was installed where the system does not look. **Verified on a tablet** (16 GB, 12-31).
- **A scaled resolution is as smooth as the native one (`W-465`, #29).** With a resolution in System Settings larger or smaller than the panel, the processor drew every whole picture again, pointer included; one user saw 21 pictures a second at rest, for 60 % of a core. The display controller now reads the desktop's own picture and enlarges or shrinks it, and shows the pointer by itself. When one picture cannot be shown that way, only that one takes the old way. An exception: 3600×2403 at 144 Hz is beyond the display controller's clock and stays with the old way. Dragging a window at 2800×1869 and 120 Hz: every picture is shown directly, and the kernel's processor use falls from 180 % to 27 %. **Verified on a tablet** (16 GB, 12-31).
- **One pause less when a window appears (`W-480`, from public pull request #33, from the community).** Each new surface given to the panel had its address cache cleared page by page, about 6,700 times: 71 ms, eight pictures at 120 Hz. It is now cleared once. Work sent to the GPU also no longer waits while the display driver compares memory. **Host only, not checked on the tablet yet.**
- **The CSOT panel has its own command table (`W-479`, public pull request #31, from the community).** When the driver lights the panel up itself it sends the commands of the panel it has; the table equals the stock device tree byte for byte. The normal start and wake send neither table, so nothing changes there. **Host only, not checked on the tablet yet.**

## [v1.3.4] — 2026-12-31

Smoother, and made for fingers; every user should update (see [docs/release-notes/v1.3.4.en.md](docs/release-notes/v1.3.4.en.md)). The GPU driver is still DirectMetal `v1.3.3`.

- **Piano Monitor has a new interface made for fingers (`W-445`)**: the panel keeps six large buttons (trackpad mode, auto-rotate, on-screen keyboard, refresh rate, keep display on, flashlight) and one line on how the tablet is. They answer the touch at once and show the state that was read back; keyboard and refresh rate are chosen from full rows inside the panel, not from a small menu. Everything else is in one window, "All Settings", with eight pages: Touch Lock; Touch & Keyboard; Display & Flashlight; Battery & Speed; Cover & Power Key; Start a System; Updates & Help; Menu Bar. It opens in front of everything, also of System Settings and a full screen app. When the tablet is hot, the panel says in one sentence what it does about it. The old panel, the gear menu and the separate touch lock window are gone. **Verified on the tablet** (12-31).
- **Touch lock settings that explain themselves (`W-445`)**: the top says which ways to unlock are on, with one switch for all of them; "Prefer the macOS lock screen" is now a choice between the tablet lock screen and the macOS lock screen; that automatic login ends is said before anything is set. **Host only, pending tablet verification**.
- **The "Cover & Power Button" page in System Settings is gone (`W-445`)**: it stayed blank when opened a second time, because of how macOS loads settings pages of the old kind. Its choices are now a page of Piano Monitor and keep their values; an update removes the old page. **Verified on the tablet** (12-31).
- **Dragging a window shows a new picture at every refresh (`W-203`, #29).** The driver waited one refresh too many after each picture, so a drag on the 120 Hz panel showed about 60 pictures a second. Now it measures 118 to 119 at 120 Hz, without a pause. **Verified on a tablet** (16 GB, 12-31).
- **The keyboard cover no longer stops typing after some minutes (`W-434`, #28).** The cover asks for an authentication each time it is attached. Only half of it was answered, and some models lock their keys after about 8 minutes. It is now completed with the tablet's own trusted application; the cover is not changed. The authentication is **verified on a tablet**; long typing is pending.
- **Face unlock (`W-441`).** After recording a face in Piano Monitor, a look at the tablet unlocks it; the password, PIN and pattern always work. Everything stays on the tablet. An ordinary front camera has no depth, so a photo can deceive it: it is off by default. **Verified on a tablet** (16 GB, 12-31), more cases pending.
- **Every button of Piano Monitor says what it did (`W-440`).** The touch lock's PIN and pattern can be set there, and a check for updates shows its result.
- **A restart is up to 5 seconds faster.** The maintenance system offers a USB network and a shell on request (`W-438`, **verified on a tablet**). A charger that stayed at 5 V is now also asked for its own list (`W-432`, **pending tablet verification**).
- **One line over the PIN's digits unlocks (`W-447`).** On the number pad of the lock screen and of the Touch Lock window the finger goes down on the first digit and slides over the others in one go (a line lifted too soon is cleared, not sent, and not counted as a wrong PIN); tapping works as before and the PIN stays the same. "Hide trace" hides this line too; its button on the lock screen used to show the current state and was easily pressed the wrong way round, now it says what a tap does, and with the trace hidden the key a line began on no longer stays lit. A 3x3 pattern set beside a PIN is now what the lock screen shows first; it used to show the number pad. **Verified on a tablet** (tablet 1, 12-31), also with a real finger that unlocked with one line.
- **A fresh installation no longer writes 40 GiB of zeros first (`W-442`).** One user's installation stopped there with a write error. The old data is now discarded, the space is read back piece by piece, and zeros are written only where something is left, with the progress shown. A failed installation's log and report carry the kernel's last 60 lines about storage and memory, redacted like the rest before they are sent. **Host-verified only, awaiting a tablet.**
- **An installation gets through when GitHub cannot be reached (`W-469`).** Installing and updating fetch about 175 small files from public repositories. One user's network reset every connection to GitHub and to the three mirrors, and after 17 minutes the installation stopped at "download". Three addresses of jsDelivr are asked too now (only for files pinned to a commit, each still checked by its SHA-256); a file that did not arrive is asked for once more on its own instead of ending everything, and what has arrived stays; a mirror that stops working is replaced by the next one that does. **Checked on a computer over the real network**: with GitHub and the old three mirrors cut off, all 175 files arrived in 34 seconds.
- **An installation no longer waits for GitHub (`W-470`).** The 175 small boot firmware files the package does not contain (7.6 MB) are now fetched by the computer before the tablet starts, in about half a minute, and go to the tablet over USB with the other files. If they cannot be fetched, the script stops and says so while nothing has been written to the tablet yet: turn on a proxy and try again. Windows needs no Python for it. For an update only Apple's own kernel file (about 31 MiB) is then left to be downloaded, from Apple, and the Wi-Fi page names that real size, not always about 170 MiB. The tablet's own update already downloaded everything before its restart. **Checked on the tablet** (tablet 1, 12-31, updated by a computer; fetching was tested on macOS and Windows over the real network).
- **Windows: a folder with brackets in its name works (`W-472`).** Unpacked into a folder such as "UniXNU (1)", the name Windows gives to a second download, `install.cmd` ended while it checked `installer.img`. It goes on now. **Checked on a Windows computer.**
- **A restart in the first minute after a start no longer ends in Fastboot (`W-450`).** The count that catches a tablet failing to start again and again was cleared only when the desktop was there or after 60 seconds, so an ordinary restart before that looked like a failed start. Restart and Shut Down now clear it first. **Verified on a tablet** (16 GB, 12-31).
- **The start shows the project's picture again (`W-446`).** Public versions never carried it and showed an Apple logo. The Xiaomi logo before it is drawn by the tablet's own boot loader and stays. **Verified on a tablet** (16 GB, 12-31).
- **A finger can choose in the start menu (`W-437`).** Under a finger the panel renews its data about every 8 ms, while the menu needs about 40 ms to read it. It used to throw away everything that was renewed halfway, so a tap did nothing; now it uses it. The way of reading is the old one: no serial engine, no DMA, no SMMU. Touch is **verified on a tablet** (tablet 1, 12-31).
- **Taps click in trackpad mode (`W-444`)**: after the four-finger double tap to trackpad mode, a one-finger tap is a click, a two-finger tap a secondary click, and a tap followed at once by a finger that stays down and moves is a drag. "Tap to click" in System Settings need not be on, and the keyboard cover's trackpad keeps your own setting. **Verified on a tablet** (16 GB, 12-31).
- **Trackpads have Apple's acceleration for pointer and scrolling (`W-473`).** The trackpad mode and the keyboard cover's trackpad did not use the four sets of acceleration values Apple gives its own trackpads: a fast swipe moved little and two-finger scrolling had almost no momentum. They now take the values of the built-in trackpad from the macOS on the tablet: the same finger movement scrolls 523 points instead of 245. **Checked on the tablet** (tablet 1, 12-31).
- **A second press turns the flashlight off (`W-471`).** Within a second of switching it on, the panel still believed the lamp was dark and sent "on" again. The driver now tells the panel when the lamp really goes on or off. **Checked on the tablet** (tablet 1, 12-31, ten times in a row).
- **The refresh rate really changes (`W-439`)**: System Settings and Piano Monitor offer 60, 90, 120 and 144 Hz (120 stays the default) and the panel follows at once. A rate the panel does not take leaves the old one, with a message, and no longer restarts the desktop. Piano Monitor lists only the rates the display has and shows the measured one. Changing it is **verified on the tablet** (device two, 12-31).
- **The chosen refresh rate stays after display off and on, a restart and an update (`W-439`)**: the panel came back at 120 Hz while System Settings still said 144 Hz, and the first login after an update set 120 Hz. **Verified on the tablet** (12-31).
- **Turning the display on no longer ends, once in a while, in a black screen that only a restart clears (`W-451`)**: at 144 Hz the wake command fits only into a gap of about 0.18 ms in each frame; the driver waited with the timing of 120 Hz and could miss one gap after the other. It now waits with the timing of the current rate and tries again within the same wake. If the command still does not go out, the display just stays dark, the desktop keeps running, and turning the display off and on tries again. **Verified on the tablet** (12-31).
- **Display off and on again no longer flashes the desktop and then asks for the PIN (`W-459`)**: with "Require password after … minutes" in System Settings, turning the display on within that time should go straight back to the desktop; the touch lock asked for the PIN once more. Locking on purpose still asks at once. **Verified on a tablet** (tablet 1, 12-31).
- **The first line (or digit) on a lock page that has just come up is no longer lost (`W-468`)**: its window often is not the key window yet, and macOS then spent the first touch on making it so instead of handing it to the number pad; drawing a line seemed not to work at all. The number pad, the 3x3 pattern and the face button now take that first touch. **Verified on a tablet** (tablet 1, 12-31): the first line after a restart arrives whole, and one line of a finger unlocks.
- **A system update no longer stands still when Apple's disk service does not answer (`W-467`)**: early in a boot the disk service of macOS can lose a notification; `diskutil` then never returns, and the updater stood still while it looked for the boot partition. It now reads that partition from the kernel's device table and does not use `diskutil` for it. **The lookup is verified on a tablet** (tablet 1, 12-31).
- **A refresh rate that did not change at display on no longer leaves the screen black until a restart (`W-462`, #30)**: the panel runs at 30 Hz while the display is off and goes back to 120 Hz when it comes on. When that step and the way back both failed their check, no picture was shown again until a restart. Now the display stays dark for a moment, the driver writes the rate once more and checks it again, and the picture comes back by itself. If that fails too, the next display off and on tries again. **Verified on a tablet** (tablet 1, 12-31): 20 display off and on cycles at each of 60, 90, 120 and 144 Hz, all 80 good; the repair step after a failure is host-tested only.
- **The flashlight no longer goes out because the processor is warm (`W-453`).** At 85 °C on the processor, which ordinary use reaches, the light was switched off or refused although the LED itself was cool. The LED module's own protection against heat, current, low supply and shorts stays, and so does the battery temperature limit. **Verified on a tablet** (16 GB, 12-31).
- **"Reverse the mouse wheel" and "Reverse trackpad scrolling" show the truth and can be taken back (`W-453`).** Without the Accessibility permission the switch stayed off after a press, and another press only opened System Settings, so the choice could not be undone. The switch now shows what you chose, a line says what is missing with a way to the setting, and a second press takes the choice back. **Verified on a tablet** (16 GB, 12-31).
- **Changing the refresh rate no longer flashes the start picture (`W-452`)**: until now every change showed the Apple logo and its progress bar for a moment. The last picture now stays on the screen until the next one is ready, and once the desktop has appeared the start picture does not come back. **Checked on the tablet** (tablet 1, 12-31, 13 changes on film without a flash).
- **The first start after a new installation no longer stays black for about a minute (`W-464`)**: the installer left out three links of the GPU driver, and a startup task added them later. Until then the window server found no GPU, waited 30 seconds and quit, twice. The installer now puts them in place. Updates are not affected. **Host-tested only, tablet test pending**.
- **The charge pump no longer stops on its own (`W-466`)**: the charge pump (the fast charging path with little heat) ended after some tens of seconds. Both causes were in the driver: a voltage renewal that left right after a round of readings was dropped because those readings were taken for untrustworthy, and after 8 s without one the protocol counted as lost; and a bus read cut off in the middle gives all ones for the rest, which was taken for 32767 °C or a hardware protection. The check now uses the time of sending, and a cut-off block is read once more. A real protection still stops the pump at once, and its registers go to the log. **Cause found on a tablet, fix checked on the host, not yet on a tablet**.
- **A 9 V charger gets to its full speed sooner, and lifting the charge limit no longer sends it back to 5 V (`W-466`).** The driver compared the charger's voltage step only every 5 seconds, so for up to 5 seconds after the change to 9 V it drew very little, and then it waited another 10 seconds at 100 mA. When the charge limit was lifted and charging started again, it also took its own earlier pause for a stop by the charging chip, went back to 5 V and started over. It now checks as soon as the voltage changes and draws 1.6 A at once, and judges only by a state read afterwards. The highest charging power is the same. **Host only, pending tablet verification**.

## [v1.3.3] — 2026-12-31

Fix release, recommended for every user (details: [docs/release-notes/v1.3.3.en.md](docs/release-notes/v1.3.3.en.md)):

- **macOS stays reachable with HyperOS as the default (`W-425`)**: the start menu shows for 3 seconds with HyperOS preselected; the first start after an installation or update is always macOS. **Verified on a tablet** (16 GB, 12-31).
- **HyperOS, Restart and Shut Down in the start menu no longer end in Fastboot (`W-431`)**. **Verified on a tablet** (16 GB, 12-31).
- **The installer no longer stops a healthy tablet (`W-421`)**, and checks the kernel's partitions before it writes. **Host only** (data of 13 official HyperOS versions); the update path is **verified on a tablet** (16 GB, 12-31).
- **Text in WPS Office's web pages (`W-422`)**: whole-number vertex data is converted as the shader declares it. **Verified on a tablet** (16 GB, 12-31).
- **Feedback is collected at background priority and no longer counts its own load (`W-423`)**.
- GPU driver DirectMetal `v1.3.2 → v1.3.3`.

## [v1.3.2] — 2026-12-31

Fix release, recommended for every user (details: [docs/release-notes/v1.3.2.en.md](docs/release-notes/v1.3.2.en.md)):

- **Stock HyperOS 4 tablets can install a dual boot (`W-419`, #26)**: the installer no longer takes a healthy system for an unmerged update. **Host only** (official 4.0.5 and 4.0.6 data).
- **NetEase Cloud Music's icons and windows (`W-408`, #25)**: 8-sample drawing and OpenGL shaders that discard. **Verified on a tablet** (16 GB, 12-30).
- **Photo analysis no longer fails again and again (`W-418`)**: a compute job's data may start at any byte. **Verified on a tablet** (16 GB, 12-30).
- **Stalls after long use (`W-407`, `W-411`, #24)**: a readback no longer holds up other windows; GPU memory and pictures go back after use. **Long use on a tablet still to be verified.**
- **Updates do not download the 175 boot modules again (`W-414`)**, **verified on a tablet**; the USB network reconnects completely after the computer stopped reading (`W-409`), **host only**.
- **Changing only the GPU driver checks first whether the next start accepts it (`W-420`)**, and refuses if not.
- GPU driver DirectMetal `v1.3.0 → v1.3.2`.

## [v1.3.1] — 2026-12-30

Fix release, recommended for every `v1.3.0` user (details: [docs/release-notes/v1.3.1.en.md](docs/release-notes/v1.3.1.en.md)):

- **Very slow after hours of use, no input long after a wake (`W-412`)**: large GPU buffers of the desktop no longer make the kernel scan all memory for `2 MiB` contiguous runs (about 0.24 s each, 5.8 s in one allocation); only small buffers aligned to `64 KiB` take contiguous memory.
- **The still default wallpaper is also the Lock Screen and idle picture (`W-411`)**; a moving wallpaper the user chose stays and always decodes in hardware.
- **Signing in to an Apple Account no longer refuses the Mac's right password (`W-416`)**: the key store driver now answers macOS's password check.
- **Lowest active GPU clock `222 → 342 MHz` (`W-409`, #27)**, idle still `160 MHz`; the USB network link is re-announced when the computer stops reading (mitigation).
- **`piano-sleepd` no longer crashes when the display goes on or off; the installer explains an unmerged HyperOS update correctly (`W-410`, #26).**

## [v1.3.0] — 2026-12-30

Major handheld touch UX, instant wake responsiveness, 120 Hz window transition smoothness, and power efficiency release (details: [docs/release-notes/v1.3.0.en.md](docs/release-notes/v1.3.0.en.md)):

- **Handheld touch UX suite & Liquid Glass Control Center (`W-403` U1–U6)**: Adds opt-in Liquid Glass large-button PIN & 3×3 pattern Lock Screen (`piano-unlock` `AuthorizationPlugin` with single-boot Login Keychain passthrough); pinch-to-float mini keyboard, downward key flicks and quick wake pill in `piano-osk`; rotation-aware teardrop text-selection handles, Liquid Glass `Cut | Copy | Paste | Select All` bar and 3-finger fullscreen pull in `TouchAssist`; 4-finger double-tap full-screen virtual trackpad mode in `PianoTouch` (`machdep.piano_touch_mode`); rotation-aware physical Volume Up/Down remapping (`PianoInput` + `piano-rotated`); and a redesigned Liquid Glass `Piano Monitor` Control Center (`60/120/144 Hz` switcher, one-tap Smoothness First / Reduce Transparency, bootargs version check) with a 6-screen `hello / 你好` first-login gesture guide (verified on the tablet, unit 1, 12-30).
- **Eliminated black-screen wake freeze & 120 Hz window/keyboard transition smoothness (`W-404`, `W-405`)**: Expands `PianoA830` `NativeAdrenoSurfaceFenceTable` to heap-allocated `256×8` with atomic fence publication and pairs `piano-wallpaper-sync` with `machdep.piano_video_aerials` so rogue macOS 27.3 `WallpaperAerialsExtension` (`Golden Gate.mov`) decoding is suppressed while a still wallpaper is chosen (and automatically re-enabled when an Aerial is selected in Settings); raises default lit-screen GPU slumber to `5000 ms` (`100 ms` dark), pre-wakes GPU before HID contact delivery with `64 ms` / `0.3 mm` drag renewal, holds `A830Governor` `700 MHz` resume onset across 8 active windows (`128 ms`), and skips redundant `TouchKeyboard` main-thread `setFrame:` redraws (verified on the tablet, unit 1, 12-30).
- **Zero-polling 15 s auto-sleep, Wi-Fi batching/PS, batched video page mapping & `DirectMetal v1.3.0` (`W-403` P1–P5)**: Adds `piano-sleepd` 15 s screen-off `IOPMSleepSystem` daemon; `PianoWifi` TX/RX batching and associated STA power save; `PianoVideo` contiguous extent batch mapping and burst CPU/DDR floor; and `PianoA830` `gpu-core-count = 6` + per-surface GPU write `IOSurface` seed increment paired with `DirectMetal v1.3.0` for Photos, Preview, Photo Booth, WPS Office, and CapCut (verified on the tablet, unit 1, 12-30).
- **Zero-telemetry one-click sanitized problem feedback & repro recorder (`W-406`)**: Adds explicit diagnostic bundle submission in `Piano Monitor` and on the maintenance installer error screen (uploaded only on user click, zero background telemetry, no tracking code required, direct Mainland China reachability via Cloudflare Pages + D1 inbox), featuring a cross-reboot 10 s flight-recorder ring, optional live repro capture, crash/panic deduplication, pre-submit preview, and 64-vector-verified PII scrubbing with offline Desktop fallback (verified on the tablet, unit 1, 12-30).

## [v1.2.1] — 2026-12-30

Official maintenance release delivering minor-OTA HyperOS firmware compatibility, unprivileged DRAM/LLCC peak bandwidth hold leases for on-device inference, and smoother Mainland China OTA staging (details: [docs/release-notes/v1.2.1.en.md](docs/release-notes/v1.2.1.en.md)):

- **Minor-OTA HyperOS firmware compatibility & interrupted-install Virtual-A/B recovery (`W-401`)**: `stock_firmware.py` and `firmware.py` accept structurally valid stock firmware from read-only Android partitions across minor HyperOS OTAs while `PianoVideo`, `PianoA830` and `PianoAudio` read repinned KC pins via `volatile` loads; `tablet.py` recovers from stale `misc` Virtual-A/B records after an interrupted install erased `userdata` whenever `slots.whole(path, 'a')` confirms slot A in `super` is self-contained (verified in host unit tests and `Sim7` virtual rehearsal, pending tablet verification).
- **Unprivileged DRAM/LLCC peak hold lease & CDSP FastRPC `{SH0, MC0, ACV}` voting (`W-399`)**: `PianoThermal` adds unprivileged `machdep.piano_dram_hold_ms` (`CTLFLAG_ANYBODY`, `0..10000 ms` lease; sleep and thermal ceilings override) so memory-bound inference keeps `SH0`/`MC0` at the `4761 MHz` peak tier during CPU thermal clock throttling; `PianoCdsp` includes `SH0` (`qns_llcc`) alongside `MC0` and `ACV` in ascending VCD order during active FastRPC sessions (verified in host unit tests, pending tablet verification).
- **Sticky GitHub mirror preference, pre-mount `ESP` `fsck_msdos` & `Sim1..Sim7` rehearsal (`W-398`)**: `transfer.py` remembers a working GitHub mirror across subsequent zero-proxy fetches; `stage_system.py` and `piano-update.sh` run `/sbin/fsck_msdos -y` before mounting hidden `ESP` `-o nobrowse`; `pack-host-bundles.py` resolves active packs dynamically from `feeds.toml`, and `rehearse-release.py` verifies `7/7` static gates + `Sim1..Sim7` virtual tablet scenarios with zero proxy gaps (verified on host).
- **Internal UFS disk identity, `DiskArbitration` FSKit policy, 4K-aligned raw-FAT32 `piano-esp-fat` & launchd-safe background apply (`W-402`)**: `NativeUfsEspBlock` and `NativeUfsSharedBlock` publish `PianoDiskIdentity` (`Physical Interconnect Location = Internal`, `Xiaomi UFS 4.0 EFI / Shared Media`) paired with `piano-diskarbitration` (`FSKit` / `DiskArbitration` FeatureFlags + `DADisableUnreadableNotification`), eliminating the `macOS 27.3.1 (26C91)` unreadable-disk alert at login; adds a self-contained 4096-byte-aligned `arm64e` raw-FAT32 tool `piano-esp-fat` wired into `piano-update.sh` and `stage_system.py` so first-boot userland apply and wireless OTA staging work directly on `/dev/rdiskXs1` without `msdosfs.kext` or `/Volumes/Shared` (while guarding unconfigured `/usr/bin/python3` CLT stubs); replaces `/usr/bin/nohup` (`ESRCH` under `26C91` `launchd`) with POSIX `trap '' HUP` in `apply-update.sh` and closes inherited FD `9` (`install.lock`) before spawning background `piano-update housekeeping --delayed` in `tooling/userland/install.sh` (verified on the tablet, unit 1, 12-30).

## [v1.2.0] — 2026-12-30

Official release folding in all `v1.1.0` compatibility fixes plus offline per-OS `.zip` bundles, single-flow hidden-`ESP` OTA, smart `Shared` reclamation, `DirectMetal v1.2.0`, 40 GiB GPU aperture, GPU compute hold, and built-in NPU/FastRPC userland (details: [docs/release-notes/v1.2.0.en.md](docs/release-notes/v1.2.0.en.md)):

- **Per-OS offline `.zip` bundles & single-flow hidden-`ESP` OTA**: Ships `UniXNU-piano-1.2.0-{windows,macos,linux}.zip` containing the OS launcher, `installer.img`, all 4 prebuilt `.tar.zst` archives, pinned UEFI modules and `DirectMetal v1.2.0`, pushed over USB into tablet RAM in seconds with zero GitHub requests or proxy setup; `NativeUfs` exposes the 2 GiB `ESP` inside a virtual `EFI System Partition` GPT wrapper so `piano-update stage-system` and `Piano Monitor` pre-stage packages with `-o nobrowse`, update the resident ESP installer in place, arm a one-shot `auto-update.json` intent, complete the upgrade offline in a single reboot, and delete temporary archives automatically (verified on host and virtual rehearsal sandbox; final tablet pass running).
- **Intent-aware `Shared` reclamation & special-layout preservation**: Fresh installs create no `Shared` partition by default and upgrades never create partitions; during updates, empty `<= 8 GB` `v1.0.0` `Shared` partitions default to non-destructive GPT merge into OS storage with online APFS container growth, while custom `> 8 GB` `Shared` volumes or volumes containing user files default to Kept untouched (verified on host and virtual sandbox).
- **Zero-proxy release discovery & virtual release rehearsal harness**: Domestic mirror tag discovery fallback when `api.github.com` is unreachable, 5 s direct probe before mirror switch, `/etc/piano-installer.json` drift verification in `guard.py`, and 7-gate + 6-scenario virtual rehearsal via `tooling/release/rehearse-release.py` (verified on host).
- **`DirectMetal v1.2.0`, 40 GiB GPU window, compute hold leases & built-in NPU / FastRPC**: `DirectMetal v1.2.0` (`CompactResidentTable` + `EARLY_Z`/LRZ for Weather heavy-cloud, VS/FS 32-bit storage-image atomics for Blender 4.2–5.3, Mesh/Object partial threadgroups & visible function tables); 40 GiB per-connection GPU VA aperture and 19,456 MiB 24 GB budget (verified on unit 2 with full `-ngl 99` Qwen4-35B-A3B offload); per-connection GPU compute hold selector 26 (`W-396`, 94/94 host tests, pending tablet verification); built-in `/usr/local/lib/libcdsprpc.{dylib,so}` and `piano-aned-helper` in base userland (`W-390`).

## [v1.1.0] — 2026-12-30 (withdrawn, folded into v1.2.0)

Retail compatibility, installer resilience, desktop UX, and power efficiency release:

- **Installer & retail device compatibility**: Cross-set runtime firmware extraction and KC `PianoFw1` repinning across HyperOS `os4.0.5` and `os3.0.303` (`PianoVideo/vpu35_4v.mbn`); 64-entry factory GPT support across all retail UFS capacities; Slot-B / minor-OTA firmware resolution and dual-boot slot protection; 5-tier automatic `boot_a` recovery (read-only `boot_b` and Linux archive fallback, rooted `boot_a` re-sealing, and standalone UEFI `boot_a` for non-Android layouts); upfront GitHub + UEFI module prefetching with SHA-256-verified domestic GitHub mirror fallback (both zero-proxy and broken-proxy bypass) and direct Apple domestic CDN preference; live 1-second ETA countdown & stage timer, hardware Volume/Power key + USB mouse navigation, and on-screen `View log` viewer on the error dialog.
- **Touch & multi-display**: Default Y-axis inversion enabled for BOE panels alongside CSOT across the installer, UEFI boot picker, and macOS (`PianoTouch` + stylus); fixed external USB-C DisplayPort extended-desktop touch binding (`copyPanel` skips `piano-dp-physical`) and added automatic touch/pen sleep under a closed magnetic keyboard cover.
- **Desktop UX, Apple-style OSK & camera**: Static Golden Gate wallpaper persisted across sleep, wake, and Lock Screen (`Idle` scope + `StoreIndexMigrationVersion=10`); unified frosted `TouchBoard` across desktop, Lock Screen, and `loginwindow` with landscape split-thumb mode, double-tap modifiers, and legacy `AssistiveControl` retirement; Power + Volume-Down screenshot chord; out-of-the-box `PianoCamera` system extension pre-staging/activation and overhead-lamp front AE/AWB tuning; Cover & Power Button controls integrated into `PianoMonitor.app` with `/Applications` cleanup.
- **Power efficiency, wireless & out-of-the-box Core ML**: Native read-only `ext4` / `EROFS` `dsp_a`/`dsp_b` mounting in `PianoFastrpc` for out-of-the-box Hexagon CDSP Core ML (Live Text, Subject Lift); GPU video low-clock retention and 607 MHz Low Power Mode ceiling; clean 5 V fast-charge teardown before restart/shutdown; Wi-Fi periodic scan suppression while associated and 2.4 GHz AWDL channel separation; Bluetooth UART interrupt sleep while awaiting controller replies.

## [v0.2.0-dp2] — 2026-12-06 (candidate, pre-release, source only)

Reference build `w49-r5u9d` (installed on both units late on 12-06). Details: [docs/release-notes/v0.2.0-dp2.en.md](docs/release-notes/v0.2.0-dp2.en.md).

Everything since the 2026-11-29 public source (the last push to GitHub), grouped by area (about 800 commits).

### Architecture changes

- **GPU work completion now arrives by interrupt.** The driver used to check on the GPU on a timer; now the GPU completion
  interrupt is attached and waits are woken by it, with a 1 ms safety poll kept. On unit 1 (round 5), 79 waits in 10 s ended on
  the interrupt and the rest on the safety poll (verified on the tablet, partly in effect).
- **Storage (UFS) completes by interrupt, hands commands off asynchronously and keeps up to 31 in flight.** Commands no longer
  spin while they wait. Measured on unit 2 with `w49-r5u6` (dskbench, 4 GiB, F_NOCACHE, Data volume, 12-06): sequential read 1 MiB
  QD8 ~4.4 GB/s, 4 MiB QD1 ~2.5-3.4 GB/s; sequential write 1 MiB QD8 ~3.8 GB/s; 4K random read QD32 ~110k IOPS (verified on the
  tablet).
- **The desktop goes straight to the display controller.** Each frame used to be copied by the CPU (~27 ms per frame); flips are
  now zero-copy (0 copies), and the panel paces at 120 or 60 Hz; after a reboot it measured 101.5 Hz with an 8.3 ms median frame
  time (verified on the tablet).
- **Video decodes straight into the app's picture buffer.** 4K video skips the intermediate copy (7068 frames written directly, 0
  copied, in a test), and the decoder's worker is woken by its own interrupt (direct output verified on the tablet; the interrupt
  wake not verified on its own).
- **The Metal driver runs on Vulkan (Turnip), and shaders compile in a separate process.** When one GPU app is killed, the fault
  stays with that app: the desktop does not go down and WindowServer keeps running (verified on the tablet, rounds 4-5, both units).
- **One source tree for both units, per-unit data read at boot.** The Wi-Fi MAC, speaker calibration and Data store location are no
  longer fixed in boot arguments or in the source; they are read from the unit's device tree and partition table at boot, and most
  boot arguments became code defaults (verified on the tablet: both units boot from one source with their own MACs).
- **Thermal protection no longer sticks on one bad sensor.** A failed zone among the eight GPU temperature sensors is dropped; at
  least 4 valid readings are required (clean boots verified on the tablet; a multi-hour soak not verified).
- **Other parts moved to interrupts:** touch, the keyboard cover, Wi-Fi (MSI-X) and temperature thresholds (on by default in the
  code; not verified on their own on the tablet; the temperature-threshold interrupt still falls back to polling when idle).

### GPU, Metal driver and Turnip

- Metal driver NAM `bac0381f`: Electron apps (VS Code, Discord, …) render on the GPU; the GPU process was up in 11 of 12 launches of
  6 apps (verified on the tablet).
- Shader cache kept across launches: VS Code and Chrome compile 0 shaders on the second launch; Edge, Discord and others still
  recompile some (verified on the tablet).
- SuperTuxKart and other Vulkan games keep their 3D objects (verified on the tablet).
- Shaders compile in the system's MTLCompilerService process instead of inside the app (verified on the tablet, 12-02).
- GPU fault containment: one app's page fault or hang affects only that app; a stuck GPU can be power-cycled to recover (the kill
  test verified on the tablet; page-fault recovery not verified on its own).
- Turnip fix for a NotificationCenter crash on a null device (out-of-process verified on the tablet).
- GPU frequency curve aligned with Android, with a 607 MHz floor on external power and in High Power mode (verified on the tablet,
  November).
- A larger GPU memory window (a 10.5 GiB paged window for WindowServer) (not verified on its own).

### Display

- 120/60 Hz dynamic refresh: 120 Hz while the picture changes, 60 Hz when it is still (verified on the tablet). TestUFO in Chrome runs at 120 fps (verified on the tablet, 12-06; Safari caps pages at 60 fps by default).
- Zero-copy flips; the CPU no longer copies the desktop (verified on the tablet).
- Night Shift and ColorSync colour tables (Night Shift verified on the tablet).
- Code for an external display (DisplayPort) next to the built-in 120 Hz panel is in the tree, but external displays are not supported in this release (not verified on the tablet).

### Video

- 4K60 AVC and HEVC Main10 hardware decode at 59.99 fps with 0 late frames (verified on the tablet, unit 2, 12-05).
- A corrupt picture drops one frame instead of ending the session; the lock-screen aerial no longer disables the decoder for the
  whole boot (verified on the tablet).
- The 4K HEVC aerial wallpaper (level 6.1) decodes in hardware (verified on the tablet, round 5).
- Native VP9 and AV1 decode paths on by default (not verified on the tablet; Chrome still decodes them in software).
- Hardware encode (H.264/HEVC, including 10-bit and HDR transfer characteristics) (not verified on the tablet).

### Audio

- Built-in microphone silence fixed (verified on both units, 12-06).
- The lowest volume step goes down to -60 dB (verified on the tablet, 12-01).
- Two-microphone endfire capture and optional hardware noise reduction; apps can choose microphone modes such as Voice Isolation
  (not verified on the tablet).
- Audio threads run at kernel real-time priority to avoid dropouts (not verified on its own).
- Speaker-protection values read from the unit's device tree; unit 2 now carries its own calibration files and its speaker protection is on (verified on the tablet, unit 2 `w49-r5u9b`, 12-06).
- Volume steps work (verified on the tablet, both units, 12-06).

### Wi-Fi

- Each unit uses its own factory MAC and the kernel names `en0`; two tablets can share a network (verified on the tablet).
- Rejoins the remembered network after sleep or a dropped link; rejoined 11.5 s after Wi-Fi off/on (verified on the tablet).
- Link-loss detection waits for AP silence and failed probes (not verified on its own).
- Receive reordering and interrupt tuning (not verified on its own).

### Bluetooth

- SSP pairing; Bluetooth keyboard and mouse work (verified on the tablet, unit 2, 12-06).
- Board NVM fix; LE and classic links are stable (verified on the tablet, 11-29).
- Calls (eSCO/HFP) and an optional wideband mSBC path (not verified on the tablet).
- Bluetooth idles in low power while the display is dark (not verified on its own).

### Power, charging and thermal

- No 80 % hold any more: charges to full; an 80 % limit can be switched on in Piano Monitor (verified on the tablet: charges to full).
- Charging follows the Android sequence: PD 9 V buck charging, AICL, recovery from stale PD state, plug and unplug edges A direct PD
  charger negotiates 9 V (verified on the tablet: unit 2 on an Apple 140 W charger, 9 V with 1.6 A input, 12-06; that run used a
  USB test image whose charging code is the same as this release). Charging stuck at ~0.2 A after the charger renegotiates
  is fixed in this release (host replay; tablet re-check pending).
- The charge pump (fast charging) is not armed by default (its first use needs the owner present).
- A GPU floor on external power and in High Power mode, a ceiling in Low Power mode; hardware limits such as the 45 °C skin limit
  are unchanged (not verified on their own).
- A safe shutdown on critically low battery (not verified on the tablet).
- GPU temperature-sensor fault handling (see above).

### CPU and performance

- User memory placed on 16 KiB boundaries, fixing Chromium/Electron/CEF helper crashes (verified on the tablet, 12-02).
- Memory reclaim and compression tuned for 4 KiB pages the way macOS does it (not verified on its own).
- Stricter timers for UI thread groups to reduce stutter (not verified on the tablet).

### Storage

- UFS completion by interrupt, direct reads, auto-hibernate and 31 command slots; all the 11-29 storage optimisations are on by
  default in this release (verified on the tablet).
- Measured on unit 2 with `w49-r5u6` (dskbench, 4 GiB, F_NOCACHE, Data volume, 59 runs, 0 bad blocks, 12-06): sequential read 1 MiB
  QD8 ~4.4 GB/s, 4 MiB QD1 ~2.5-3.4 GB/s; sequential write 1 MiB QD8 ~3.8 GB/s; 4K random read QD32 ~110-117k IOPS, QD1 ~16.2k IOPS;
  a cold 4 GiB file read with dd ~1.8 GB/s. Single-stream 4 MiB direct writes at QD1 are ~1.1-1.6 GB/s, a deliberate trade-off.
- Root and Data volumes share one file-id space, so apps such as WeChat open directly (verified on the tablet, 11-29).
- Spotlight finds system apps; boot-time scans are bounded (verified on the tablet, 12-05); indexing is on by default (verified on the tablet, unit 2 `w49-r5u9b`, 12-06).
- The Data store location is read from the partition table by name, not from a boot argument (verified on the tablet).

### Input

- On-screen keyboard: appears without a keyboard, minimizes, cannot be closed; hides 0.44 s after a Bluetooth keyboard connects and
  comes back 0.36 s after it disconnects (verified on the tablet, unit 1).
- Native touch and pinch on by default (verified on the tablet, 11-26).
- Dead-touch fix: the fast read pace is kept while the controller is still scanning (verified on the tablet, unit 1, 12-06).
- Typing and the brightness keys on the keyboard cover work (verified on the tablet, unit 1, 12-06).
- Multi-touch gestures on the keyboard cover's trackpad (not verified on the tablet).
- The password can be typed by touch at the login window (verified on the tablet: lock-screen keyboard; the login window after boot, unit 1, 12-06).
- Stylus (Focus Pen) model aligned (the stylus still does not work).

### Camera

- Cameras use the Spectra hardware pixel path, 1080p30 (verified on an older build, 11-29; not re-checked on this release).
- Continuous autofocus on the rear camera, portrait metering on the front (not verified on the tablet).
- A new app takes over a camera that is in use (not verified on its own).

### Sensors, rotation and brightness

- Auto-rotate (verified on the tablet, 11-30).
- Code for raise-to-wake and a high-brightness mode (not enabled / not verified on the tablet).
- An automatic-brightness switch in the settings (automatic brightness itself still does nothing).

### Sleep and wake

- Closing the cover and the power key can each be set to "display off" or "sleep" (Piano Tablet settings) (not verified on the
  tablet).
- Code for a dark-idle power mode, DDR sleep sets and scheduled wakes (not verified on the tablet; `pmset sleepnow` still wakes by
  itself).
- Plugging in power while the display is dark lights it (not verified on the tablet).

### USB and DisplayPort

- USB debug network: each unit has its own serial, MACs and addresses (verified on the tablet).
- USB host mode: the tablet supplies power to the port, but attached devices fail to enumerate, so USB keyboards, mice and hubs do not work yet. A fix is in progress and ships later as a patch (not in this release).
- Code for DisplayPort output (external displays are not supported in this release).

### Boot, installer and recovery

- The boot selector works without the cover; it can show Windows (host tests only).
- Kernel panic information is kept in reserved memory and can be read on the next boot (not verified on its own).
- Reference-unit installer: HID login after boot, wakes a dark panel first, updates the ESP and userland from recorded sets, with
  rollback; the panel check accepts portrait (verified on the tablet: both units were installed with `w49-r5u9b` by it).
- The triple-OS partition install flow of unit 2 (used on unit 2).
- A quieter boot: the fairplayd and mediaanalysisd restart loops are turned off (not verified on its own).

### System apps and compatibility

- Chrome GPU acceleration, WebGL2 47-49 fps, WebGPU ~79 fps; Safari WebGPU ~37 fps (verified on the tablet, unit 2, 12-06).
- The Ghostty terminal works (verified on the tablet).
- A still wallpaper by default: an aerial choice is replaced by a still at an account's first login (verified on the tablet: unit 2's desktop is the still, `w49-r5u9b`, 12-06).
- Stage Manager, Notification Center, Focus and Game Mode services load at boot (verified on the tablet, unit 2 `w49-r5u9b`, 12-06).
- A boot check of the `en0` Wi-Fi network service retypes `en0` as Wi-Fi on a fresh system where it is not (the check ran on unit 2: "already correct"; the repair itself was not triggered on the tablet; `w49-r5u9d` fixes its start when the folder has the wrong owner).
- Piano Monitor in the menu bar: CPU/GPU frequency, temperatures, power, charging (verified on the tablet); signed power for charging vs discharging (installed; the display not checked on its own).
- The Piano Remote IR app (IR transmit still does not work).
- The PianoBoot app and quick-settings tiles on the Android side (not verified on the tablet).
- Firefox still blank, windowed OpenGL still crashes, OpenCL handles simple kernels only (verified on the tablet as not fixed).

### Tooling and build

- An experimental Linux build pipeline (Docker, a Darling link service, an APFS helper VM) (not verified end to end).
- A unit probe that checks a write plan against the unit's real partitions.
- Boot-argument governance: arguments became code defaults, with a checker.
- The maintenance image's mailbox reader is built from source.
- A camera-extension pre-registration kit for freshly packed Data stores (fresh packs only; not verified on the tablet).
- Relicensed to GPL-2.0-or-later, with licence-coverage and privacy checks.

### Docs

- A new install guide (prepare / install / upgrade / recover), a Chinese-first README, release notes, a changelog and issue forms.
- The `~/.config/piano/env` settings file documented.
- The support status table names the build and date of each check, with the 2026-12-06 check table.

### Known issues
- USB host does not work yet: USB keyboards, mice and hubs fail to enumerate (the port is powered; in progress, ships later as a
  patch); a PD pass-through dock offers only 5 V (~2.4 W); external displays are not supported.
- Now and then a boot freezes early and the tablet returns to the fastboot screen by itself; reboot from fastboot (or hold the power button) and it starts normally. On 12-06 it happened 3 times in about 50 boots across both units (2 confirmed early freezes, 1 cause unknown); each next start was fine.
- Firefox's window stays blank; windowed OpenGL apps crash; OpenCL works only in part.
- The first login after boot can drop back to the login window once (log in again); the aerial wallpaper extension sometimes crashes
  and the desktop or lock-screen wallpaper turns grey until you log out or restart (fix in progress); with the cover attached the
  on-screen keyboard sometimes still shows (when unsure we keep it); login-item / background-item notices show once at the
  first login after an install or update.
- After sleep, pairing a new Bluetooth device may need a reboot; `pmset sleepnow` wakes by itself, lid and power-button sleep not verified.
- IR transmit is disabled; automatic brightness does nothing.
- The earlier "volume keys" and "Bluetooth cannot pair" results came from the test setup and are corrected.
- New users: four build inputs are not public yet; disk install on the reference units only; no Linux build host.

## [v0.1.0-dp1] — not published

The first developer preview, prepared 2026-12-01 to 12-05 and never published; its content is part of v0.2.0-dp2's history. See
[docs/release-notes/v0.1.0-dp1.md](docs/release-notes/v0.1.0-dp1.md).

[v0.2.0-dp2]: https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/tag/v0.2.0-dp2
