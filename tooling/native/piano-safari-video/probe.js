// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// In the page that plays: every quarter of a second the clock of each video and the pictures it showed, and the player's events.
// No address, title or text of the page is written down. safari-video.sh puts it in; window.pianoProbe.text() is the record.
(() => {
  const lines = [`probe 1 at=${Date.now()} visibility=${document.visibilityState}`], videos = new Map(), began = Date.now();
  const write = line => { if (lines.length < 40000) lines.push(`${Date.now() - began} ${line}`); };
  const number = value => Number.isFinite(value) ? value.toFixed(3) : "-";
  const ahead = video => {
    for (let i = 0; i < video.buffered.length; i++)
      if (video.buffered.start(i) <= video.currentTime + 0.1 && video.buffered.end(i) >= video.currentTime) return video.buffered.end(i) - video.currentTime;
    return 0;
  };
  const state = video => {
    const entry = videos.get(video), quality = video.getVideoPlaybackQuality?.() ?? {};
    return `v=${entry.id} t=${number(video.currentTime)} shown=${entry.shown} total=${quality.totalVideoFrames ?? "-"} dropped=${quality.droppedVideoFrames ?? "-"}` +
      ` ready=${video.readyState} net=${video.networkState} ahead=${number(ahead(video))} paused=${+video.paused} seeking=${+video.seeking}` +
      ` muted=${+video.muted} loop=${+video.loop} size=${video.videoWidth}x${video.videoHeight} length=${number(video.duration)}`;
  };
  const meet = video => {
    const entry = { id: videos.size + 1, shown: 0, last: "" };
    videos.set(video, entry);
    for (const name of ["loadstart", "emptied", "waiting", "stalled", "seeking", "seeked", "playing", "pause", "ended", "error"])
      video.addEventListener(name, () => write(`event ${name} ${state(video)}${name === "error" ? ` code=${video.error?.code ?? 0}` : ""}`), true);
    const shown = () => { entry.shown++; video.requestVideoFrameCallback(shown); };
    video.requestVideoFrameCallback?.(shown);
    write(`event met ${state(video)}`);
  };
  const look = () => {
    for (const video of document.querySelectorAll("video")) if (!videos.has(video)) meet(video);
    for (const [video, entry] of videos) {
      const now = state(video);
      if (now !== entry.last) write(`state ${now}`);      // a player that waits for its turn writes nothing
      entry.last = now;
    }
  };
  document.addEventListener("visibilitychange", () => write(`event visibility ${document.visibilityState}`));
  clearInterval(window.pianoProbe?.timer);
  look();
  window.pianoProbe = { timer: setInterval(look, 250), text: () => {
    for (const video of videos.keys()) write(`state ${state(video)}`);      // also of one that stands still to the end
    return lines.join("\n") + "\n";
  } };
  return "piano probe runs";
})();
