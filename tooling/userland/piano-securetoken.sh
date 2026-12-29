#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
# piano-securetoken: lets an account that was kept out of SecureToken have one. onepluspad-2pro-macos's installers up to 0.14.1 put
# ";DisabledTags;SecureToken" into the AuthenticationAuthority of the account they made (UID 501); nothing in piano writes it. While it
# stands the account gets no token, and password dialogs that check through LocalAuthentication (Open Anyway, Find My Mac) refuse the
# right password. Once the running kernel makes tokens (AppleKeyStoreState publishes SoftwareSecureToken), this removes that one value.
# opendirectoryd then gives an administrator the system's first token at the next authentication; when another account has one, that
# account has to (sysadminctl -secureTokenOn). Every other value and account is left as it is.
# With a kernel that makes none the mark stays: without it a password change fails there.
# Adapted from onepluspad-2pro-macos image/project-links.sh (cec5413a0aa7d824cb3a42757ea11f93b89f2399), BSD-2-Clause-Patent.
# Installed as /usr/local/libexec/piano-securetoken, a task of PianoHelper: once per boot. Lines go to the system log.
# Host tests (tooling/userland/test-securetoken.py): dscl, ioreg and logger come from PATH.
set -u
mark=';DisabledTags;SecureToken'

say() {
  echo "piano-securetoken: $*"
  logger -t piano-securetoken "$*" 2> /dev/null || true
}
authority() { dscl . -read "/Users/$user" AuthenticationAuthority 2> /dev/null; }

ioreg -rd1 -c AppleKeyStore 2> /dev/null | grep -q '"SoftwareSecureToken" = Yes' || { say 'this kernel makes no SecureToken: nothing changed'; exit 0; }
user=$(dscl . -search /Users UniqueID 501 2> /dev/null | sed -n '1s/[[:space:]].*//p')
[ -n "$user" ] || { say 'no account 501 yet'; exit 0; }
authority | grep -qF "$mark" || { say 'the account may have a SecureToken already'; exit 0; }
if dscl . -delete "/Users/$user" AuthenticationAuthority "$mark" && ! authority | grep -qF "$mark"; then
  say 'the account of the installation may have a SecureToken now'
else
  say 'the mark could not be removed'
  exit 1
fi
