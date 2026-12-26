# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Name where one attended App Store install stopped. Reads one JSON object of booleans on stdin, prints OUTCOME and STEP.

The steps, in order. true: seen, false: looked and it was not so, null or absent: not looked at.
  launched           the App Store shows its pages
  account_prompt     it asks to sign in (again) and the app does not start to download; an ordinary first sign-in that is
                     followed by the download is not a prompt here
  challenge          the sign-in repeats, or it asks for more than the test account's own sign-in
  download_started   Get turned into progress
  download_finished  progress reached its end without an error
  on_disk            the app's folder is in /Applications with its program (piano-store-apps --check counts no incomplete one)
  recorded           LaunchServices has it at that path (--check: data_path=0 absent=0)
  open_offered       the App Store shows Open for it, not Get
  opened             its window came up from that button
after a restart and login, nothing pressed in the App Store before:
  restart_recorded, restart_open_offered, restart_opened

Exit status 0 for PASS, 1 for anything else. Unknown keys are ignored and never printed.
"""
import json
import sys

STEPS = (
    ("launched", "STORE_NOT_AVAILABLE"),
    ("download_started", "DOWNLOAD_NOT_STARTED"),
    ("download_finished", "DOWNLOAD_FAILED"),
    ("on_disk", "INSTALL_INCOMPLETE"),
    ("recorded", "NOT_IN_LAUNCHSERVICES"),
    ("open_offered", "STORE_DOES_NOT_SEE_IT"),
    ("opened", "OPEN_FAILED"),
    ("restart_recorded", "LOST_FROM_LAUNCHSERVICES_AFTER_RESTART"),
    ("restart_open_offered", "STORE_DOES_NOT_SEE_IT_AFTER_RESTART"),
    ("restart_opened", "OPEN_FAILED_AFTER_RESTART"),
)


def outcome(record):
    if not isinstance(record, dict):
        return "VOID", "input"
    if record.get("challenge") is True:
        return "STOP", "challenge"
    for step, failure in STEPS:
        seen = record.get(step)
        if step == "download_started" and seen is not True and record.get("account_prompt") is True:
            return "ACCOUNT_PROMPT", "account_prompt"
        if seen is False:
            return failure, step
        if seen is not True:
            return "OPEN", step
    return "PASS", "restart_opened"


if __name__ == "__main__":
    try:
        result = outcome(json.load(sys.stdin.buffer))
    except (ValueError, RecursionError):
        result = "VOID", "input"
    print(*result)
    sys.exit(result[0] != "PASS")
