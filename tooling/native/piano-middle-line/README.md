# piano-middle-line: do the two halves of the panel fit together

The tablet row of W-572. The panel is fed by two pipes that meet between its columns 1599 and 1600. `middle-line` shows lines and small
text over the whole panel for 30 s: 10 s at rest, 10 s moving sideways by one pixel a refresh, 10 s moving down by four. Two red marks, at
the top and at the bottom edge, name the middle.

```sh
xcrun clang -arch arm64 -mmacosx-version-min=14.0 -fobjc-arc -O2 middle-line.m -framework AppKit -framework QuartzCore -o middle-line   # on the Mac
bash middle-line.sh             # on the tablet, as root, beside middle-line, unlocked: "1400 x 935", the size of the report
bash middle-line.sh 3200 2136   # the panel's own size, where nothing is scaled
```

The camera stands straight before the red marks, close enough that single lines are seen (a hand's width of the screen in the picture), and
films all three parts; 60 pictures a second or more for the last one.

| Band, from the top | The halves fit | The start of the right half is wrong (v1.3.7 and older at a scaled size) | One half is a refresh late |
|---|---|---|---|
| Upright lines, one in eight | all alike | at rest, one black bar about four times as wide as a line, exactly between the marks | as the first column |
| Steep lines | each runs through | the line that crosses the middle is missing for about 40 rows, then is wide for about 15 | as the first column |
| Level and slanting lines | each runs through | the slanting ones are broken at the middle, with a short level piece; the level ones are whole | in part 3 the level ones have a step at the middle |
| Small text | as everywhere | letters are cut or smeared in a strip 4 to 5 panel pixels wide, which stands still while the text moves | as the first column |

At the panel's own size the first column is expected with every version. A line at rest between columns 799 and 800 or 2399 and 2400 as well
would be the edges of the DSC slices instead.

`TOGETHER` counts the pictures whose address both pipes named right after the flush; `APART` would be a tear in the middle.
