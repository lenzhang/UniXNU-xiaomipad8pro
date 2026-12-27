// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// DebugSession.h's parsers on made-up kernel answers: the TCP list, the process list. Nothing is read from this Mac.
#include "DebugSession.h"
#include <arpa/inet.h>

static int checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static uint8_t gList[8192];
static size_t gSize;
static void begin(void)
{
  const struct xinpgen g = {.xig_len = sizeof g};
  memcpy(gList, &g, gSize = sizeof g);
}
static void end(void)
{
  const struct xinpgen g = {.xig_len = sizeof g};
  memcpy(gList + gSize, &g, sizeof g);
  gSize += sizeof g;
}
static void add(const char *local, int state, uint8_t scope, size_t extra)
{
  struct xtcpcb64 t;
  memset(&t, 0, sizeof t);
  t.xt_len = (uint32_t)(sizeof t + extra);
  t.t_state = state;
  if (strchr(local, ':')) {
    t.xt_inpcb.inp_vflag = INP_IPV6;
    inet_pton(AF_INET6, local, &t.xt_inpcb.inp_dependladdr.inp6_local);
    t.xt_inpcb.inp_dependladdr.inp6_local.s6_addr[3] = scope;
  } else {
    t.xt_inpcb.inp_vflag = INP_IPV4;
    inet_pton(AF_INET, local, &t.xt_inpcb.inp_dependladdr.inp46_local.ia46_addr4);
  }
  memcpy(gList + gSize, &t, sizeof t);
  memset(gList + gSize + sizeof t, 0xee, extra);
  gSize += t.xt_len;
}
static int used(dev_t tty, time_t *when)
{
  if (tty == 9) return -1;
  *when = 1000 - (time_t)tty;
  return 0;
}

int main(void)
{
  uint8_t four[4], six[16];
  inet_pton(AF_INET, "169.254.80.2", four);
  inet_pton(AF_INET6, "fe80::50:49ff:fe41:4e02", six);
  six[3] = 7;   // getifaddrs leaves the scope in the address
  const struct ka_address link[] = {ka_address_of(AF_INET, four), ka_address_of(AF_INET6, six)};

  begin();
  end();
  CHECK(ka_connections(gList, gSize, link, 2) == 0);
  begin();
  add("169.254.80.2", TCPS_ESTABLISHED, 0, 0);               // ssh over the cable
  add("192.0.2.5", TCPS_ESTABLISHED, 0, 0);                // Wi-Fi: not the link
  add("169.254.80.2", TCPS_LISTEN, 0, 0);
  add("169.254.80.2", TCPS_TIME_WAIT, 0, 0);
  add("fe80::50:49ff:fe41:4e02", TCPS_ESTABLISHED, 5, 0);    // another scope number, the same address
  add("fe80::1", TCPS_ESTABLISHED, 5, 0);
  add("169.254.80.2", TCPS_ESTABLISHED, 0, 64);              // a longer record of a later macOS
  end();
  CHECK(ka_connections(gList, gSize, link, 2) == 3);
  CHECK(ka_connections(gList, gSize, link, 1) == 2);
  CHECK(ka_connections(gList, gSize - sizeof(struct xinpgen), link, 2) == 3);   // no trailer
  CHECK(ka_connections(gList, sizeof(struct xinpgen) + 100, link, 2) == -1);    // cut inside a record
  CHECK(ka_connections(gList, 3, link, 2) == -1 && ka_connections(gList, 0, link, 2) == -1);
  memset(gList + sizeof(struct xinpgen), 0, 4);                                 // a record of length 0
  CHECK(ka_connections(gList, gSize, link, 2) == -1);

  struct kinfo_proc p[5];
  memset(p, 0, sizeof p);
  strcpy(p[0].kp_proc.p_comm, "zsh");
  p[0].kp_eproc.e_ppid = 50, p[0].kp_eproc.e_tdev = 300;     // the console's shell, used 300 s ago
  strcpy(p[1].kp_proc.p_comm, "pianousb-shell");
  p[1].kp_proc.p_pid = 50, p[1].kp_eproc.e_tdev = NODEV;
  strcpy(p[2].kp_proc.p_comm, "zsh");
  p[2].kp_eproc.e_ppid = 60, p[2].kp_eproc.e_tdev = 1;       // Terminal's shell: the user's own idle time counts for that
  p[3].kp_eproc.e_ppid = 50, p[3].kp_eproc.e_tdev = 9;       // its terminal cannot be read
  p[4].kp_eproc.e_ppid = 50, p[4].kp_eproc.e_tdev = NODEV;
  CHECK(ka_console_idle(p, 5, 1000, used) == 300);
  CHECK(ka_console_idle(p, 5, 100, used) == 0);              // the clock was set back
  CHECK(ka_console_idle(p, 1, 1000, used) == UINT64_MAX);

  struct ka_session s = {0};
  struct ka_signs v = {0, 0, UINT32_MAX - 2, UINT64_MAX};
  CHECK(ka_session_step(&s, 1, &v, 100));
  v.unicast += 20;                                           // the interface's counter wraps
  CHECK(ka_session_step(&s, 1, &v, 1800) && s.seen == 1800);
  v.console_idle = 5000;                                     // used before the cable came: no sign
  CHECK(!ka_session_step(&s, 1, &v, 3700) && !ka_session_step(&s, 0, &v, 3701) && ka_session_step(&s, 1, &v, 3702));
  for (uint64_t t = 3702; t < 5600; ++t) {                   // evaluations closer than the window: 1 packet a second is 10 a window
    ++v.unicast;
    ka_session_step(&s, 1, &v, t);
  }
  CHECK(ka_session_step(&s, 1, &v, 5600));

  printf("%d of %d checks passed\n", checks - failures, checks);
  return failures != 0;
}
