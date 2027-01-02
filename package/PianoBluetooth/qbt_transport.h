/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QBT_TRANSPORT_H
#define QBT_TRANSPORT_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
struct qbt_transport_ops {
    void *context;
    void (*wake)(void *);
    /* With the tty lock dropped: queue startup, or stop the UART and return its teardown result. */
    int (*power)(void *, bool);
};
extern volatile uint32_t qbt_transport_activity[4];
extern bool qbt_bt_trace_enabled;
extern bool qbt_bt_wait_baseline;
/* piano-bt-scotypes (HciH4.h H4ScoTypesPatcher): the packet types sent in the host's legacy Setup/Accept Synchronous Connection
 * instead of its own (0 = unchanged); the boot argument sets it, root may change it through machdep.piano_bt_scotypes (next call). */
extern volatile uint32_t qbt_bt_scotypes;
/* piano-bt-wbs (HciH4.h H4Wbs): 1 arms the wideband lane's detection — mSBC links (air coding transparent 0x03) and
 * H2-framed 60-byte SCO rx packets counted for the piano-bt-h4-wbs property; 0 off (the default). No byte of either
 * direction depends on it. The boot argument sets it; root may change it through machdep.piano_bt_wbs at run time. */
extern volatile uint32_t qbt_bt_wbs;
/* piano-bt-nvm-bid (docs/drivers/bluetooth.md, "Board NVM"): the board NVM loaded when the controller reports board id 0x0000/0xffff;
 * 0 loads the generic .bin. The boot argument sets it (default 0x2e); root may change it through machdep.piano_bt_nvm_bid, which applies
 * at the next climb of the ladder (a wake from sleep, or a reopen of the serial device by bluetoothd). */
extern volatile uint32_t qbt_bt_nvm_bid;
/* piano-bt-poll-backoff (PianoPollBackoff.h): the longest interval (ms) an idle worker may poll at; 0 keeps the fixed 1 ms. The boot
 * argument sets it; root may change it through machdep.piano_bt_poll_backoff, read at the worker's next turn. */
extern volatile uint32_t qbt_bt_poll_backoff;
/* The worker's poll counters (current interval, wake-ups a second, transitions), published about once a second: read-only
 * machdep.piano_bt_poll_state. */
void qbt_transport_set_poll_state(const char *line);
/* Where a headset's sound got lost (BtAudioWatch.h): read-only machdep.piano_bt_audio_link. */
#define QBT_AUDIO_LINK_LINE 800   /* BtAudioWatch::kLine */
void qbt_transport_set_audio_link(const char *line);
/* The LE links' intervals and what changed them (BtLinkWatch.h): read-only machdep.piano_bt_links. */
#define QBT_LINKS_LINE 1800   /* BtLinkWatch::kLine */
void qbt_transport_set_links(const char *line);
/* The last park of the controller (BtSleep.h formatPark): machdep.piano_bt_park_test. Root writes 1 there: the worker takes the request
 * and parks and resumes the controller once without a system sleep. 2: it cuts the power, as after a sleep without an answer. */
#define QBT_PARK_LINE 320
void qbt_transport_set_park(const char *line);
unsigned qbt_transport_take_park_test(void);   /* 0, 1 or 2 */
/* The NVM the last climb loaded (name, size, FNV-1a 32, board id, override): read-only machdep.piano_bt_nvm. */
void qbt_transport_set_nvm(const char *line);
uint64_t qbt_bt_uptime_ms(void);
void qbt_transport_wait_for_baseline(void);
int qbt_transport_init(const struct qbt_transport_ops *);
void qbt_transport_unregister_sysctls(void);
bool qbt_transport_boot_result(int error, const char *firmware, uint32_t baud);
bool qbt_transport_fault(int error, uint32_t baud);
void qbt_transport_fault_finished(void);
void qbt_transport_suspend(bool sleeping, uint32_t baud);
bool qbt_transport_resume(bool *enabled);
bool qbt_transport_request_on(bool restart);
bool qbt_transport_attached(void);
uint32_t qbt_transport_receive(const uint8_t *, uint32_t);
void qbt_transport_tx_done(void);
/* The controller sleeps with its power on and the UART is stopped: the open file waits for it. False without such a file. The next
 * qbt_transport_resume and boot result end the wait; qbt_transport_suspend instead says that the power is cut. */
bool qbt_transport_park(void);
uint32_t qbt_transport_tx_pending(void);
uint32_t qbt_transport_tx_take(uint8_t *, uint32_t);
#ifdef __cplusplus
}
#endif
#endif
