#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# On the tablet, as root, unlocked, no finger on the glass: a page in Safari is scrolled down to its end and up again with made-up fingers,
# and the slow pictures are compared with the ones in time: was the GPU busy, a process's CPU, or did everybody wait? Under 60 s.
# Three rounds: Safari alone; with the touch page of System Settings (two videos) open behind it, as in the report; the same once more while
# the Metal driver writes down WindowServer's render passes (that round is slower by itself: read its shares, not its times).
#   bash page-scroll.sh [OUT, a new folder (/private/var/tmp/w573-TIME)] [URL]
set -u
out=${1:-/private/var/tmp/w573-$(date +%H%M%S)}; url=${2:-https://www.axure.com/new-in-10}
[ "$(id -u)" = 0 ] || { echo "root only: the traces and the made-up fingers" >&2; exit 1; }
mkdir "$out" || exit 1
user=$(stat -f %Su /dev/console); uid=$(id -u "$user")
as() { launchctl asuser "$uid" sudo -u "$user" "$@"; }
val() { sysctl -n "$1" 2>/dev/null | tr ' ' '\n' | sed -n "s/^$2=//p" | head -1; }
ws=$(pgrep -x WindowServer); settings=$(pgrep -x "System Settings")
spool=$(sudo -u _windowserver getconf DARWIN_USER_TEMP_DIR); spool=${spool%/}; token=w573-$(date +%H%M%S)
switch="$spool/piano-gpu-profile.WindowServer"
finish() {   # everything this script turned on is off again; System Settings stays open only if it was
  trap - EXIT
  touch "$out/stop"; wait
  sysctl machdep.piano_trace_gpu_on=0 machdep.piano_trace_display_on=0 > /dev/null 2>&1
  grep -qs "token=$token " "$switch" && unlink "$switch"
  [ -n "$settings" ] || killall -q "System Settings"
}
trap finish EXIT; trap 'exit 1' INT TERM

flicks() {   # FROM TO: ten flicks of 0.41 s
  local script="" n
  for n in 1 2 3 4 5 6 7 8 9 10; do script="$script 30:1600,$1 90:1600,$2 30:1600,$2 260:"; done
  sysctl "machdep.piano_touch_inject=$script" > /dev/null || { echo "this touch driver does not take made-up fingers" >&2; exit 1; }
  sleep 4.3
  last=$(sysctl -n machdep.piano_touch_inject | sed -n 's/.* last="\([^"]*\).*/\1/p')   # a muted screen says so only now
  case "$last" in played*) ;; *) echo "the fingers did not play: ${last:-no word from the touch driver}" >&2; exit 1 ;; esac
}
cpu() {   # the CPU seconds so far of WindowServer, WebKit's GPU process, its page processes and the touch page's videos
  ps -axo time=,comm= | awk '{ n = split($1, p, ":"); s = 0; for (i = 1; i <= n; i++) s = s * 60 + p[i]
    if ($0 ~ /\/WindowServer$/) a += s; else if ($0 ~ /WebKit\.GPU$/) b += s; else if ($0 ~ /WebKit\.WebContent$/) c += s; else if ($0 ~ /TouchExtension$/) d += s }
    END { printf "%.2f %.2f %.2f %.2f", a, b, c, d }'
}
sampler() { while [ ! -e "$out/stop-$1" ] && [ ! -e "$out/stop" ]; do echo "$(val machdep.piano_gpu_frames now_us) $(cpu)"; sleep 0.25; done > "$out/samples-$1.txt"; }
round() {   # NAME
  sysctl machdep.piano_trace_gpu_on=1 machdep.piano_trace_display_on=1 > /dev/null || { echo "no traces in this driver" >&2; exit 1; }
  sampler "$1" & local reader=$!
  flicks 1650 450; sleep 1; flicks 450 1650; sleep 0.7
  sysctl machdep.piano_trace_gpu_on=0 machdep.piano_trace_display_on=0 > /dev/null
  touch "$out/stop-$1"; wait "$reader"
  sysctl -b machdep.piano_trace_gpu > "$out/gpu-$1.bin"; sysctl -b machdep.piano_trace_display > "$out/display-$1.bin"
}

