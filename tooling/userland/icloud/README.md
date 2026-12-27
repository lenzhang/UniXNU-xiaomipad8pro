# iCloud: the jobs it needs, and the trial that shows it works

`piano-icloud.sh` runs once at each desktop login, as the user. It gives back iCloud jobs that this project's old Data seed switched
off, then records whether the local parts are ready. `round_trip.py` runs on the Mac beside the tablet and keeps the result of the
attended trial. Neither reads, stores or prints an account, a name, an address or content.

## What was switched off

The seed of the virtual machine era switched 39 user jobs off in launchd's table for uid 501, to spare a 4 GiB guest. Read on a tablet
on 2026-11-22, `com.apple.bird` (iCloud Drive) and `com.apple.mediastream.mstreamd` (shared albums) were still off. The photo library
and iCloud Photos had been off too and were given back by hand that day. A later live step gave the rest back on the tablet it ran on.
Nothing in this tree did, so a store made from that seed has no iCloud Drive. A tablet read on 2026-12-25 had no record for any of
them, which is macOS's default (on): there this task changes nothing.

`apsd`, `akd`, `accountsd`, `cloudd`, `fileproviderd`, `calaccessd` and `dataaccessd` were never on a list of ours. The quiet policy and
Wallet have their own tasks. `mobileactivationd` is a separate matter: it crashes without Apple's factory identity, the kernel refuses
to start it, and nothing here changes or imitates that.

## The restore

- Five jobs were switched off by the seed only, and all together: `bird`, `mstreamd` and Find My's three. All five off means the
  table is the seed's. Then the photo library, iCloud Photos, shared albums and iCloud Drive are switched on and loaded. Find My stays
  as found, since no service here needs it.
- Any other table is the user's: one job off among them stays off.
- The decision is recorded in `restored.tsv` before the first change and is made once for each account. Later logins only finish what
  a failure left open. A job switched off after that stays off.
- `piano-icloud --rollback` switches the restored jobs off again, and later logins leave them so.

The state is in `~/Library/Application Support/com.unixnu.piano/icloud`.

## The readiness line

`/usr/local/libexec/piano-icloud --status` (as the user) reads once and changes nothing. The login run writes the same line to `status`.

    state=ready network=ok clock=ok push=connected account=ok calendar=ok drive=ok photos=ok restored=0

| Field | Read from | Words |
| --- | --- | --- |
| network | configd's `State:/Network/Global/DNS` | ok, waiting |
| clock | `sntp` against the server of `/etc/ntp.conf`, within 300 s | ok, off, unread (no server answered) |
| push | the job of `apsd` and an open TCP connection of its process (`nettop`) | connected, unconnected, or the job's state |
| account, calendar, drive, photos | `launchctl print` of the jobs each needs | ok, or the first job that is disabled, not-loaded or respawning |

The login run waits for the network without polling, then looks again for up to eleven minutes, since `timed` corrects a wrong clock and
`apsd` connects some time after. **`ready` is not proof of synchronization.** A connected `apsd` can still deliver nothing.

When `restored` is not 0 after the first login, log out and in once before the trial: an app that was open may hold a dead connection.

## The attended trial

    python3 -I round_trip.py fixtures DIR     # event.ics, note.txt, note-edited.txt, picture.png
    python3 -I round_trip.py run RECORD.json
    python3 -I round_trip.py score RECORD.json

The keeper of the test account types the ID and the code on the tablet, and nowhere else. The recorder says each step and takes `ok`,
`fail CLASS`, `stop challenge` or `stop security`. Anything else is asked again and not kept. For each of Calendar, ordinary Drive and
Photos: create on the tablet, read and edit on a consenting second device, see the change arrive untouched, read it back, restart, read
again, delete, see it gone. Then sign out. Services are judged apart: PASS, FAIL with the class of the first failure, OPEN, or STOP.

`stop challenge` is a sign-in that keeps asking. `stop security` is any data or security prompt beyond a normal sign-in. Use
`attestation` when a service says that the device cannot be verified, `undelivered` when a change shows only after a refresh or not at
all, and `mismatch` when it arrives wrong. Keep the record outside git. With the Store row added it is an ACC1 record of
[service_readiness.py](../tests/service_readiness.md).

## Tests

    nice -n 19 python3 -I -B tooling/userland/icloud/tests/test_piano_icloud.py
    nice -n 19 python3 -I -B tooling/userland/icloud/tests/test_round_trip.py

Both use models and invented answers only.
