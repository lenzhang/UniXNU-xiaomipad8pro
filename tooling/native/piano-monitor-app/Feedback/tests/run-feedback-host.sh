#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# The problem report on this host: redaction, crash grouping, the recorder, the bundle and its upload to an inbox on 127.0.0.1.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
monitor=$(cd "$here/../.." && pwd)
root=$(cd "$monitor/../../.." && pwd)
work=$(mktemp -d "$root/.monitor-feedback.XXXXXXXX")
server=
trap '[ -z "$server" ] || kill "$server" 2>/dev/null || true; rm -rf "$work"' EXIT
export TMPDIR="$work" CLANG_MODULE_CACHE_PATH="$work/clang" SWIFT_MODULECACHE_PATH="$work/swift"
# A stack tool can panic the tablet (AGENTS.md): their names may stand in comments only.
if grep -nE '\b(spindump|sysdiagnose|ktrace)\b|/usr/bin/sample\b' "$monitor/Feedback/"*.swift | grep -vE '^[^:]+:[0-9]+:[[:space:]]*//'; then
  echo "Feedback/ names a stack tool" >&2; exit 1
fi
# Each state the recorder asks for is one this repository's kernel or drivers have.
sed -n '/static let sysctls = \[/,/\]/p' "$monitor/Feedback/PianoLogRecorder.swift" | grep -oE 'piano_[a-z0-9_]+' | sort -u > "$work/names"
[ -s "$work/names" ]
while read -r name; do
  grep -rqE "\b$name\b" "$root/package" "$root/patches/k27" || { echo "machdep.$name: not in package/ or patches/k27" >&2; exit 1; }
done < "$work/names"
echo "sysctl names: $(wc -l < "$work/names" | tr -d ' ') found in the sources"
echo 'let kPianoFeedbackEndpoint = ""' > "$work/PianoFeedbackEndpoint.swift"
nice -n 19 xcrun swiftc -j 2 -target arm64e-apple-macos26.0 -enable-bare-slash-regex -parse-as-library \
  "$monitor/MonitorCore.swift" "$monitor/Panel/"{PianoControlCenterCore,PianoSettingsParts}.swift "$monitor/Feedback/"*.swift "$work/PianoFeedbackEndpoint.swift" "$here/feedback_tests.swift" \
  -framework AppKit -framework IOKit -framework SystemConfiguration -o "$work/feedback_tests"
python3 -B "$here/inbox.py" "$work/inbox" & server=$!
# Until it has written its address, or is gone: on a busy host its imports alone took more than 5 s.
SECONDS=0
until [ -s "$work/inbox" ]; do
  kill -0 "$server" 2>/dev/null || { status=0; wait "$server" || status=$?; server=; echo "inbox.py ended (status $status) before it wrote its address" >&2; exit 1; }
  [ "$SECONDS" -lt 120 ] || { echo "inbox.py runs but has not written its address in 120 s" >&2; exit 1; }
  sleep 0.05
done
url=$(cat "$work/inbox")
nice -n 19 "$work/feedback_tests" "$root/tooling/feedback/pii-vectors.json" "$work" "$url" "$url/refuse"
# One report arrived: the others were refused, and the redirect was not followed.
python3 - "$work/inbox.got" "$work/inbox.asked" <<'PY'
import json, sys
got = [json.loads(line) for line in open(sys.argv[1])]
assert len(got) == 1, got
assert got[0]['agent'] == 'PianoMonitor' and got[0]['meta']['source'] == 'macos' and got[0]['meta']['category'] == 'wifi', got
assert got[0]['names'][:2] == ['SUMMARY.md', 'meta.json'], got
print('inbox: one report, readable')
asked = [json.loads(line) for line in open(sys.argv[2])]
assert [path for path, _ in asked] == ['/v1/community'] * 2 + ['/refuse/v1/community', '/refuse/redirect/v1/community', '/stall/v1/community'], asked
for _, headers in asked:   # nothing about who asks: no cookie, no language, no version
    assert set(headers) <= {'Host', 'Accept', 'Accept-Language', 'Accept-Encoding', 'Connection', 'User-Agent'}, headers
    assert headers['User-Agent'] == 'PianoMonitor' and headers['Accept-Language'] == '*', headers
print('inbox: the question about the group names nobody')
PY