cat > "$out/read.awk" <<'AWK'
# One round: every picture's interval, with the GPU jobs, the GPU's busy time and the display holds in it. Times in us.
function load(file, t, k, a, b, c,   cmd, line, n, i, w, f, cap, next_, count, start, o) {
  cmd = "od -An -v -tu4 '" file "'"; n = 0
  while ((cmd | getline line) > 0) { i = split(line, f, " "); for (o = 1; o <= i; o++) w[n++] = f[o] }
  close(cmd)
  if (n < 12 || w[0] != 827479109 || !w[6]) return 0
  cap = w[3]; next_ = w[8] + w[9] * 4294967296; us = w[5] / w[6] / 1000
  count = next_ < cap ? next_ : cap; start = next_ < cap ? 0 : next_ % cap
  if (n < 12 + 6 * count) return 0
  for (i = 0; i < count; i++) {
    o = 12 + ((start + i) % cap) * 6
    t[i] = (w[o] + w[o + 1] * 4294967296) * us; k[i] = w[o + 2]; a[i] = w[o + 3]; b[i] = w[o + 4]; c[i] = w[o + 5]
  }
  return count
}
function least(x, y) { return x < y ? x : y }
function most(x, y) { return x > y ? x : y }
function share(x, y) { return y ? 100 * x / y : 0 }
BEGIN {
  np = nh = ne = ns = nb = nf = used = 0
  nd = load(display, dt, dk, da, db, dc); ng = load(gpu, gt, gk, ga, gb, gc)
  if (!nd || !ng) { print "  NO TRACE (" nd " display, " ng " GPU entries)"; exit 1 }
  for (i = 0; i < nd; i++) {
    if (dk[i] == 21 && db[i] % 2 && int(db[i] / 2) % 2) { shown[np++] = dt[i]; period = dc[i] * us }
    else if (dk[i] == 16 && db[i]) asked[db[i]] = dt[i]                       # a swap that waits for this hold
    else if (dk[i] == 27 && (da[i] in asked)) { heldat[nh] = dt[i]; held[nh++] = dt[i] - asked[da[i]] }
    else if (dk[i] == 28 && (dc[i] % 256 == 1 || dc[i] % 256 == 2)) early[ne++] = dt[i]
  }
  if (np < 10) { print "  ONLY " np " PICTURES: did the page scroll?"; exit 1 }
  first = most(dt[0], gt[0]); open = 0; mhz = 0
  for (i = 0; i < ng; i++) {
    if (gk[i] == 1) { if (!open) { from = gt[i]; open = 1 } last = ga[i]; subt[ns] = gt[i]; subws[ns++] = gb[i] == ws }
    else if ((gk[i] == 2 || gk[i] == 5) && open && ga[i] >= last) { bt[nb] = from; be[nb++] = gt[i]; open = 0 }
    else if (gk[i] == 3) { if (!mhz) mhz = ga[i]; ft[nf] = gt[i]; fm[nf++] = ga[i] }
  }
  if (open) { bt[nb] = from; be[nb++] = gt[ng - 1] }
  s = q = h = e = f = worst = 0
  for (p = 1; p < np; p++) {
    x = shown[p - 1]; y = shown[p]; gap = y - x
    while (s < ns && subt[s] <= x) s++
    while (q < nb && be[q] <= x) q++
    while (h < nh && heldat[h] <= x) h++
    while (e < ne && early[e] <= x) e++
    while (f < nf && ft[f] <= x) mhz = fm[f++]
    if (x < first || gap <= 0) continue
    jobs = mine = busy = long = wait = 0
    for (j = s; j < ns && subt[j] <= y; j++) { jobs++; mine += subws[j] }
    for (j = q; j < nb && bt[j] < y; j++) busy += least(be[j], y) - most(bt[j], x)
    for (j = h; j < nh && heldat[j] <= y; j++) long = most(long, held[j])
    for (j = e; j < ne && early[j] <= y; j++) wait++
    span = gap * mhz; now = mhz
    for (j = f; j < nf && ft[j] <= y; j++) { span += (y - ft[j]) * (fm[j] - now); now = fm[j] }
    v = int(gap / period + 0.5); g = v <= 1 ? 1 : v == 2 ? 2 : v <= 16 && mine ? 3 : 4    # 4: nothing moved
    N[g]++; G[g] += gap; J[g] += jobs; M[g] += mine; B[g] += busy; H[g] += long; C[g] += span; E[g] += wait
    lo[used] = x; hi[used] = y; of[used++] = g
    if (g == 3 && gap > worst) { worst = gap; worstat = x - shown[0] }
  }
  seen = 0
  while ((getline line < samples) > 0) {
    if (split(line, now5, " ") < 5) continue
    if (seen) {
      for (g = 1; g <= 4; g++) part[g] = 0
      for (p = 0; p < used; p++) if (hi[p] > old[1] && lo[p] < now5[1]) part[of[p]] += least(hi[p], now5[1]) - most(lo[p], old[1])
      len = now5[1] - old[1]; g = part[3] > len / 2 ? 3 : part[1] + part[2] > len / 2 ? 1 : 4
      T[g] += len; for (i = 2; i <= 5; i++) U[g, i] += (now5[i] - old[i]) * 1000000
    }
    for (i = 1; i <= 5; i++) old[i] = now5[i]
    seen = 1
  }
  printf "  %.0f Hz, %d pictures in %.1f s\n", 1000000 / period, np, (shown[np - 1] - shown[0]) / 1000000
  name[1] = "in time"; name[2] = "2 refreshes"; name[3] = "3-16 (slow)"
  printf "  %-12s %6s %7s %7s %7s %7s %5s %6s %8s %6s\n", "pictures", "count", "ms", "WSjobs", "others", "GPUms", "GPU%", "MHz", "held-ms", "early"
  for (g = 1; g <= 3; g++) if (N[g])
    printf "  %-12s %6d %7.1f %7.1f %7.1f %7.1f %4.0f%% %6.0f %8.1f %6.1f\n", name[g], N[g], G[g] / N[g] / 1000, M[g] / N[g], (J[g] - M[g]) / N[g], B[g] / N[g] / 1000, share(B[g], G[g]), C[g] / G[g], H[g] / N[g] / 1000, E[g] / N[g]
  for (g = 1; g <= 3; g += 2) if (T[g])
    printf "  CPU, %-6s %4.1f s: WindowServer %3.0f%%, WebKit.GPU %3.0f%%, pages %3.0f%%, touch page %3.0f%%\n", (g == 1 ? "fluent" : "slow"), T[g] / 1000000, share(U[g, 2], T[g]), share(U[g, 3], T[g]), share(U[g, 4], T[g]), share(U[g, 5], T[g])
  if (N[3] < 5) { print "  VERDICT not slow in this round"; exit }
  printf "  longest slow picture %.0f ms, %.1f s after the first\n", worst / 1000, worstat / 1000000
  if (share(B[3], G[3]) >= 80) print "  VERDICT GPU: it works all through the slow pictures"
  else if (T[3] && share(U[3, 2], T[3]) >= 70) print "  VERDICT CPU: WindowServer computes all through the slow pictures"
  else print "  VERDICT WAIT: neither the GPU nor WindowServer's CPU is full"
}
AWK
judge() { echo "== $1: $2"; awk -v display="$out/display-$1.bin" -v gpu="$out/gpu-$1.bin" -v samples="$out/samples-$1.txt" -v ws="$ws" -f "$out/read.awk"; }

