# App Store: install, Open, and Open again after a restart

| File | On the tablet | What it does |
| --- | --- | --- |
| `piano-store-apps.c` | `/usr/local/libexec/piano-store-apps`, a desktop-session task at each login | gives an app in `/Applications` that LaunchServices does not record there its record; `--check` only reads |
| `store-state.sh` | copied for a check, not installed | the launchd jobs an install goes through: on, off, held, unloaded |
| `store_outcome.py` | never; runs on the Mac | names the step where an attended install stopped |
| `test_store.py`, `fixtures/` | never | host tests with stand-ins for LaunchServices and launchd |

## The path of an install

1. App Store.app talks to `appstoreagent` and the CommerceKit agents of the desktop session, and to `appstored` in the system domain.
2. `installcoordinationd`, `appinstalld` and `installd` put the app into `/Applications`, which is on the Data volume, with its receipt.
3. LaunchServices records the app. The kernel pairs the root and Data volumes (k27 0079, 0081, 0083), so the record is
   `/Applications/NAME.app` on the volume of `/`. A record from before the pairing names `/System/Volumes/Data/Applications`.
4. The App Store offers Open for what is recorded on `/`. A restart changes nothing: the database is on the Data volume.

Step 3 is the one Piano once broke and repaired by hand (`docs/results-2026-11-29.md`). `piano-store-apps` repairs it on any tablet: at
login it looks, waits 15 s for macOS to record a missing app itself, then registers what is still missing and looks again, five
times in under eight minutes at most. It reads no receipt, touches no file and logs counts only.

## One attended install

The lead alone types the test account and any code, on the tablet. Write down only the step names below with true or false. No
screenshot, name, code or log. Stop at a sign-in that repeats, or a question beyond the test account's own sign-in (`challenge`).

1. Before: `sh store-state.sh 501`. Every `job` line should read `on`, `mobileactivationd` alone `off` or `unloaded` (it crashes without
   Apple's factory identity; removed, its clients get an answer at once, while `held` leaves them waiting). Note the others.
2. App Store, one free app the lead chose, Get. Note `launched`, `account_prompt`, `download_started`, `download_finished`.
3. `piano-store-apps --check` as the desktop user gives `on_disk` (`incomplete=0`, `store` one higher) and `recorded`
   (`data_path=0 absent=0`). Note `open_offered`, press Open, note `opened`.
4. Restart, log in, wait one minute. `--check` again (`restart_recorded`), then the App Store page (`restart_open_offered`), Open
   (`restart_opened`).
5. On the Mac: `python3 -I -B store_outcome.py < observation.json`.

| Outcome | What it separates | Look at next |
| --- | --- | --- |
| `ACCOUNT_PROMPT` | the Store wants the account; nothing was downloaded | sign-in and clock |
| `DOWNLOAD_NOT_STARTED` | no prompt, no progress | the `off`, `held` and `unloaded` jobs of step 1 |
| `DOWNLOAD_FAILED` | progress ended with an error; `/Applications` has no new app | network, free space, then the same jobs |
| `INSTALL_INCOMPLETE` | the app's folder is there without its program | the installer jobs |
| `NOT_IN_LAUNCHSERVICES` | the app is complete, `--check` counts it as `absent` or `data_path` | `paired_volumes`, then `piano-store-apps` |
| `STORE_DOES_NOT_SEE_IT` | recorded, yet the page still shows Get | reopen the App Store once, then `appstoreagent` |
| `..._AFTER_RESTART` | it worked before the restart | what the restart changed |

An uninstall is the user's: drag the app to the Trash. Taking this unit out of the kit removes the program; the records stay, because they are
what macOS itself writes for an app in `/Applications`.
