// SPDX-License-Identifier: GPL-2.0-or-later
// Synchronous HAL stand-in for owner fault replays. n49_device.cpp separately
// drives the production device methods against a mapped-memory stand-in.
static unsigned anchors;
static void anchored(void *ctx, uint32_t epoch, uint64_t host)
{
    (void)ctx;
    CHECK(epoch == sh.epoch && host <= w.now_us);
    ++anchors;
}
static uint32_t read_period(void *ctx, uint32_t epoch, int16_t *b, uint32_t n, uint64_t host)
{
    (void)ctx;
    CHECK(anchors && epoch == sh.epoch && host <= w.now_us && n == AUDIO_PERIOD_FRAMES);
    for (uint32_t i = 0; i < n*2; ++i) b[i] = (i & 32) ? 4000 : -4000;
    return n;
}
static void sample_rx(const uint8_t *b, uint32_t n)
{
    live.rx_time = w.now_us;
    audio_live_receive(&live, b, n, now_ms());
}
static void paced_config(AudioLiveConfig *c)
{
    anchors = 0;
    c->output.pull = read_period;
    c->output.ready = anchored;
    c->period_ticks = 10000;
    fixture_receive = sample_rx;
}
static void normal_boot(AudioSessionConfig *c) { c->level = 10; }
