// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of the GPR packet codec and the audio framework readiness query (PianoGpr.c; UniXNU-sheng package/tests/gpr_host.c, only the include renamed).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../AudioMicNs.h"
#include "../PianoGpr.h"

static unsigned checks;
#define CHECK(x) do {if (!(x)) {fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1);} ++checks;} while (0)
static uint32_t le32(const uint8_t *p) {return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;}

/* What the DSP would send back to our query. */
static uint32_t reply(uint8_t *out, const uint8_t *query, uint32_t opcode, const uint32_t *words, unsigned n)
{
    GprPacket q, p;
    CHECK(gpr_decode(query, GPR_HEADER_BYTES, &q) == GprOk);
    memset(&p, 0, sizeof p);
    p.dst_domain = q.src_domain; p.src_domain = q.dst_domain; p.src_port = q.dst_port; p.dst_port = q.src_port; p.token = q.token;
    p.opcode = opcode;
    return gpr_encode(out, GPR_MAX_PACKET, &p, words, 4 * n);
}

static void hex(const uint8_t *body, uint32_t bytes)
{
    for (uint32_t i = 0; i < bytes; ++i) printf("%02x", body[i]);
}

static void transaction(const uint8_t *body, uint32_t bytes, const uint8_t *staged, uint32_t staged_bytes)
{
    GprPacket pkt;
    CHECK(bytes && gpr_decode(body, bytes, &pkt) == GprOk);
    if (pkt.token != 1) puts(",");
    printf("{\"packet_hex\":\"");
    hex(body, bytes);
    if (staged_bytes) {
        printf("\",\"oob_hex\":\"");
        hex(staged, staged_bytes);
    }
    printf("\",\"ack\":{\"token\":%u,\"opcode\":%u,\"status\":0", pkt.token, pkt.opcode);
    if (pkt.opcode == GPR_OP_APM_GET_SPF_STATE) printf(",\"state\":1");
    if (pkt.opcode == AR_OP_MEM_MAP) printf(",\"map_handle\":5");
    printf("}}");
}

/* A fake host transcript from the production builders, with no vendor data.
 * The 36-bit window is synthetic. Its high word selects the bypass stream. */
