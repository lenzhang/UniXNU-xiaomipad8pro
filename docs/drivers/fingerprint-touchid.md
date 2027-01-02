# Fingerprint sensor and Touch ID

`PianoFingerprint` (kernel), `piano-biometrickitd` (service), `piano-touchid` (boot task). Contributed by Bi8boo in
[#50](https://github.com/lenzhang/UniXNU-xiaomipad8pro/pull/50), changed in W-448.

**State.** The contributor enrolled fingers in System Settings, unlocked the lock screen (about 0.1 to 0.2 s) and used `sudo` on their
own tablet with macOS 27.3.1. This repository's changed version passed host tests only; the rows in section 7 are open.

## 1. Who uses what

The sensor is a Goodix GF3656 in the power key. Only Qualcomm's secure world reaches its SPI bus: macOS never sees an image or a
template. The application there, `gfpia`, enrols, keeps the templates (encrypted for this tablet, in files macOS stores for it) and says
which finger matched.

| macOS side | |
| --- | --- |
| power | rail L9B (3.3 V) |
| reset, interrupt | TLMM GPIO 73, GPIO 85 |
| never touched | the secure world's GPIOs 36 to 39, 48 to 51 and 74 |

Needed from the tablet's own HyperOS, never in a release: `gfpia.elf` (modem partition) and two model tables (out of `libgf_hal.so`, odm
partition). The installer reads them at each installation and update and puts them, with `SHA256SUMS`, in
`EFI/UniXNU/firmware/PianoFingerprint` on the ESP; `piano-touchid boot` copies them to
`/Library/Application Support/PianoFingerprint/firmware`.

## 2. When it is on

`piano-touchid boot` runs once per start and puts our service in the place of Apple's `com.apple.biometrickitd` when all of this holds:

1. nobody switched it off (`sudo /usr/local/libexec/piano-touchid off`; `on` takes that back);
2. the driver is there;
3. the sensor's files are there and have their digests;
4. `piano-biometrickitd --check` finds every method it replaces in this macOS, in the form it knows.

Otherwise Apple's service stays, or comes back: there is no Touch ID, and nothing else differs. Nothing is disabled for good, so the next
start is a fresh one. When the service cannot start, or starts for the fourth time within a minute, it hands the place back itself.

