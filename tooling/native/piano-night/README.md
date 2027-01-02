# piano-night: what a night cost, and what it was spent on

Two readings, one in the evening and one in the morning, and no process between them: it costs nothing while the tablet sleeps. Not run on a
tablet yet (2027-01-02: host tests, and the report over a real tablet's `pmset -g log`).

```sh
sudo bash piano-night.sh start     # evening: the charger out, the apps open that stay open; then turn the screen off as always
sudo bash piano-night.sh read      # morning, before the charger goes in
bash piano-night.sh report DIR     # the report again, also on the Mac from a copied folder (/private/var/tmp/piano-night)
```

## The lines

| Line | From | Means |
| --- | --- | --- |
| `battery` | the gauge's remaining charge (`AppleRawCurrentCapacity`) | mAh and percent an hour. Each reading is good to 2 mAh, so after 8 hours the error is under 0.01 % an hour |
| `asleep` | `machdep.piano_sleep` | the share of the time spent in system sleeps, how many, how many were given up |
| `low power while asleep` | the firmware's own counters | how much of it with the CX rail off and the memory in self-refresh |
| `woken by (kernel)` | `machdep.piano_sleep` | the count per source: `rtc` is a timed wake |
| `wakes (macOS)` | `pmset -g log` | each wake with its reason, its length and the charge, and the sum per reason |
| `next wake asked for by` | `pmset -g log` | which process asked for the earliest timed wake, and how often |
| `longest holds` | `pmset -g log` | the longest assertions against sleep that ended that night |
| `kept awake behind the dark screen` | `/var/log/piano-sleepd.log` | how long each program held the tablet awake after the screen went dark; who used up its ten minutes |

A line with `!!` says why a figure does not count: a charger was in, or the tablet was restarted. It changes no setting.

To compare two nights, leave the same apps open and change one thing: `sudo pmset -b powernap 1` before one of them shows what Power Nap
costs (`sudo pmset -b powernap 0` puts it back).

Test: `python3 tooling/native/piano-night/tests/test_night.py`.