static void graph_fixture(void)
{
    uint8_t pkt[GPR_MAX_PACKET], staged[8192];
    unsigned t = 2;
    const uint32_t apm = AR_PORT_APM, data = AR_PORT_DATA, cap = sizeof pkt;
    const uint64_t base = UINT64_C(0x190000000);
    const ArFormat device = {48000, 32, 4}, stereo = {48000, 16, 2}, quad = {48000, 16, 4};
    ArTdm tdm;
    ar_piano_tdm(&tdm);
    GprSpfProbe probe;
    gpr_spf_init(&probe, apm, 1);
    puts("{\"dma_windows\":[[2415919104,1,524288]],\"transactions\":[");
    transaction(pkt, gpr_spf_next(&probe, pkt), NULL, 0);
#define SEND(builder) transaction(pkt, (builder), NULL, 0)
#define CONTROL(op, sg) SEND(ar_graph_command(pkt, cap, apm, t++, (op), (sg)))
#define OOB(op, bytes) transaction(pkt, spk_oob(pkt, cap, apm, t++, (op), base + 0x70000, 5, (bytes)), staged, (bytes))
    SEND(ar_prm_clock(pkt, cap, AR_PORT_PRM, t++, AR_CLK_SEC_TDM_IBIT, AR_TDM_BIT_CLOCK));
    SEND(ar_map(pkt, cap, apm, t++, base, 0x80000));
    SEND(ar_open_speaker_device(pkt, cap, apm, t++));
    SEND(ar_config_speaker_logger(pkt, cap, apm, t++));
    SEND(ar_config_speaker_mfc(pkt, cap, apm, t++, &device));
    SEND(ar_config_speaker_tdm(pkt, cap, apm, t++, &tdm, &device));
    SEND(ar_open_playback_stream(pkt, cap, apm, t++));
    SEND(ar_config_playback_shmem(pkt, cap, apm, t++, &quad));
    SEND(ar_config_playback_stream(pkt, cap, apm, t++, &quad));
    SEND(ar_config_playback_logger(pkt, cap, apm, t++));
    CONTROL(AR_OP_GRAPH_PREPARE, AR_SG_SPEAKER);
    CONTROL(AR_OP_GRAPH_PREPARE, AR_SG_PLAY);
    CONTROL(AR_OP_GRAPH_START, AR_SG_SPEAKER);
    CONTROL(AR_OP_GRAPH_START, AR_SG_PLAY);
    SEND(ar_write(pkt, cap, data, t++, base + 0x20000, 5, 3840));
    CONTROL(AR_OP_GRAPH_STOP, AR_SG_PLAY);
    CONTROL(AR_OP_GRAPH_STOP, AR_SG_SPEAKER);
    CONTROL(AR_OP_GRAPH_CLOSE, AR_SG_PLAY);
    CONTROL(AR_OP_GRAPH_CLOSE, AR_SG_SPEAKER);
    SEND(ar_prm_clock(pkt, cap, AR_PORT_PRM, t++, AR_CLK_SEC_TDM_IBIT, 0));
    SEND(ar_prm_vote(pkt, cap, AR_PORT_PRM, t++, AR_HW_MACRO, 1));
    SEND(ar_open_mic_device(pkt, cap, apm, t++));
    SEND(ar_config_mic_device_intf(pkt, cap, apm, t++, &quad, 0xf, AR_LPAIF_RXTX));
    SEND(ar_config_mic_logger(pkt, cap, apm, t++));
    SEND(ar_open_capture_stream(pkt, cap, apm, t++));
    SEND(ar_config_capture_stream(pkt, cap, apm, t++, &quad));
    SEND(ar_config_capture_logger(pkt, cap, apm, t++));
    CONTROL(AR_OP_GRAPH_PREPARE, AR_SG_MIC);
    CONTROL(AR_OP_GRAPH_PREPARE, AR_SG_CAPTURE);
    CONTROL(AR_OP_GRAPH_START, AR_SG_MIC);
    CONTROL(AR_OP_GRAPH_START, AR_SG_CAPTURE);
    SEND(ar_read(pkt, cap, data, t++, base + 0x10000, 5, 3840));
    CONTROL(AR_OP_GRAPH_STOP, AR_SG_CAPTURE);
    CONTROL(AR_OP_GRAPH_STOP, AR_SG_MIC);
    CONTROL(AR_OP_GRAPH_CLOSE, AR_SG_CAPTURE);
    CONTROL(AR_OP_GRAPH_CLOSE, AR_SG_MIC);
    SEND(ar_prm_vote(pkt, cap, AR_PORT_PRM, t++, AR_HW_MACRO, 0));
    uint32_t bytes = spk_open_payload(staged, sizeof staged, 0);
    OOB(AR_OP_GRAPH_OPEN, bytes);
    SEND(spk_endpoint_config(pkt, cap, apm, t++, 0, &tdm, &device));
    static const uint8_t synthetic_calibration[6180] = {0};
    bytes = spk_param_block(staged, sizeof staged, SPK_IID_SP_RX, 0x10001fb0u,
                            synthetic_calibration, sizeof synthetic_calibration);
    OOB(AR_OP_SET_CFG, bytes);
    bytes = spk_open_payload(staged, sizeof staged, 1);
    OOB(AR_OP_GRAPH_OPEN, bytes);
    SEND(spk_endpoint_config(pkt, cap, apm, t++, 1, &tdm, &device));
    bytes = spk_mip_open_payload(staged, sizeof staged, 1);
    OOB(AR_OP_GRAPH_OPEN, bytes);
    SEND(ar_open_playback_stream_to_port(pkt, cap, apm, t++, SPK_IID_MIP_SYNC, SPK_MIP_STREAM_PORT));
    SEND(spk_vbat(pkt, cap, apm, t++, 3700000));
    spk_live_stage(staged);
    OOB(AR_OP_GET_CFG, SPK_LIVE_SLOT);
    CONTROL(AR_OP_GRAPH_CLOSE, AR_SG_PLAY);
    CONTROL(AR_OP_GRAPH_CLOSE, SPK_SG_MIP);
    CONTROL(AR_OP_GRAPH_CLOSE, SPK_SG_VI);
    CONTROL(AR_OP_GRAPH_CLOSE, SPK_SG_DEV);
    SEND(ar_open_mic_device(pkt, cap, apm, t++));
    bytes = mic_ns_open_payload(staged, sizeof staged);
    OOB(AR_OP_GRAPH_OPEN, bytes);
    SEND(ar_open_capture_stream_from(pkt, cap, apm, t++, MIC_NS_IID_SPLIT));
    SEND(ar_config_capture_stream(pkt, cap, apm, t++, &stereo));
    CONTROL(AR_OP_GRAPH_CLOSE, AR_SG_CAPTURE);
    CONTROL(AR_OP_GRAPH_CLOSE, MIC_NS_SG);
    CONTROL(AR_OP_GRAPH_CLOSE, AR_SG_MIC);
    SEND(ar_unmap(pkt, cap, apm, t++, 5));
#undef OOB
#undef CONTROL
#undef SEND
    puts("]}");
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--fixture")) {graph_fixture(); return 0;}
    CHECK(argc == 1);
    uint8_t buffer[GPR_MAX_PACKET], query[GPR_HEADER_BYTES], answer[GPR_MAX_PACKET];
    GprPacket p, d;

    /* Exact header bytes. */
    memset(&p, 0, sizeof p);
    p.dst_domain = GPR_DOMAIN_ADSP; p.src_domain = GPR_DOMAIN_APPS; p.src_port = 1; p.dst_port = 1; p.token = 0x1234; p.opcode = GPR_OP_APM_GET_SPF_STATE;
    const uint8_t expected[24] = {0x60, 0x18, 0, 0, 0x02, 0x03, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0x34, 0x12, 0, 0, 0x21, 0x10, 0x00, 0x01};
    CHECK(gpr_encode(buffer, sizeof buffer, &p, NULL, 0) == 24 && !memcmp(buffer, expected, 24));
    /* With a payload; round trip. */
    const uint32_t words[3] = {7, 8, 9};
    CHECK(gpr_encode(buffer, sizeof buffer, &p, words, 12) == 36 && le32(buffer) == (0x60u | 36u << 8));
    CHECK(gpr_decode(buffer, 36, &d) == GprOk && d.size == 36 && d.header_bytes == 24 && d.payload_bytes == 12 && le32(d.payload + 8) == 9);
    CHECK(d.dst_domain == 2 && d.src_domain == 3 && d.src_port == 1 && d.dst_port == 1 && d.token == 0x1234 && d.opcode == GPR_OP_APM_GET_SPF_STATE);
    /* A received buffer can be longer than the packet (intent size). */
    CHECK(gpr_decode(buffer, 512, &d) == GprOk && d.payload_bytes == 12);
    /* Limits and malformed packets. */
    CHECK(gpr_encode(buffer, 35, &p, words, 12) == 0 && gpr_encode(buffer, sizeof buffer, &p, NULL, 4) == 0);
    CHECK(gpr_encode(buffer, sizeof buffer, &p, buffer, GPR_MAX_PACKET - 23) == 0);
    gpr_encode(buffer, sizeof buffer, &p, words, 12);
    CHECK(gpr_decode(buffer, 23, &d) == GprShort && gpr_decode(buffer, 35, &d) == GprBadSize);
    buffer[0] = 0x61; CHECK(gpr_decode(buffer, 36, &d) == GprBadVersion);
    buffer[0] = 0x50; CHECK(gpr_decode(buffer, 36, &d) == GprBadHeader);
    buffer[0] = 0x70; CHECK(gpr_decode(buffer, 36, &d) == GprOk && d.header_bytes == 28 && d.payload_bytes == 8 && le32(d.payload) == 8);
    buffer[0] = 0x60; buffer[1] = 0x10; CHECK(gpr_decode(buffer, 36, &d) == GprBadSize);  /* size 16 < header */
    /* Basic result. */
    uint32_t op = 0, status = 0;
    const uint32_t basic[2] = {GPR_OP_APM_GET_SPF_STATE, 0x0b};
    memset(&p, 0, sizeof p); p.opcode = GPR_OP_BASIC_RESULT;
    gpr_encode(buffer, sizeof buffer, &p, basic, 8);
    CHECK(gpr_decode(buffer, 32, &d) == GprOk && gpr_basic_result(&d, &op, &status) == 0 && op == GPR_OP_APM_GET_SPF_STATE && status == 0x0b);
    gpr_encode(buffer, sizeof buffer, &p, basic, 4);
    CHECK(gpr_decode(buffer, 28, &d) == GprOk && gpr_basic_result(&d, &op, &status) == -1);

    /* The readiness query: not ready twice, then ready. */
    GprSpfProbe s;
    gpr_spf_init(&s, GPR_PORT_APM, 5);
    CHECK(gpr_spf_next(&s, query) == 24 && le32(query + 20) == GPR_OP_APM_GET_SPF_STATE && le32(query + 16) == 1 && s.state == SpfWaiting);
    CHECK(gpr_spf_next(&s, query) == 0);   /* one in flight */
    uint32_t zero = 0, one = 1;
    uint32_t n = reply(answer, query, GPR_OP_APM_SPF_STATE, &zero, 1);
    CHECK(gpr_spf_receive(&s, answer, n) == SpfNotReady && s.state == SpfIdle && s.last_status == 0);
    CHECK(gpr_spf_receive(&s, answer, n) == SpfIgnored);   /* repeated answer: nothing in flight */
    CHECK(gpr_spf_next(&s, query) == 24 && le32(query + 16) == 2);
    /* A late answer to the first query (old token), another port's packet and a broken one are ignored. */
    uint8_t stale[GPR_MAX_PACKET];
    memcpy(stale, answer, n);
    CHECK(gpr_spf_receive(&s, stale, n) == SpfIgnored);
    n = reply(answer, query, GPR_OP_APM_SPF_STATE, &one, 1);
    answer[12] = 9;
    CHECK(gpr_spf_receive(&s, answer, n) == SpfIgnored);
    answer[12] = 1;
    CHECK(gpr_spf_receive(&s, answer, 10) == SpfIgnored && s.ignored == 4);
    /* A timeout lets the owner ask again. */
    CHECK(gpr_spf_timeout(&s) == SpfIgnored && s.timeouts == 1 && s.state == SpfIdle);
    CHECK(gpr_spf_next(&s, query) == 24 && le32(query + 16) == 3);
    /* The APM refuses the query: an error, and asking again is allowed. */
    n = reply(answer, query, GPR_OP_BASIC_RESULT, basic, 2);
    CHECK(gpr_spf_receive(&s, answer, n) == SpfError && s.errors == 1 && s.last_status == 0x0b && s.state == SpfIdle);
    CHECK(gpr_spf_next(&s, query) == 24);
    n = reply(answer, query, GPR_OP_APM_SPF_STATE, &one, 1);
    CHECK(gpr_spf_receive(&s, answer, n) == SpfIsReady && s.state == SpfReady && s.answers == 2);
    CHECK(gpr_spf_next(&s, query) == 0 && gpr_spf_timeout(&s) == SpfIgnored);

    /* Out of tries: the last "not ready" or timeout gives up. */
    gpr_spf_init(&s, 2, 2);
    CHECK(gpr_spf_next(&s, query) == 24 && le32(query + 8) == 2);
    CHECK(gpr_spf_timeout(&s) == SpfIgnored && gpr_spf_next(&s, query) == 24);
    CHECK(gpr_spf_timeout(&s) == SpfDone && s.state == SpfGaveUp && gpr_spf_next(&s, query) == 0);
    gpr_spf_init(&s, 1, 1);
    gpr_spf_next(&s, query);
    n = reply(answer, query, GPR_OP_APM_SPF_STATE, &zero, 1);
    CHECK(gpr_spf_receive(&s, answer, n) == SpfDone && s.state == SpfGaveUp);
    printf("PASS GPR: %u checks\n", checks);
    return 0;
}
