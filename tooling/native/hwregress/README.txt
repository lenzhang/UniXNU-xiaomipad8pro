Step 3.6.79 installed hardware regression

  hwregress.sh TAG [--pad pad1|pad2] [--only item,item,...] [--dry-run]

Run from the lead's Mac with the target already booted from disk, logged in
and unlocked, with a clear desktop. Use the wired harness transport. Have
only the selected Piano gadget connected for touch testing and park the
pointer on the empty desktop. Keep the room lighting steady during brightness
testing and close other workloads before the idle and GPU measurements.
The Mac uses Python 3, GNU timeout, ffmpeg and the Xcode macOS SDK.

Items: boot, touch, wifi, brightness, auto-brightness, speakers, microphone,
charging, thermal, sleep-wake, bluetooth, cameras, video-decode, gpu, 120hz.
Pad1 is the default. Pad2 never runs Wi-Fi probes or power commands. A pad1
radio that starts off stays off. The runner expects pad1 to be associated
before exercising auto-reconnect and makes no join or credential requests.

Dry run prints the selected commands and branches, including restoration.
It does not acquire a lock, connect to a tablet, open the credential, create
a results directory, build probes or record anything. Use a tag made of
letters, numbers, periods, underscores or hyphens. Live output is under
~/scratch/display/hwregress/results. Each row names its evidence in results.tsv.
END records the counts and exit status. A FAIL exits 1. INFO or
NOT-TESTABLE-UNATTENDED means the corresponding claim still needs evidence.

The SSH helper is /tmp/pssh.sh. The runner uses the kit checks.tsv and the
matching run-regress.py implementation under the Step 79 kit's worktree.
Install verify is not run again because it reboots. The selected overlapping
checks reuse their sealed commands and grading rules. Boot uses the install
wrapper's userland receipt and the boot timestamp with product/build versions.
Keep the existing production settings during the run. Temporary tools and
samples use private per-run paths. The tablet microphone sample is deleted
after measuring it and is never copied to the Mac. PianoSnap is no-wake
and the screenshot stays private with the rest of the live run.
Keep all test apps and panel settings steady through brightness restore.
If a restore cannot be verified, the runner reports FAIL and retains the
tablet's temporary brightness workspace. The 120 Hz row reports the CG mode
and both hardware counters during a light animation. A boot-only counter
measurement is reported as INFO if the live snapshot interface is unavailable.

Owner follow-up: tap and drag on the glass to prove the physical digitizer,
press the tablet power button to sleep and wake and confirm the lit desktop,
listen for the speaker tone and speak near the on-board microphone if a quiet
run is inconclusive. Grant microphone access at the tablet if it prompts.
Pair a Bluetooth keyboard and mouse and try them.
Connect the approved wall adapter for a charging retest when needed, at least
one minute before the run: with the Xiaomi adapter the charging row must read
fast_charge=alive (a pump session carried current) or held:<gate>. Open
the front and rear cameras and confirm live frames. Retain those results
alongside the unattended rows before updating the hardware status table.
