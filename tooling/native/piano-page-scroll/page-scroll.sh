#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# On the tablet, as root, unlocked, no finger on the glass: a page in Safari is scrolled down to its end and for longer up again with made-up
# fingers, and the slow pictures are compared with the ones in time. Under 60 s. The scene is the one of the report: "1400 x 935" at 90 Hz
# and the touch page of System Settings with its two videos in sight, the finger on the part of Safari it leaves free. Three rounds:
#   report   down, then up twice as long, only traced
#   scaled   shorter, while the Metal driver writes down WindowServer's render passes (slower by itself: read its shares)
#   native   the same passes at the size and rate the tablet had before, which it gets back
#   bash make-run.sh > one-file.sh     (on the Mac; the tablet gets that file, with the program of scene.c in it)
#   bash one-file.sh [OUT, a new folder (/private/var/tmp/w573-TIME)] [URL]
set -u
scene_b64=''   # make-run.sh fills this in
out=${1:-/private/var/tmp/w573-$(date +%H%M%S)}; url=${2:-https://www.axure.com/new-in-10}
[ "$(id -u)" = 0 ] || { echo "root only: the traces and the made-up fingers" >&2; exit 1; }
[ -n "$scene_b64" ] || { echo "no helper in this file: run what make-run.sh prints" >&2; exit 1; }
mkdir "$out" || exit 1
echo "$scene_b64" | base64 -D | gunzip > "$out/scene" && chmod 755 "$out/scene" || exit 1
user=$(stat -f %Su /dev/console); uid=$(id -u "$user")
as() { launchctl asuser "$uid" sudo -u "$user" "$@"; }
val() { sysctl -n "$1" 2>/dev/null | tr ' ' '\n' | sed -n "s/^$2=//p" | head -1; }
ws=$(pgrep -x WindowServer); settings=$(pgrep -x "System Settings"); token=w573-$(date +%H%M%S)
places=""
finish() {   # everything this script turned on is off again; System Settings stays open only if it was
  trap - EXIT
  touch "$out/stop"
  exec 9>&-   # the helper puts the display's size back
  sysctl machdep.piano_trace_gpu_on=0 machdep.piano_trace_display_on=0 > /dev/null 2>&1
  disarm
  wait
  [ -n "$settings" ] || killall -q "System Settings"
}
disarm() { echo "$places" | while read -r dir; do grep -qs "token=$token" "$dir/piano-gpu-profile.WindowServer" && unlink "$dir/piano-gpu-profile.WindowServer"; done; }
trap finish EXIT; trap 'exit 1' INT TERM HUP

flicks() {   # COUNT FROM TO: flicks of 0.41 s at $x
  local left=$1 some n script last
  while [ "$left" -gt 0 ]; do
    some=$((left > 15 ? 15 : left)); left=$((left - some)); script=""
    for n in $(seq "$some"); do script="$script 30:$x,$2 90:$x,$3 30:$x,$3 260:"; done
    sysctl "machdep.piano_touch_inject=$script" > /dev/null || { echo "this touch driver does not take made-up fingers" >&2; exit 1; }
    sleep "$(echo "$some * 0.41 + 0.15" | bc)"
  done
  last=$(sysctl -n machdep.piano_touch_inject | sed -n 's/.* last="\([^"]*\).*/\1/p')   # a muted screen says so only now
  case "$last" in played*) ;; *) echo "the fingers did not play: ${last:-no word from the touch driver}" >&2; exit 1 ;; esac
}
cpu() {   # the CPU seconds so far of WindowServer, WebKit's GPU process, its page processes and the touch page's videos
  ps -axo time=,comm= | awk '{ n = split($1, p, ":"); s = 0; for (i = 1; i <= n; i++) s = s * 60 + p[i]
    if ($0 ~ /\/WindowServer$/) a += s; else if ($0 ~ /WebKit\.GPU$/) b += s; else if ($0 ~ /WebKit\.WebContent$/) c += s; else if ($0 ~ /TouchExtension$/) d += s }
    END { printf "%.2f %.2f %.2f %.2f", a, b, c, d }'
}
now() { val machdep.piano_gpu_frames now_us; }
sampler() {   # also, for later: WindowServer's threads, the processor's clocks, free memory in percent
  while [ ! -e "$out/stop-$1" ] && [ ! -e "$out/stop" ]; do
    t=$(now); echo "$t $(cpu)"
    { echo "== $t $(sysctl -n kern.memorystatus_level) $(sysctl -n machdep.piano_cpufreq_state | grep -oE 'now_mhz=[0-9]+' | tr '\n' ' ')"; ps -M -p "$ws"; } >> "$out/threads-$1.txt"
    sleep 0.25
  done > "$out/samples-$1.txt"
}
round() {   # NAME DOWN UP (numbers of flicks)
  sysctl machdep.piano_trace_gpu_on=1 machdep.piano_trace_display_on=1 > /dev/null || { echo "no traces in this driver" >&2; exit 1; }
  sampler "$1" 9>&- & local reader=$!
  flicks "$2" "$bottom" "$top"
  now > "$out/up-$1"
  flicks "$3" "$top" "$bottom"; sleep 0.4
  sysctl machdep.piano_trace_gpu_on=0 machdep.piano_trace_display_on=0 > /dev/null
  touch "$out/stop-$1"; wait "$reader"
  sysctl -b machdep.piano_trace_gpu > "$out/gpu-$1.bin"; sysctl -b machdep.piano_trace_display > "$out/display-$1.bin"
}
arm() {   # NAME: in each folder WindowServer may look into; it reads one of them
  echo "$places" | while read -r dir; do
    [ -d "$dir" ] && new=$(mktemp "$dir/piano-gpu-profile.new.XXXXXX") || continue
    echo "token=$token-$1 set=work format=compact seconds=3 max_mb=48" > "$new"; chmod 644 "$new"; mv -f "$new" "$dir/piano-gpu-profile.WindowServer"
  done
}
collect() {   # NAME
  while read -r dir; do
    file="$dir/piano-gpu-profile.WindowServer.$token-$1.txt"
    [ -s "$file" ] && cp "$file" "$out/passes-$1.txt" && unlink "$file"
  done <<< "$places"
}
where() {   # the finger's place now that the windows are where they are
  as "$out/scene" spot "$(pgrep -x Safari)" "$(pgrep -x "System Settings" || echo 0)" > "$out/windows-$1.txt"
  read -r x top bottom free < "$out/windows-$1.txt"
  case "$free" in free|covered) echo "$1: finger at $x, $top to $bottom; Safari there is $free" ;; *) echo "no place for the finger: $(head -1 "$out/windows-$1.txt")" >&2; exit 1 ;; esac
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
function who(pid) { return pid == ws ? "WindowServer" : (pid in names) ? names[pid] : "process " pid }
function story(p, title,   x, y, i, cmd) {   # one picture's events in order, the swaps' and WindowServer's own first of all
  x = lo[p] - 25000; y = hi[p]; cmd = "sort -n"
  printf "  %s, %.1f ms, %.1f s after the turn (ms before it was shown):\n", title, (y - lo[p]) / 1000, (y - up) / 1000000; fflush()
  for (i = 0; i < nd; i++) if (dt[i] >= x && dt[i] <= y) {
    if (dk[i] == 26) what = "hold " da[i] " taken"
    else if (dk[i] == 27) what = "hold " da[i] " ended"
    else if (dk[i] == 16) what = "swap " da[i] " submitted, waits for hold " db[i]
    else if (dk[i] == 17) what = "swap " da[i] " programmed, fence " db[i]
    else if (dk[i] == 28 && dc[i] % 256) what = "swap " da[i] " too early (" dc[i] % 256 ")"
    else if (dk[i] == 21 && int(db[i] / 2) % 2) what = "SHOWN"
    else continue
    printf "    %7.2f %s\n", (dt[i] - y) / 1000, what | cmd
  }
  for (i = 0; i < ng; i++) if (gt[i] >= x && gt[i] <= y) {
    if (gk[i] == 1) what = "  GPU job " ga[i] " from " who(gb[i])
    else if (gk[i] == 2) what = "  GPU job " ga[i] " done"
    else if (gk[i] == 7) what = "  frame: " gb[i] " us of work at " ga[i] " MHz"
    else continue
    printf "    %7.2f %s\n", (gt[i] - y) / 1000, what | cmd
  }
  close(cmd)
}
BEGIN {
  while ((getline line < processes) > 0) { split(line, f5, " "); n = split(line, f6, "/"); names[f5[1]] = f6[n] }
  np = nh = ne = ns = nb = nf = nr = nw = used = 0
  nd = load(display, dt, dk, da, db, dc); ng = load(gpu, gt, gk, ga, gb, gc)
  if (!nd || !ng) { print "  NO TRACE (" nd " display, " ng " GPU entries)"; exit 1 }
  for (i = 0; i < nd; i++) {
    if (dk[i] == 21 && db[i] % 2 && int(db[i] / 2) % 2) { shown[np++] = dt[i]; period = dc[i] * us }
    else if (dk[i] == 16 && db[i]) asked[db[i]] = dt[i]                       # a swap that waits for this hold
    else if (dk[i] == 27 && (da[i] in asked)) { heldat[nh] = dt[i]; held[nh++] = dt[i] - asked[da[i]] }
    else if (dk[i] == 28 && (dc[i] % 256 == 1 || dc[i] % 256 == 2)) early[ne++] = dt[i]
  }
  if (np < 10) { print "  ONLY " np " PICTURES: did the page scroll?"; exit 1 }
  first = most(dt[0], gt[0]); open = mhz = before = 0
  for (i = 0; i < ng; i++) {
    if (gk[i] == 1) { if (!open++) from = gt[i]; subt[ns] = gt[i]; subws[ns++] = gb[i] == ws; out[ga[i]] = gb[i]; since[ga[i]] = gt[i] }
    else if (gk[i] == 2 && (ga[i] in out)) {
      rt[nr] = gt[i]; rpid[nr] = out[ga[i]]; rus[nr++] = gt[i] - most(since[ga[i]], before)   # the time the GPU had for this job alone
      before = gt[i]; delete out[ga[i]]
      if (!--open) { bt[nb] = from; be[nb++] = gt[i] }
    }
    else if (gk[i] == 7) { wt[nw] = gt[i]; wus[nw++] = gb[i] }
    else if (gk[i] == 3) { if (!mhz) mhz = ga[i]; ft[nf] = gt[i]; fm[nf++] = ga[i] }
  }
  if (open) { bt[nb] = from; be[nb++] = gt[ng - 1] }
  s = q = h = e = f = r = z = 0
  for (p = 1; p < np; p++) {
    x = shown[p - 1]; y = shown[p]; gap = y - x
    while (s < ns && subt[s] <= x) s++
    while (q < nb && be[q] <= x) q++
    while (h < nh && heldat[h] <= x) h++
    while (e < ne && early[e] <= x) e++
    while (r < nr && rt[r] <= x) r++
    while (z < nw && wt[z] <= x) z++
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
    for (j = r; j < nr && rt[j] <= y; j++) { P[g, rpid[j]] += rus[j]; seenpid[rpid[j]] = 1 }
    for (j = z; j < nw && wt[j] <= y; j++) { W[g] += wus[j]; Wn[g]++ }
    N[g]++; G[g] += gap; J[g] += jobs; M[g] += mine; B[g] += busy; H[g] += long; C[g] += span; E[g] += wait
    if (x >= up) { upn[g]++; upus[g] += gap } else { downn[g]++; downus[g] += gap }
    lo[used] = x; hi[used] = y; of[used++] = g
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
  printf "  %-12s %5s %5s %6s %7s %7s %7s %5s %5s %8s %6s %8s\n", "pictures", "down", "up", "ms", "WSjobs", "others", "GPUms", "GPU%", "MHz", "held-ms", "early", "frame-ms"
  for (g = 1; g <= 3; g++) if (N[g])
    printf "  %-12s %5d %5d %6.1f %7.1f %7.1f %7.1f %4.0f%% %5.0f %8.1f %6.1f %8.1f\n", name[g], downn[g], upn[g], G[g] / N[g] / 1000, M[g] / N[g], (J[g] - M[g]) / N[g], B[g] / N[g] / 1000, share(B[g], G[g]), C[g] / G[g], H[g] / N[g] / 1000, E[g] / N[g], Wn[g] ? W[g] / Wn[g] / 1000 : 0
  for (g = 1; g <= 3; g += 2) if (N[g]) {
    printf "  GPU ms a picture, %s:", name[g]
    for (pid in seenpid) if (P[g, pid] / N[g] >= 50) printf " %s %.1f", who(pid), P[g, pid] / N[g] / 1000
    print ""
  }
  for (g = 1; g <= 3; g += 2) if (T[g])
    printf "  CPU, %-6s %4.1f s: WindowServer %3.0f%%, WebKit.GPU %3.0f%%, pages %3.0f%%, touch page %3.0f%%\n", (g == 1 ? "fluent" : "slow"), T[g] / 1000000, share(U[g, 2], T[g]), share(U[g, 3], T[g]), share(U[g, 4], T[g]), share(U[g, 5], T[g])
  if (N[3] < 5) { print "  VERDICT not slow in this round"; exit }
  if (share(B[3], G[3]) >= 80) print "  VERDICT GPU: it works all through the slow pictures"
  else if (T[3] && share(U[3, 2], T[3]) >= 70) print "  VERDICT CPU: WindowServer computes all through the slow pictures"
  else print "  VERDICT WAIT: neither the GPU nor WindowServer's CPU is full"
  if (!tell) exit
  # The slow picture with the most slow ones around it is the report's kind; a single late one is not.
  for (p = 0; p < used; p++) if (of[p] == 3) {
    crowd = 0
    for (j = p - 8; j <= p + 8; j++) if (of[j] == 3) crowd++
    if (crowd > best) { best = crowd; chosen = p }
  }
  printf "  most slow pictures among 17 in a row: %d\n", best
  story(chosen, "one of them")
}
AWK
judge() { echo "== $1: $2"; awk -v display="$out/display-$1.bin" -v gpu="$out/gpu-$1.bin" -v samples="$out/samples-$1.txt" -v processes="$out/processes.txt" -v up="$(cat "$out/up-$1")" -v tell="$3" -v ws="$ws" -f "$out/read.awk"; }
passes() {   # NAME: by GPU time, all passes alike in one line
  echo "== $1: WindowServer's render passes (ms in all, share, passes, ms each, mode, size, draws, shaders)"
  if ! grep -qs '^p ' "$out/passes-$1.txt"; then
    echo "  NO PASSES: $(head -1 "$out/passes-$1.txt" 2>/dev/null | cut -c1-300 | grep . || echo "the driver did not take the switch in: $places")"; return
  fi
  awk '/^p /{ split("", v); for (i = 3; i <= NF; i++) { e = index($i, "="); if (e) v[substr($i, 1, e - 1)] = substr($i, e + 1) }
    key = v["m"] " " v["s"] " " v["d"] " " substr(v["f"], 1, 110); t[key] += v["cu"]; n[key]++; all += v["cu"] }
    END { for (key in t) printf "  %.0f %.0f%% %d %.2f %s\n", t[key] / 1000, 100 * t[key] / all, n[key], t[key] / n[key] / 1000, key }' "$out/passes-$1.txt" | sort -rn | head -14
}

