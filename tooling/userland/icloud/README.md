# iCloud: the jobs it needs, and the trial that shows it works

| File | On the tablet | What it does |
| --- | --- | --- |
| `piano-account-agents.sh` | `/usr/local/libexec/piano-account-agents`, a boot task, as root | gives back the iCloud and Find My jobs an old Data seed had off, before anybody logs in |
| `piano-computer-name.sh` | `/usr/local/libexec/piano-computer-name`, a boot task, as root | gives each tablet its own name once, for the network and the account's device list |
| `piano-icloud.sh` | `/usr/local/libexec/piano-icloud`, a task of each desktop login, as the user | records whether the local parts are ready |
| `round_trip.py` | never; runs on the Mac beside the tablet | keeps the result of the attended trial |

None of them reads, stores or prints an account, an Apple Account name, an address or content. Origins: [NOTICE.md](NOTICE.md).

## What was switched off

The seed of the virtual machine era switched 39 user jobs off in launchd's table for uid 501, to spare a 4 GiB guest. Read on a tablet
on 2026-11-22, `com.apple.bird` (iCloud Drive) and `com.apple.mediastream.mstreamd` (shared albums) were still off. The photo library
and iCloud Photos had been off too and were given back by hand that day. A later live step gave the rest back on the tablet it ran on.
A store made from that seed that never had that step has no iCloud Drive. A tablet read on 2026-12-25 had no record for any of
them, which is macOS's default (on): there the boot task changes nothing.

`apsd`, `akd`, `accountsd`, `cloudd`, `fileproviderd`, `calaccessd` and `dataaccessd` were never on a list of ours. The quiet policy and
Wallet have their own tasks. `mobileactivationd` is a separate matter: it crashes without Apple's factory identity, the kernel refuses
to start it, and nothing here changes or imitates that.

## The restore

launchd reads an account's overrides from `/private/var/db/com.apple.xpc.launchd/disabled.<uid>.plist` when it creates the session.
`piano-account-agents` writes there at boot, so the first login after an upgrade has all of the agents and no app meets a missing
service. (The login task of the desk4 cut did it as the user, after apps could have asked. Its record is read, so that nothing is done
twice and its `--rollback` stands.) With a session already up, launchd is told as well.

- Five jobs were switched off by the seed only, and all together: `bird`, `mstreamd` and Find My's three. All five off means the
  table is the seed's. Then these five and the photo library's two are switched on, for every account with a home in `/Users`.
- Any other table is the user's: one job off among them stays off.
- What is due is recorded in `/private/var/db/piano-userland/account-agents/<uid>` before the first change. A run that was cut is
  finished at the next boot. A job switched off after that stays off.
- `sudo /usr/local/libexec/piano-account-agents --rollback` switches the restored jobs off again, and later boots leave them so.

## The name

macOS names every tablet after the product, so two of them looked the same in Finder and in the account's device list.
`piano-computer-name` replaces only that name, once for each Data volume, with "Xiaomi Pad 8 Pro (XXXX)". XXXX comes from the Wi-Fi
address in the device tree or, where the tree has the shared placeholder, from a hash of the hardware serial. A name somebody gave
in System Settings stays.

## The readiness line

`/usr/local/libexec/piano-icloud --status` (as the user) reads once and changes nothing. The login run writes the same line to `status`.

    state=ready network=ok clock=ok push=connected account=ok calendar=ok drive=ok photos=ok

| Field | Read from | Words |
| --- | --- | --- |
| network | configd's `State:/Network/Global/DNS` | ok, waiting |
| clock | `sntp` against the server of `/etc/ntp.conf`, within 300 s | ok, off, unread (no server answered) |
| push | the job of `apsd` and an open TCP connection of its process (`nettop`) | connected, unconnected, or the job's state |
| account, calendar, drive, photos | `launchctl print` of the jobs each needs | ok, or the first job that is disabled, not-loaded or respawning |

The login run waits for the network without polling, then looks again for up to eleven minutes, since `timed` corrects a wrong clock and
`apsd` connects some time after. **`ready` is not proof of synchronization.** A connected `apsd` can still deliver nothing.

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

    nice -n 19 python3 -I -B tooling/userland/icloud/tests/test_account_agents.py
    nice -n 19 python3 -I -B tooling/userland/icloud/tests/test_piano_icloud.py
    nice -n 19 python3 -I -B tooling/userland/icloud/tests/test_round_trip.py

All use models and invented answers only.
