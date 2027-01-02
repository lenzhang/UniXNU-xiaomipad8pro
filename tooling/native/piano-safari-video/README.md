# piano-safari-video: who stands still when a video in Safari does

The tablet row of W-637: on a page with many short videos the picture stood still while the sound went on, or a video began again from its
start. The reports say that no process of WebKit ended and that the decoder had no error. They cannot say who stood still. This can.

Before the run: in Safari, Settings > Advanced > Show features for web developers, then Settings > Developer > Allow JavaScript from Apple
Events. Open the page, start a video with sound, and leave its window in front. macOS asks once whether Safari may be controlled.

```sh
bash safari-video.sh /private/var/tmp/video-new 40          # on the tablet, as root; go from video to video by hand, as the user did
bash safari-video.sh /private/var/tmp/video-switch 40 switch    # the same with Finder and Safari in front in turn, Stage Manager on
python3 judge.py video-new                                  # on the Mac, with the folder copied back
```

The probe writes the clock of each video, the pictures it showed and the events of its player, four times a second. It writes no address,
title or text of the page. Loading the page again ends it. The decoder's counters are read as often, and every picture of the screen is
taken from the flip trace.

| `judge.py` says | What it means, and the next step |
| --- | --- |
| the decoder had pictures and did not give them back: OURS | Our decoder. `decoder.txt` has its times before and after (`piano_video_timing`). |
| WebKit decoded again from a key frame | WebKit gave pictures for decoding that it did not want back: after a seek, or when it dropped what it had. An event `seeking` in `page.txt` tells the two apart. |
| the decoder went on: WebKit did not put its pictures up | Between the decoder and the page's layer: WebKit's GPU process and the sharing of the surfaces. |
| nothing was given to the decoder | The page's player or WebKit's reading, above our drivers. |
| the clock stood still: nothing was loaded ahead | The network or the page. |
| the clock stood still: there was video loaded ahead | As in the first rows; the decoder's numbers of that time are in `kernel.txt`. |
| began again: the page loaded it again / sought back / it had ended | The page does it. |
| began again: without any event | WebKit. Compare the WebKit processes that ended. |
| no stop, but `screen:` has many gaps over 50 ms | The videos are right and the desktop's pictures come late: the GPU's time, see `../piano-photos-drag/passes-any.sh`. |

The decoder's counters are of all videos together. A page that loads the next videos ahead feeds the decoder for those too, so "the decoder
went on" is certain only when one video plays; `page.txt` shows how many were active. Stops shorter than 0.5 s are not listed.

`python3 tests/test_safari_video.py` runs the probe in a made-up page with `node`, the tablet script with stand-ins, and the judgement of
made-up runs (about 15 s). Nobody has run it on a tablet yet.
