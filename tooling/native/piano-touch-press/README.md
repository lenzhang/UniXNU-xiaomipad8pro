# piano-touch-press: does a resting finger that presses harder move?

The tablet row of W-551. Direct touch and the virtual trackpad take the same positions, so one recording covers both.

```sh
bash touch-press.sh /private/var/tmp/press.txt     # on the tablet, as root over ssh: 20 s
python3 judge.py press.txt                         # on the Mac, with the file copied back
```

Lay one finger on an empty part of the desktop, keep it still for a second, then press harder and lighter three or four times without
sliding, and lift. `given to macOS` must stay under 0.30 mm. `decoded` is the finger's own roll and the noise. `the rule of v1.3.7` is the
old decoder on the same frames: when it does not move either, the finger lay on a good spot; repeat at other places, half a node
(2 mm) apart. `steps back` on the first line is the trembling of a finger that only rests (W-598): 0. Do it once on each panel (BOE, CSOT), and once at a window's title bar near the top of the screen.

The recording keeps the 9 x 9 nodes around the peak of every frame, so a real press can be decoded again on a Mac. It also says where the
glass was touched: do not type on the on-screen keyboard while it runs.

Without a person, the injector shows the hold alone (it gives positions, so the decoder has no part in it). Start the recorder, then as root:

```sh
sysctl machdep.piano_touch_inject="700:1600,1000,9 400:1610,1008,21 900:1610,1008,21 400:1610,1008,9 900:1610,1008,9 80:"
```

`decoded` is then 0.95 mm and `given to macOS` 0.00.
