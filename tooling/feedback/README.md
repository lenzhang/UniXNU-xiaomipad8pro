# Problem feedback

In PianoMonitor, open 问题反馈, choose a category and press 提交反馈 to send a report. Opening Control Center, recording,
previewing and saving are local. Release checks have their own explicit controls. On the installer's error page, 提交反馈
sends a snapshot of the installation log. Enter defaults to retrying installation. Neither client follows redirects or
retries a failed submission automatically.

- `endpoint` contains one HTTPS address. The app gets it at build time and the installer reads it at runtime. If it is
  empty, the installer hides the button. An empty address or failed upload makes the app save the same redacted archive
  to the Desktop, falling back to `~/Library/Logs/PianoMonitor` if needed. The result names the folder and file.
- The same server names the users' QQ group, so that a full group is replaced without a new version: `GET /v1/community` answers
  `{"group":{"kind":"qq","name":"…","number":"…","link":"https://…"}}`, or 404 when none is set. The app asks when its page
  更新与帮助 opens, at most once in 10 minutes, without a cookie or anything about the tablet. It keeps the last good answer, ignores
  any other, and draws the QR code from the link itself. Before the first answer it shows the group built into
  `PianoCommunity.swift`. The owner changes the group with `admin/piano-feedback group NUMBER LINK [--name NAME]` of the Worker.
- `pii-vectors.json` contains synthetic values that must disappear and diagnostics that must survive. Both clients run
  these cases. The Cloudflare Worker lives outside this repository and maintains its own copy. It scrubs the metadata
  fields and stores the archive as received, so both clients must redact the contents and filenames before sending.

The app's preview shows the summary and file list. The bundle includes `SUMMARY.md`, `meta.json`, read-only
`machdep.piano_*` states, ten-second readings from up to three boots, the previous boot's console, selected existing
crash, panic and hang reports, process names without arguments, and five minutes of filtered unified logs or the
recording interval. No stack tool runs. Input method processes and key events are filtered out. The largest optional
file is dropped first to meet the 3 MiB limit. Installer bundles contain only `meta.json` and the redacted `install.log`.

The inbox's expiry job deletes bundles and clears contact names after the configured retention period. Other metadata,
including the description and crash headlines, remains. Avoid writing personal details in free text.
