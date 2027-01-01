# Known issues

What you can run into with `v1.3.7`, and what is already changed for the next version. Checked on 2027-01-01 against the code, our two
tablets and the reports users sent. Older entries are in Git's history. What works: [Support status](STATUS.md).

"Next version" means: the change is written and tested on a computer, and has not yet run on a tablet unless it says so.

## Installation

- **The installation can stop at "assemble system files"** because a file that was written reads back differently. It happened on one
  24 GB / 1 TB tablet; worn or faulty memory is the likely cause. Choose "Try again"; if it stops again, please send the report from the error page.
- **8 GB / 128 GB tablets**: the storage errors of earlier installers are addressed in `v1.3.7`, but nobody has told us yet that an
  installation on this model succeeded.
- **Touch may not react on the installer's pages.** Choose with the volume keys and hold the power key for 2 seconds; a USB mouse works too.

## Battery, sleep and charging

- **The battery falls by about 2 to 3 % an hour while the tablet sleeps.** The processors stop, but the chip does not reach its deepest
  sleep yet. Being worked on.
- **After a sleep, AirDrop, Handoff and Find My may no longer see the tablet, and Bluetooth uses power for nothing**, until you restart.
  Next version.
- **Connecting USB does not wake a sleeping tablet.** Press the power key or a key on the keyboard.
- **After a sleep Wi-Fi needs about 7 seconds to connect again.**
- **Near 100 %, or at the 80 % limit, the percentage can fall a little and "charging" can flip.** Next version.
- **A tablet that is switched off starts macOS when a charger is connected** instead of charging. Next version.
- **Some Xiaomi chargers with a USB-A to C cable charge at only 15 W.** Being worked on.
- **The tablet gets warm under long heavy load** (3D, large language models, some animated backgrounds such as Weather). It lowers its
  speed while it is hot and returns to full speed by itself.

## Sound, video and apps

- **Apple Music and other protected (FairPlay) content does not play.** It needs keys that only Apple's hardware has. Not planned.
- **The speakers are quieter than in HyperOS**, without its Dolby processing: they need values that differ from tablet to tablet, which
  the installer does not read from HyperOS yet.
- **GoodNotes closes when a PDF is opened.** Being worked on.
- **The wallpaper cannot be changed or downloaded, and dictation and voices do not download.** Next version.
- **Large apps such as WPS Office and System Settings take about 1 to 1.7 seconds to open again.**
- **Microphone during a Bluetooth call, and left and right in Bluetooth headphones**, were wrong in November and were not measured
  again. Tell us what you hear.

- **Not checked lately**: USB sticks with exFAT or FAT, Blender's 3D view, VLC, Telegram, Zoom, fast zoom in Maps, rain and snow in Weather,
  and VP9 / AV1 video after hours of use. They had faults in December; changes for some of them are in, but nobody has looked again.

## Display, touch and pen

- **With some display sizes ("More Space" and others) moving windows is less smooth** than with the default size. Being worked on.
- **An external display at 60 Hz may show fewer than 60 pictures a second.** Being worked on.
- **On the password page the on-screen keyboard covers part of the clock.** Being worked on.
- **Xiaomi Focus Pen**: since `v1.3.7` it should write. We have no such pen and wait for a user's word.
- **The display may flicker a few times after unlocking** (one user). Record it once with `Report a Problem`; `v1.3.7` keeps what we need.

## Not available

- **Fingerprint unlock** (being worked on; PIN, pattern and face unlock work, and a photo can fool the face unlock).
- **Infrared remote control**: sending is off, because it never worked on a tablet.
- **Apple's background malware scans (XProtect)**: they need a system component this port does not have.
- **The NPU for every Core ML model**: Live Text and lifting a subject from its background use it, other models run on the CPU or GPU.

## Not a fault

- **A report lists `softwareupdated`, `iconservicesd` or `AppleIDSettings` with `EXC_GUARD`**: the program wrote a note about itself and
  went on. An ordinary Mac writes the same kind of note. The next version no longer lists it as a crash.
- **`visualintelligenced` is ended now and then**: macOS ends it at its own memory limit, and starts it again when needed.
- **An app cannot reach other devices at home**: allow it in System Settings → Privacy & Security → Local Network.

## Report a problem

`Piano Monitor → All Settings → Updates & Help → Report a Problem`. When an installation fails, tap "Submit feedback" on the error page.
