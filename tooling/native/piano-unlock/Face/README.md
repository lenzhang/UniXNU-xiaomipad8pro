<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Face unlock (W-441)

A third way beside the PIN and the pattern, for the login window that `PianoUnlock.bundle` shows. The Mac password always works.

## Who decides

1. Only `piano-unlockd` (root) decides. It starts `piano-facecam` itself, over a socket pair.
2. The helper opens the front camera at the driver as root, gives up root, and sends 128 numbers per face (pictures only during a
   recording, for the preview). It knows no template and no password.
3. The service compares with `/private/var/db/piano-unlock/face.json` (root, 0600, numbers only) and kills the helper at its limit, at
   sleep, when the display goes off and when nobody waits any more.
4. No command carries a picture, numbers or "matched".
5. The password goes to `SecurityAgentHelper` alone, on the connection it holds open (`face_wait`). The peer is known by its audit token:
   a program on the sealed system with a system uid.
6. Recording needs Piano Monitor's path, the console's user, that user's Mac password, and a PIN or pattern of the same account. The path
   alone is weak (the app is signed ad hoc), so the password is the gate. User, owner and vault are compared again when the recording is
   stored; if somebody else comes to the console before that, it ends and nothing is stored.
7. The password is not stored a second time. After a PIN, pattern or password it stays in one locked page of the service's memory. It
   belongs to one account and one state of the vault: another user's login, another owner, a PIN or pattern that is changed or deleted, and
   a Mac password that turns out to be another one wipe it.
8. So after a restart the first unlock takes the PIN, the pattern or the password, as on a phone.
9. Five wrong faces in a row wipe it; the next PIN, pattern or password brings face unlock back. The PIN's lock-out holds for the face too.
10. A check starts when the display wakes under a waiting login window, or by a tap on the pill; not by locking. Before it is given out,
    the password is checked with OpenDirectory once more. A match belongs to one session: sleep, the display going off, a login window
    that closes or is replaced, and a new or ended password raise a number that is compared right before the send.

Limits (`FaceCore.h`): 4 s, 10 faces, 120 pictures a check; two matching pictures in a row; cosine 0.45 (measured below).

## What it cannot do

It is an ordinary camera: a photo can pass. A blink cannot be seen (YuNet gives five points, none on the lids). Parallax within half a
second is lost in the points' jitter: a flat picture held in a hand spreads the nose's offset by 0.065 of the eye distance (median of 60
faces, 15 pictures each), a real head turning by 1 to 3 degrees moves it by about 0.01 to 0.02.

Left out on purpose: `sudo` (PAM) and filling in the system's password sheets. Any program of the user can ask for either while the user
looks at the screen.

## Measured on a Mac, one thread

2,901 public-domain portraits of 1,297 people, single pictures compared:

| cosine | strangers accepted | the same person refused |
|---|---|---|
| 0.363 (OpenCV's own) | 1 in 460 | 1.1 % |
| 0.45 (used) | 1 in 19,000 | 1.1 % |

`FaceNet.h` against ONNX Runtime: cosine 0.99999. Detection takes 4 ms for each way up, recognition 23 ms, a RAW picture 9 ms.
`tests/` has no picture of anybody: a computed pattern and a drawn face. `make-face-model.py` downloads the two networks once, by
SHA-256, into `out/face-models`; `PIANO_FACE_MODELS=DIR` takes them from there instead.
