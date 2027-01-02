# piano-video-page: does the picture of a web video stand still while its sound goes on

One page with made-up clips inside (test pictures and beeps). It does what a page of short videos does, for about 65 seconds, and judges
itself: each picture the browser shows is counted (`requestVideoFrameCallback`) against the clock of the sound. No account, no network
beyond the cable, no AppleScript. W-637.

```sh
python3 make-page.py OUT/video-page.html              # on a Mac with ffmpeg, once; about 11 MB
python3 -m http.server 8637 --bind 127.0.0.1 --directory OUT      # on the same Mac
ssh -R 8637:127.0.0.1:8637 TABLET                     # the tablet reaches it as its own port 8637
open -a Safari http://127.0.0.1:8637/video-page.html  # on the tablet, as its user; then click Start
```

It has to come from a server: WebKit gives a page that was opened as a file no Media Source. With `#auto` behind the address it starts
by itself without sound. Keep the window in front and leave it alone until the title says `PASS 8/8` or `FAIL`; then take a screenshot.
For Stage Manager click "Window switching" and go to another app and back every three seconds while it runs.

| Step | What it does |
| --- | --- |
| size change, H.264 | Media Source: 720p, 1080p, 720p in one stream. WebKit closes the decoder and opens another at each change. |
| codec change, then size, HEVC | H.264, HEVC 1080p, HEVC 720p with open groups |
| eight seeks | into the middle of groups, in all four parts |
| loop by the page | plays to the end and goes back to the start, twice |
| other videos come and go | a second video is made, plays a second and is thrown away, six times |
| hidden and shown | the video leaves the page and comes back, three times |
| plain file, loop / next one | the same without Media Source: WebKit gives the file to AVFoundation |

| Result | Meaning |
| --- | --- |
| `PICTURE STOOD n s, sound went on` | the fault of the report: no new picture for half a second or more, with the clock running |
| `ALL STOOD n s` | picture and clock stood for 1.5 s or more |
| `ERROR` | the browser gave the video up; a real page then loads it again, which looks like a start from the beginning |
| `DID NOT PLAY` | less than a second was played |

After a FAIL read `sysctl machdep.piano_video_vt_state machdep.piano_video_timing`: `errors`, `last-failed` and `refused-samples` name
what our decoder did. The page trusts the browser's word that a picture was shown, so look at the moving test pattern too.
To watch a real site use `../piano-safari-video`.

Measured on a Mac (macOS 27.2.1, WebKit view, 2027-01-02): PASS 8/8, longest still picture 0.15 s. Not run on a tablet yet.
`python3 tests/test_video_page.py` checks the judgement of made-up runs, in a second; it needs `node`.