as open -a Safari "$url" || exit 1
sleep 7
round alone
pane=$(defaults read /System/Library/ExtensionKit/Extensions/TouchExtension.appex/Contents/Info CFBundleIdentifier 2>/dev/null)
[ -n "$pane" ] && { as open "x-apple.systempreferences:$pane"; sleep 2.5; as open -a Safari; sleep 1; }
pgrep -x TouchExtension > /dev/null && behind="touch page behind" || behind="NO TOUCH PAGE, Safari alone again"
round videos
new=$(mktemp "$spool/piano-gpu-profile.new.XXXXXX") && { echo "token=$token set=cp seconds=9 max_mb=32" > "$new"; chmod 644 "$new"; mv -f "$new" "$switch"; }
round passes
sysctl machdep.piano_gpu_state machdep.piano_dpu_direct_scanout machdep.piano_surface_sync > "$out/kernel.txt" 2>&1
[ -s "$switch.$token.txt" ] && cp "$switch.$token.txt" "$out/passes.txt" && unlink "$switch.$token.txt"
finish
echo "$(val machdep.piano_dpu_idle_state selected_hz) Hz; skin $(val machdep.piano_gpu_state skin_dC) dC; GPU ceiling $(val machdep.piano_gpu_state cap_mhz) MHz ($(val machdep.piano_gpu_state bind))"
judge alone "Safari alone" > "$out/alone.txt" 2>&1 &
judge videos "$behind" > "$out/videos.txt" 2>&1 &
judge passes "$behind, passes timed" > "$out/timed.txt" 2>&1 &
wait
cat "$out/alone.txt" "$out/videos.txt" "$out/timed.txt"
if grep -qs "^pass " "$out/passes.txt"; then
  echo "== WindowServer's render passes by GPU time (ms in all, passes, ms each, mode, size, draws, shaders)"
  awk '/^pass /{ split("", v); for (i = 3; i <= NF; i++) { e = index($i, "="); v[substr($i, 1, e - 1)] = substr($i, e + 1) }
    key = v["mode"] " " v["size"] " " v["draws"] " " substr(v["fs"], 1, 90); t[key] += v["chunk_us"]; n[key]++ }
    END { for (key in t) printf "%.0f %d %.2f %s\n", t[key] / 1000, n[key], t[key] / n[key] / 1000, key }' "$out/passes.txt" | sort -rn | head -12
else echo "NO PASSES: $(head -1 "$out/passes.txt" 2>/dev/null | cut -c1-300 | grep . || echo "the driver did not take the switch in $spool")"; fi
echo "raw files: $out"