Cost: without an enrolled finger there is no process of its own (macOS starts the service when it asks something, as it did Apple's), no
memory, no rail, no interrupt. With one, the driver holds 15 MiB ready, because `gfpia` needs them in one piece. The sensor has power only
while macOS waits for a finger, and it is off before the tablet sleeps.

Memory shared with the secure world goes back only when QTEE has released every reference on it and, where bridges are on, its bridge.
After a call without a certain end nothing goes back and nothing more is asked until the next start; then there is no Touch ID. One use
of the sensor shares at most 1170 pages (18.3 MiB, copies included). The driver never holds more than 63 such buffers: a QTEE that
released none would end Touch ID after about ten uses and cost about 11,800 pages (184 MiB) until the next start.

## 3. Who can say "matched"

Only `gfpia`:

- The driver sees every call to QTEE. It notes which object `gfpia` is and reads `gfpia`'s own answer from memory no program can write
  (`FingerEvidence.h`). Programs see a copy.
- One match gives one credential, for one account, in the process that ran the sensor, within ten seconds. Without it the driver refuses
  the request, also root's.
- The credential goes to the request macOS named, and to no other.
- A template that is not in the service's list of fingers opens nothing.

## 4. What a finger opens

- **After a start the password (or PIN, pattern or face, which use it) comes first.** A finger opens an account only after its password
  did since the start, as on a Mac.
- **Any lock ends what a match allowed**: of the screen, at once or after a delay, and of the account's keys. The next unlock needs a new
  touch.
- **Five wrong fingers in a row** and the password is needed. Losing the sensor or a retry counts as no try.
- Password, PIN, pattern, face unlock and the keyboard cover do not go through any of this.
- `sudo`: macOS's own way, `auth sufficient pam_tid.so` in `/etc/pam.d/sudo_local`. Nothing here changes that file.

Limits:

- App Store purchases and Apple Pay ask for the password. They need a key Apple puts into a Secure Enclave.
- This is not a Secure Enclave. A program that runs as root in macOS can read what is unlocked anyway, and can enrol a finger of its own.
- System Settings asks for the password before it enrols; the service relies on that.

## 5. RPMB: read, never written

RPMB is a small protected area of the storage chip. HyperOS keeps the record of its screen lock there. The pull request let Android's
Gatekeeper in the secure world write it, for a credential used only to enrol. Those frames are not the sensor's application's, their
content cannot be seen here, and the record is the one HyperOS uses. So:

- the driver has no write path, answers such a request with a refusal and counts it;
- enrolment goes without a Gatekeeper credential. `gfpia` takes command 1007 with a token that has no HMAC as long as Keymaster has not
  given it a key in this session. On a tablet this enrolled all 29 pieces of a finger with no RPMB access. Saving that template with the
  identifier `gfpia` reports, and matching it later, is open (section 7);
- a verification does get the key from Keymaster, which may read RPMB.

Fingers enrolled in HyperOS are not used, and those enrolled here are not seen there.

## 6. Logs and files

`/private/var/db/piano-goodix` (root only): `gfpia`'s encrypted files, the list of fingers (name, date, UUID), the mark `enrolled`.
`log show --predicate 'subsystem == "com.unixnu.piano-touchid"'` has what went wrong, without accounts, names, UUIDs, handles or tokens.
The boot task writes as `piano-touchid`. Every enrolment ends with one line, also a cancelled one:
`enrolment ended: result 0, 29 touches, 29 pieces taken, 0 unusable`.

A problem report from Piano Monitor has these service lines of its time (the last five minutes, or the recording), and `touchid.txt`, which is
`/usr/local/libexec/piano-touchid state` (no root, changes nothing):

    switched_off=0 driver=1 files=ok service=ours memory-held=No sensor-powered=No rpmb-reads=0

| | Means |
| --- | --- |
| `files=none` | the installer found no usable files in this tablet's HyperOS, or the tablet was not installed or updated by v1.3.9 or later |
| `files=ok service=apple` | `--check` refused this macOS or driver (the boot task's line), or the service handed back (its own line) |
| `service=ours` and a line with `0 touches` | the sensor never felt the finger |
| `service=ours`, touches, `0 pieces` | felt, but no usable picture |

The first report of an enrolment that does not work (W-661, v1.3.11) had none of this. In it, macOS opened its enrolment sheet twice; whether
that needs our service was not proven. `machdep.piano_keyboard_auth` in `sysctls.txt` is the keyboard cover's authentication, not this.

## 7. To be checked on a tablet

Without a finger:

| Step | Expected |
| --- | --- |
| update, start, `log show` for `piano-touchid` | "the sensor's files are in place", "Touch ID is there" |
| `ioreg -rc PianoFingerprint`, start time, password, PIN, pattern, face, cover | `memory-held` and `sensor-powered` are No or missing, everything as in the version before |
| `piano-touchid off`, restart; `on` | Apple's service, no Touch ID in System Settings; back again |
| files removed from the ESP and the folder, restart | the same as off |
| System Settings > Touch ID & Password > add, password, cancel without a touch | `memory-held` is No again: QTEE let go of the 12 MiB image |
| `kill -9` of the service four times within a minute | Apple's service is back, password works |

With a finger:

| Step | Expected |
| --- | --- |
| System Settings > Touch ID & Password > add | asks for the password, enrols, finger stays after a restart; `rpmb-writes-refused` is 0 or missing in `ioreg` |
| lock, touch | opens |
| restart, touch before the first password | does not open; after the password it does |
| five touches with another finger | password needed; after it the finger works again |
| sleep with the lock screen waiting, wake, touch | opens; no wake-ups from the sensor while asleep |
| delete the finger | does not open; `memory-held` is No |
| HyperOS afterwards | its own screen lock and fingerprints work as before |

## 8. For work on the service

What macOS 27.3.1 expects, from the contributor's work: the service subclasses `BiometricKitXPCServer`. Each finger has a paired accessory
(type 2, flags 6). The lockout state is a bit mask: 0x208 ready, 0x20c locked out, 0x210 password needed. Enrolment progress is status 100
to 355. Status 99 ends the second enrolment step, and System Settings then shows "Done". `acm_fastsim=1` lets the credential manager take
the credential from the driver.
