# piano-fullscreen-picture: where a full-screen picture is lost

The tablet row of W-560. Read only, root, about 20 s. Start it over ssh while the full-screen picture is black, and move the pointer a little:

```sh
bash fullscreen-picture.sh
```

| Verdict | The step |
|---|---|
| `LOST AT THE HANDOVER` | CoreAnimation takes the picture out of the desktop and the driver has no plane for it. With `"MaxNumLayers"=2` this is v1.3.7 and older. With 1 the layer has the screen to itself, which the change for W-560 does not cover. |
| `VIDEO LAYER` | An NV12 layer, which the driver composes under the desktop. |
| `NOT LOST IN THE DISPLAY PATH` | The picture is part of the desktop, and the desktop is shown. With a visible movie this is the pass of W-560. |
| `NO NEW PICTURES` | The app gives WindowServer no new picture. |

Pass for W-560: the movie is visible in full screen, `"MaxNumLayers"=1`, `NOT LOST IN THE DISPLAY PATH`, and `pointer moves on its own plane`
above 0 after the pointer was moved.
