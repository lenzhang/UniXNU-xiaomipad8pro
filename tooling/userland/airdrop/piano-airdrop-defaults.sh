#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4 image/project-links.sh (UPSTREAM)
# piano-airdrop-defaults: AirDrop's pairing codes are off unless the user set them. With them on, macOS 27 lists a device of the
# same Apple Account only through Apple's device registration, which this tablet cannot have, and drops the way that recognizes
# it by the account's certificate. Devices of other people and what they may send stay with the user's AirDrop setting and
# sharingd's own question.
#
# Runs once a boot (PianoHelper's task com.unixnu.piano-airdrop-defaults), so an existing installation gets the default as a new
# one does. Any value somebody set, on or off, stands. cfprefsd writes the one key; the others stay.
set -u
airdrop=/Library/Preferences/com.apple.Sharing
/usr/bin/defaults read "$airdrop" PINPairingAirDrop >/dev/null 2>&1 && exit 0
/usr/bin/defaults write "$airdrop" PINPairingAirDrop -bool false || {
  /usr/bin/logger -t piano-airdrop-defaults 'PINPairingAirDrop: write failed'
  exit 1
}
/usr/bin/logger -t piano-airdrop-defaults 'PINPairingAirDrop: unset -> false'
