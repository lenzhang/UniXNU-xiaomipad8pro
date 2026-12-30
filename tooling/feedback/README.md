# Problem feedback

A user reports a problem with 问题反馈 in PianoMonitor, or with 提交反馈 on the installer's error page. Nothing is sent before
that button is pressed: there is no ping, no timer and no crash upload. After sending, the user sees one line and has no code to keep.

- `endpoint`: the inbox's address, one https line. The app gets it at build time, the installer reads it. While it is empty, the
  app saves the bundle to the Desktop and the installer shows no button.
- `pii-vectors.json`: made-up identity values that must disappear, and texts that must not change. The app's, the installer's and the
  inbox's redaction are tested on this one file; the inbox (a Cloudflare Worker, outside this repository) has a copy.

What a bundle holds: `SUMMARY.md`, `meta.json`, the read-only `machdep.piano_*` states, the ten-second ring of this boot and the two
before it, the previous boot's console, crash, panic and hang reports macOS has already written, the process list without
arguments, and five minutes of the filtered unified log (or the time of the recording). The app shows all file names and the summary before sending. At most 3 MiB;
the largest file is left out first. No stack tool runs (spindump, sample, sysdiagnose, ktrace) and no input method's log is read.
The inbox deletes bundles and contact names after 30 days and never reads the sender's address.
