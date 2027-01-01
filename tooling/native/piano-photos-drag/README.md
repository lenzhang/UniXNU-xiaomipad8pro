# piano-photos-drag: how evenly Photos scrolls

The tablet row of W-547, with made-up pictures only. Use a tablet whose Photos library is empty, or make a new library first (hold Option
while Photos opens). The pictures stay in that library until somebody deletes them.

```sh
swift make-pictures.swift /tmp/made-up 500          # on the Mac: 500 pictures of 12 megapixels, about 1.8 GB; copy the folder to the tablet
bash photos-drag.sh /private/var/tmp/photos-new     # on the tablet, as root; 120 Hz, unlocked, no finger on the glass
python3 judge.py photos-new                         # on the Mac, with the folder copied back
```

Before the run: in Photos, File > Import the folder, wait until the import is over, and open Library > All Photos at a medium grid size.
Run it once with the old driver and once with the new one, same place in the library, same window size.

`stops that end in a copy` and `refused for a writer` must be 0 with the new driver (27 and 27 in the user's minute, v1.3.7).
When they are 0 with the old driver too, Photos sent no undeclared job in this run and the row proves nothing: see `unlisted=` of Photos in
`machdep.piano_gpu_frames` (`before.txt`, `after.txt`), which has to rise. `pictures a second` and `gpu ms a picture` say what is left.
