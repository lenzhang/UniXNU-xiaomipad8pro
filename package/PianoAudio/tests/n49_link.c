// SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent
#define main link_suite_main
#include <dsplink_host.c>
#undef main

static void generations(void);
int main(void)
{
    AudioLink link;
    uint8_t q[GPR_HEADER_BYTES], a[GPR_MAX_PACKET];
    AdgObservation o = healthy();
    audio_link_init(&link, GPR_PORT_APM, 0, 0u);
    CHECK(audio_link_tick(&link, &o, 0, q));
    audio_link_unsent(&link);
    CHECK(!audio_link_tick(&link, &o, 499, q));
    for (unsigned i = 0; i < 1000; i++) {
        CHECK(audio_link_tick(&link, &o, 500+5500*i, q) == sizeof q);
        CHECK(!audio_link_tick(&link, &o, 500+5500*i+4999, q) && link.spf.state == SpfWaiting);
        CHECK(!audio_link_tick(&link, &o, 500+5500*i+5000, q));
        CHECK(link.spf.state == SpfIdle);
    }
    CHECK(audio_link_tick(&link, &o, 5500500, q));
    audio_link_receive(&link, a, apm_answer(q, a, 1, 0), 5500501);
    CHECK(link.state == AlReady);
    generations();
    printf("SPF: PASS (%u checks)\n", checks);
}

static void generations(void)
{
    AudioLink l;
    AdgObservation o = healthy();
    audio_link_init(&l, GPR_PORT_APM, 0, 0u);
    o.fatal_reports = 3;
    uint32_t channel = 0;
    CHECK(!audio_link_observe(&l, channel, &o));
    channel = audio_channel_state(channel, 1);
    CHECK(audio_link_observe(&l, channel, &o) == AudioLinkBack);
    channel = audio_channel_state(audio_channel_state(channel, 0), 1);
    CHECK(audio_link_observe(&l, channel, &o) == (AudioLinkLost | AudioLinkBack));
    o.fatal_reports++;
    CHECK(audio_link_observe(&l, channel, &o) == AudioLinkLost);
    CHECK(!audio_link_observe(&l, channel, &o) && !l.online);
    channel = audio_channel_state(channel, 0);
    CHECK(!audio_link_observe(&l, channel, &o));
    o.fatal = 1;
    channel = audio_channel_state(channel, 1);
    CHECK(!audio_link_observe(&l, channel, &o) && !l.online);
    o.fatal = 0;
    o.crash = "last fatal";
    CHECK(audio_link_observe(&l, channel, &o) == AudioLinkBack && !o.crash);

    // Another GLINK service or a charger restart during the SPF exchange
    // cannot consume the only chance to come online.
    uint8_t q[GPR_HEADER_BYTES];
    // A DSP that restarted is a new session: the charger's first configuration is waited for again (W-667).
    o.quiet = 1;
    CHECK(!audio_link_tick(&l, &o, 0, q) && l.guard.state == AdgWait && l.state == AlWaiting);
    o.quiet = 0;
    CHECK(audio_link_tick(&l, &o, 0, q));
    ++o.link_generation;
    ++o.charger_generation;
    o.charger_pd = 0;
    CHECK(!audio_link_observe(&l, channel, &o));
    CHECK(!audio_link_tick(&l, &o, 1, q) && l.guard.state == AdgRun);
    o.quiet = 0;
    o.charger_pd = ADG_CHARGER_UP;
    CHECK(!audio_link_observe(&l, channel, &o));
    CHECK(!audio_link_tick(&l, &o, 2, q) && l.guard.state == AdgRun);
    AudioInbox inbox;
    audio_inbox_init(&inbox);
    uint8_t b = 7;
    for (unsigned i = 0; i <= AUDIO_INBOX_SLOTS; ++i)
        CHECK((audio_inbox_put_at(&inbox, &b, 1, i+10) == 0) == (i < AUDIO_INBOX_SLOTS));
    CHECK(inbox.dropped == 1 && l.online);
    uint64_t rx;
    CHECK(audio_inbox_get_at(&inbox, &b, 1, &rx) == 1 && rx == 10);
    CHECK(!audio_inbox_put_at(&inbox, &b, 1, 999));
    for (unsigned i = 1; i <= AUDIO_INBOX_SLOTS; ++i) {
        CHECK(audio_inbox_get_at(&inbox, &b, 1, &rx) == 1);
        CHECK(rx == (i < AUDIO_INBOX_SLOTS ? i + 10 : 999));
    }
}
