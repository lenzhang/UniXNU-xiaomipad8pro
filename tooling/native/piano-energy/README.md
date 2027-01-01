# piano-energy: the whole tablet's power in fixed scenes

One command on the tablet, about 9 minutes, one line per scene: what the battery gave, how sure that is, and where it may have gone. It has
not run on a tablet yet (2027-01-01: host tests only).

```sh
bash tooling/native/piano-energy/build.sh out/piano-energy          # on the Mac; copy that folder to the tablet, then there as root:
bash piano-energy.sh --trust --keep /private/var/tmp/energy-before  # desktop page scroll drag video dark, at the rate that is set
bash piano-energy.sh --trust --against /private/var/tmp/energy-before    # after a change: was it more than the error?
bash piano-energy.sh --trust --hz 60,120,144 --only page,scroll     # what the rate costs
bash piano-energy.sh --only dark,dark-nowifi --sleep 30             # what Wi-Fi adds with the display off, and a real sleep
```

Before it: the charger out, and every USB cable to a computer too (it charges); so ssh goes over Wi-Fi. The screen unlocked, nobody touching the
tablet, the start storm over, and the same apps open as in the run it is compared with (the first line counts them). `--trust` is
piano-ux-goals' (its README): without it `scroll` is VOID.

## The scenes

Each settles for 20 s and is then read for 60 s, at one brightness (`--brightness`, 0.5 of the slider; not in nits) with automatic brightness off.

| Scene | What runs |
| --- | --- |
| `desktop` | the desktop alone: the apps' windows are hidden, and shown again after it |
| `page` | a local page in Safari that nobody touches |
| `scroll` | the same page, swipes of 120 events a second one after the other |
| `drag` | `piano-window-drag` moves its window at every refresh |
| `video` | a local 1080p file, 30 pictures a second, H.264, without its sound, in a window (`energyact`) or `--video FILE` |
| `dark` | the display off, the tablet awake with Wi-Fi: `caffeinate -i` keeps piano-sleepd from its sleep after 15 s |
| `dark-nowifi` | the same with Wi-Fi off; ssh hangs until it is back. The difference is what Wi-Fi adds |
| `sleep` | `--sleep MINUTES`: real suspends of at most 600 s each, ended by the kernel's timer (`machdep.piano_sleep_max_next`) |

`scroll` and `drag` also send what a finger does to the clocks (`uxtrace report`, a notice every 8 ms); its own cost is in the number.

## The number and its error

- mW is the mean of `InstantAmperage` x `Voltage` of `AppleSmartBattery`: both gauges' Current(), each the mean of about a second, in steps of
  1 mA a pack (4 mW). The driver reads them every 5 s, so 60 s are 12 readings. Only a reading with a new `LastValidSampleUptimeMS` counts.
- `+-` is 95 % of the mean's scatter over those readings (Student). It holds for a steady scene. A load that beats with the 5 s, or one short
  burst between two readings, is not seen: measure a small change twice, or with `--seconds 300`.
- What the error leaves out: the gauges' own gain, the same in both runs, so it falls out of a comparison but not out of the absolute number.
- The gauges' remaining charge is good to 2 mAh: about 460 mW over 60 s, so it is only shown there and decides nothing. For a sleep it is the
  only way: +-3 mAh are about 90 mW over 30 minutes and 23 mW over 2 hours.
- `--against` puts both errors together (the root of the squares) and says when the change is not more than that.

Behind the number: how long the clusters' CPUs were idle and at which clocks (from the driver), the idle state in use (with
`piano-cpuidle=0` it is WFI on every CPU, so idle time is WFI time), the GPU's time at each clock (with a driver from before 2027-01-01: its level seen once a second), its busy time and how long it was off,
the panel's rate and pictures a second (the flip trace), interrupts a second (timer, between CPUs, devices; Wi-Fi's and touch's own counters),
the five processes with the most wakeups and with the most CPU, skin and battery temperature. A process that ended in the scene is not there.

A scene is VOID when: the charger came in, fewer than 6 readings, nothing moved in a scene that has to move (10 pictures/s), its window went away,
the rate or the brightness was not the one asked for, the display came on in the dark, the tablet slept less than 80 % of the time asked.

It uses no stacks, ktrace, kperf or powermetrics, starts nothing that stays, and prints no names of users, networks or windows (names of
processes: yes). It puts back brightness, automatic brightness, rate, Wi-Fi and the apps it quit, also when it is stopped. After `kill -9` only
Wi-Fi comes back by itself. The CDHash of `--trust` stays until the next start.

## With the charger in: not possible today

The charger feeds the system; `machdep.piano_power_pause=1` stops only the charging. The driver can suspend the input (USBIN_CMD_IL, bit 0) for
1 s as a step of its own repair (`package/PianoPower/ChargerFix.h`) and nothing longer. For a run it would need: a lease that the driver
itself ends when nobody renews it, ended also by sleep, shutdown, unplugging, a fault and the driver's stop, a floor for the battery, and a charge policy
that knows the input is off on purpose. That is a change to the charger driver with a review and an attended test of its own.

`energytrace` (root: the readings and the lines) and `energyact` (the user's session: rate, brightness, video; no entitlement) are new; the page, the
swipes and the flip trace's arithmetic are piano-ux-goals'. `tests/run-tests.sh` builds all of it and runs the script against stubs.