# The folder WindowServer keeps open for the switch says where it looks. If it has none open, the likely ones get the switch.
base=$(sudo -u _windowserver getconf DARWIN_USER_TEMP_DIR); base=${base%/}
lsof -n -P -w -p "$ws" 2>/dev/null | awk '$5 == "DIR"' > "$out/folders.txt"
places=$(sed -E 's/^([^ ]+ +){8}//' "$out/folders.txt" | grep '/folders/')
[ -n "$places" ] || { echo "WindowServer has no temporary folder open"; places="$base
$base/com.apple.WindowServer"; }

exec 9> >(as "$out/scene" hold 1400 935 90 > "$out/size.txt" 2>&1)
as open -a Safari "$url" 9>&- || exit 1
sleep 2.5
pane=$(defaults read /System/Library/ExtensionKit/Extensions/TouchExtension.appex/Contents/Info CFBundleIdentifier 2>/dev/null)
[ -n "$pane" ] && as open "x-apple.systempreferences:$pane" 9>&-
sleep 3.5
tr '\n' ';' < "$out/size.txt"; echo
where report
round report 20 30
ps -axo pid=,comm= > "$out/processes.txt"
arm scaled; round scaled 6 4; collect scaled
exec 9>&-; sleep 1.5
where native
arm native; round native 6 4; disarm; collect native
sysctl machdep.piano_gpu_state machdep.piano_dpu_direct_scanout machdep.piano_surface_sync machdep.piano_mem > "$out/kernel.txt" 2>&1
finish
echo "$(val machdep.piano_dpu_idle_state selected_hz) Hz; skin $(val machdep.piano_gpu_state skin_dC) dC; GPU ceiling $(val machdep.piano_gpu_state cap_mhz) MHz ($(val machdep.piano_gpu_state bind))"
judge report "1400 x 935 at 90 Hz, touch page in sight" 1 > "$out/report.txt" 2>&1 &
judge scaled "the same, passes timed" "" > "$out/scaled.txt" 2>&1 &
judge native "the size from before, passes timed" "" > "$out/native.txt" 2>&1 &
for n in scaled native; do passes $n > "$out/table-$n.txt" 2>&1 & done
wait
cat "$out/report.txt" "$out/scaled.txt" "$out/native.txt" "$out/table-scaled.txt" "$out/table-native.txt"
echo "raw files: $out"
