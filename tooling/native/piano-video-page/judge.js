// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Did the picture stand still while the clock of the sound went on? One Judge a step. look() is called every 50 ms and
// picture() for each picture the page is told of (requestVideoFrameCallback).
const PICTURE_LIMIT = 0.5, CLOCK_LIMIT = 1.5;      // seconds; a new file takes up to 0.9 s to start on a Mac
class Judge {
  constructor(name) {
    Object.assign(this, { name, pictures: 0, played: 0, moved: 0, still: 0, worst: 0, worstAt: 0, clockWorst: 0, errors: [], last: null });
  }
  picture() { this.pictures++; this.moved = 0; }
  // A new source, a seek, or a page that was not to be seen: what was before it does not count.
  restart() { this.moved = this.still = 0; this.last = null; }
  look(now, time, { paused = false, seeking = false, seen = true } = {}) {
    if (paused || !seen) return this.restart();
    const last = this.last;
    this.last = { now, time };
    if (!last) return;
    const step = time - last.time;
    if (step === 0 || seeking) {
      this.still += now - last.now;
      this.clockWorst = Math.max(this.clockWorst, this.still);
      return;
    }
    this.still = 0;
    if (step < 0 || step > now - last.now + 0.3) { this.moved = 0; return; }      // a jump, not playing
    this.played += step;
    this.moved += step;
    if (this.moved > this.worst) { this.worst = this.moved; this.worstAt = time; }
  }
  error(text) { this.errors.push(text); }
  verdict() {
    if (this.errors.length) return `ERROR ${this.errors[0]}`;
    if (this.worst >= PICTURE_LIMIT) return `PICTURE STOOD ${this.worst.toFixed(2)} s, sound went on`;
    if (this.clockWorst >= CLOCK_LIMIT) return `ALL STOOD ${this.clockWorst.toFixed(2)} s`;
    if (this.played < 1) return "DID NOT PLAY";
    return "ok";
  }
}
function title(judges, finished) {
  const bad = judges.filter(j => j.verdict() !== "ok");
  if (!finished) return `running, ${judges.length} steps done, ${bad.length} bad`;
  return bad.length ? `FAIL ${bad.length}/${judges.length}: ${bad[0].name}: ${bad[0].verdict()}` : `PASS ${judges.length}/${judges.length}`;
}
