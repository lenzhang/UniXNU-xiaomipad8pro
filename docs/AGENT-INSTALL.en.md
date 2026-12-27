<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
<!-- Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
Origin: yzddmr6/onepluspad-2pro-macos docs/AGENT-INSTALL.en.md at 8ba1bacd308cd8c9f370867ffa0f331450a854c4
Piano adaptation. See upstream/NOTICE-full-guide-1227.md and ../LICENSES/BSD-2-Clause-Patent.txt. -->
# Assistant procedure for Piano

[简体中文](AGENT-INSTALL.md) · [Owner guide](INSTALL.en.md) · [Computer commands](BUILD.en.md) · [Recovery decisions](FAQ.en.md)

Use this sequence for Xiaomi Pad 8 Pro (`piano`, SM8750), native macOS 27.3. The linked sections contain the commands and expected results. Work within the owner's authorization. A request for instructions or a host-only check ends before any tablet contact. Never run a block as a script.

## 0. Establish intent

Ask for missing facts and wait before proceeding with the affected step.

- Which outcome does the owner want? Distinguish a RAM trial, first disk install, preserving update, repair, destructive reinstall, returning to Android and recovery after interruption. For an interrupted operation go directly to [step 3](#3-recover).
- Which device, memory, measured storage, stock build, region, current systems, actual partition sizes and reservations? Which account, language and time zone must survive? Have the owner enter passwords and unlock credentials privately.
- Which installed build and project revision, target kit, board identity, ESP and Data binding, profile, original run, backup set and verified rollback generation are available? Keep identifiers and paths local. For the running version use [first boot](INSTALL.en.md#first-boot).
- If the existing tablet offers [Restart and Update](INSTALL.en.md#upgrade), guide the owner through that release's own maintenance flow. Keep any LAN publisher available. For an older install without it, identify the matching computer kit. A missing kit cannot be replaced by an image from another board.

## 1. Check before changing anything

1. Use [host checks](BUILD.en.md#host) and [saved captures](BUILD.en.md#layout) first. Report each missing input separately. A generated profile with a refused verdict cannot authorize a write. Confirm [backups](FAQ.en.md#backups) include personal files from every system and a verified original Android set.
2. For authorized device work, confirm [ABL, product, serial, unlock, battery and slot](INSTALL.en.md#enter-bootloader-fastboot) again before execution. A serial listing alone cannot distinguish fastbootd. Use the literal hardware serial in each device command. For the daily launcher match its registry label to that serial. With slot B or a failed slot check use the [slot decision](FAQ.en.md#slot-a).
3. Present the target, source and candidate versions, proposed extents, data lost and kept, backup evidence and rollback path. Pause for explicit approval before a write or erase. Approval of an update does not cover repartitioning. If the plan changes, show the changes before proceeding.

## 2. Take one route

| Route | Execution and success boundary |
| --- | --- |
| Source or trial | [Build and RAM preview](BUILD.en.md#ram-preview). Keep logs through the last successful stage. Verify volatile Data and the actual boot chain. Report a missing root as such. Stop here on an unqualified unit. |
| Fresh | [Staged install](BUILD.en.md#first-install). Check the selected backup and plan, `READY` entries and live map. Tell the owner when Android must boot and reformat. Recheck slot success and obtain storage readback before judging the desktop. |
| Upgrade | [Tablet route](INSTALL.en.md#upgrade) or [computer route](BUILD.en.md#daily-update). Preserve layout and Data. The computer updater has no preview switch. Validate the pair and expected installation before starting. Retain `RUN` and compare the candidate with what actually started. |
| Reinstall | First try the matching predecessor. If a destructive rebuild is requested, confirm exactly which volumes would be lost. Without a qualified plan preserving the requested other systems, stop. Never substitute the fresh stock flow. |
| Android | Distinguish [one-time selection](INSTALL.en.md#switch-systems), [boot set replacement and factory restore](FAQ.en.md#android). Require matching originals and separate erase consent for factory recovery. |

Keep one writer and an attached terminal. Record the stage, exit status and last output privately. Wait through quiet hashing, writing, readback and restart. Never interrupt a write, clear a hold, use raw partition commands or improvise an active-slot change.

## 3. Recover

Identify the **last verified** step, even if the device now starts. Preserve the old kit, failed kit, intent, run and backups. With unknown state use [read-only inspection](BUILD.en.md#inspect) when safe. A dry run does not read the tablet.

- For the staged installer distinguish pre-write refusal from partial GPT or unverified boot/ESP. No general resume. Preserve the session on exit 3 and use [the recovery table](BUILD.en.md#interruption).
- For a daily update, `ESP_WRITE_STARTED` without verified completion is ambiguous. A verified write can qualify for `--resume` with the original run. For rollback require verified predecessor evidence. Follow the printed action, with consent, once the current state is understood.
- For a tablet update record the phase, offered version, pending or healthy status and whether the old release returned. Do not feed that state to the host updater as a run folder. For a missing menu or a rejected RAM boot return to [slot diagnosis](FAQ.en.md#slot-a).

## 4. Close the session

After a successful maintenance check confirm return to ABL. On disk require [first-boot evidence](INSTALL.en.md#first-boot), the expected Data, GUI after login, [cover keys](FAQ.en.md#cover-keys) and a cold start. `PASS-PENDING-LOGIN` is incomplete. Keep the original and replacement recovery sets. Give the owner a redacted summary with goal, scope actually performed, last verified stage, changed regions, booted version, preservation checks, remaining uncertainty and the next safe action. Separate source, host and observed tablet results.
