# Does a stroke vanish from a note while the next one is written?

`pen-strokes.sh` answers it on the tablet without a pen (GitHub #44, W-571). A made-up pen (`machdep.piano_touch_inject`,
contacts `px,y,force`) writes stroke A, then stroke B. While B is written, pictures of the screen are taken and read pixel by
pixel. It needs root, no finger on the glass, and about 15 seconds.

```sh
bash tooling/native/piano-pen-strokes/make-run.sh > one-file.sh   # on the Mac
sudo bash one-file.sh [X Y [OUT]]                                 # on the tablet
```

## The screen before, by hand

1. Landscape, unlocked, Light appearance, Notes as the only window in front, as large as the screen.
2. A new note. Insert a drawing (the pen tip symbol in the tool bar), so that the drawing tools are on the screen. Choose the
   plain black **pen**, not the marker or the pencil. No lines or grid.
3. The drawing area is empty and covers the panel pixels from 850,800 to 2350,1320 (the screen has 3200 x 2136): the middle, a
   little to the right. No tool palette, no pop-up over it. For another place give X and Y, the top left corner; the size stays.
4. Start the script from ssh, or from a Terminal that is not over that area. Undo both strokes before a second run.

## What it says

One line for each source of pictures: `scanout` (what the display shows) and `windowserver` (what CoreAnimation composes).

- `PASS`: A was in every picture taken while B was written, and the paper kept its color.
- `FAIL`: A was gone in some, or the paper changed (to black, for instance). `*-while-b.png` is the picture with the least of A.
- `NO WORD`: with the reason. One source without a word does not matter when the other has one. A source only counts if it shows
  the finished strokes at the end and B while it is written.

`presents` shows whether CoreAnimation gave a layer a plane that the display does not have (`kinds=` with an `o`): then the
strokes would be lost in the display path. `GPU jobs` has the frames of PaperKitExtension and WindowServer.

## The same note without the two layers

PaperKit has a switch of its own for the way a note is drawn. With it a note is one picture, as in other apps (PencilKit's mode
0 instead of 2; `tooling/metal/probes/keptstrokes` in DirectMetal has the modes). As the logged-in user:

```sh
defaults write -g internalSettings.drawing.disableSixChannelBlendInPaper -bool YES    # quit and open Notes, run the script
defaults delete -g internalSettings.drawing.disableSixChannelBlendInPaper             # afterwards
```

`FAIL` without the switch and `PASS` with it: the strokes are lost where PencilKit mixes the two layers.

The host test is `tests/test_pen_strokes.py`: the pen's text through the touch driver's own parser, and the verdict on drawn
pictures. Not run on a tablet yet.
