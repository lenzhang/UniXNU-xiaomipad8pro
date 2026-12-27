// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// piano-keepawake's debug session: is somebody working over the USB link, or is the tablet only plugged into a Mac (whose NCM driver
// brings the link up by itself)? Three signs of use, read only while the link is up on external power:
//   - an established TCP connection on the link's own addresses (ssh, also one that waits silently)
//   - unicast packets in on the link's interface, at least KA_TRAFFIC_MIN within a check period (a command shorter than the period)
//   - the USB console: input or output on the terminal of pianousb-shell's shell
// A sign counts for KA_SESSION_LINGER_S after it was last seen, so the pauses between commands never let the tablet sleep, and so does
// the moment the cable or the power comes. A sign that cannot be read counts as seen: a session is never lost to a failed read.
#ifndef PIANO_KEEPAWAKE_DEBUG_SESSION_H
#define PIANO_KEEPAWAKE_DEBUG_SESSION_H
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_var.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socketvar.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <netinet/in_pcb.h>
#include <netinet/tcp.h>
#include <netinet/tcp_fsm.h>
#include <netinet/tcp_var.h>
#include <time.h>

enum { KA_SESSION_LINGER_S = 1800, KA_TRAFFIC_MIN = 8, KA_TRAFFIC_WINDOW_S = 10, KA_LINK_ADDRESSES = 8 };

struct ka_signs {
  int unreadable;          // one of the reads failed
  int connections;         // established TCP connections on the link
  uint32_t unicast;        // the interface's count of unicast packets received (it wraps)
  uint64_t console_idle;   // seconds since the USB console's terminal was used; UINT64_MAX: no console
};

struct ka_session {
  int on;                    // the link is up on external power
  uint64_t seen;             // when a sign was last seen
  uint64_t window;           // the traffic count's start
  uint32_t unicast;
};

// One evaluation at NOW (seconds, running on while asleep). USABLE: link up and external power; S is not read otherwise. Returns whether
// a session is active.
static inline int ka_session_step(struct ka_session *t, int usable, const struct ka_signs *s, uint64_t now)
{
  if (!usable) {
    t->on = 0;
    return 0;
  }
  if (!t->on) {
    *t = (struct ka_session){1, now, now, s->unicast};
    return 1;
  }
  const uint32_t packets = s->unicast - t->unicast;
  if (s->unreadable || s->connections > 0 || packets >= KA_TRAFFIC_MIN) t->seen = now;
  else if (s->console_idle < now && now - s->console_idle > t->seen) t->seen = now - s->console_idle;
  if (packets >= KA_TRAFFIC_MIN || now - t->window >= KA_TRAFFIC_WINDOW_S) {
    t->window = now;
    t->unicast = s->unicast;
  }
  return now - t->seen < KA_SESSION_LINGER_S;
}

struct ka_address {
  int family;   // AF_INET or AF_INET6
  uint8_t bytes[16];
};

static inline struct ka_address ka_address_of(int family, const void *bytes)
{
  struct ka_address a = {family, {0}};
  memcpy(a.bytes, bytes, family == AF_INET ? 4 : 16);
  if (family == AF_INET6 && a.bytes[0] == 0xfe && (a.bytes[1] & 0xc0) == 0x80) a.bytes[2] = a.bytes[3] = 0;   // the kernel's embedded scope
  return a;
}

// Established connections in the net.inet.tcp.pcblist64 answer BUF whose local address is one of ADDRESSES; -1 when it does not parse.
static inline int ka_connections(const uint8_t *buf, size_t size, const struct ka_address *addresses, unsigned count)
{
  struct xinpgen head;
  if (size < sizeof head) return -1;
  memcpy(&head, buf, sizeof head);
  if (head.xig_len < sizeof head || head.xig_len > size) return -1;
  int n = 0;
  for (size_t at = head.xig_len; size - at >= sizeof(uint32_t);) {
    uint32_t length;
    memcpy(&length, buf + at, sizeof length);
    if (length == head.xig_len) break;   // the trailer, a second xinpgen
    if (length < sizeof(struct xtcpcb64) || length > size - at) return -1;
    struct xtcpcb64 t;
    memcpy(&t, buf + at, sizeof t);
    at += length;
    if (t.t_state != TCPS_ESTABLISHED) continue;
    const int v4 = (t.xt_inpcb.inp_vflag & INP_IPV4) != 0;
    const struct ka_address local = v4 ? ka_address_of(AF_INET, &t.xt_inpcb.inp_dependladdr.inp46_local.ia46_addr4)
                                       : ka_address_of(AF_INET6, &t.xt_inpcb.inp_dependladdr.inp6_local);
    for (unsigned i = 0; i < count; ++i)
      if (addresses[i].family == local.family && !memcmp(addresses[i].bytes, local.bytes, sizeof local.bytes)) {
        ++n;
        break;
      }
  }
  return n;
}

// A sysctl whose answer changes size between two calls; NULL when it cannot be read. The caller frees it.
static inline void *ka_sysctl(int *mib, unsigned levels, size_t *size)
{
  for (int tries = 0; tries < 4; ++tries) {
    size_t n = 0;
    if (sysctl(mib, levels, NULL, &n, NULL, 0)) return NULL;
    n += n / 8 + 4096;
    void *buf = malloc(n);
    if (!buf) return NULL;
    if (!sysctl(mib, levels, buf, &n, NULL, 0)) {
      *size = n;
      return buf;
    }
    free(buf);
  }
  return NULL;
}

// Seconds since the terminal of a child of pianousb-shell was read or written; UINT64_MAX without one. PROCS: KERN_PROC_ALL's answer.
static inline uint64_t ka_console_idle(const struct kinfo_proc *procs, size_t count, time_t now, int (*used)(dev_t tty, time_t *when))
{
  uint64_t idle = UINT64_MAX;
  for (size_t i = 0; i < count; ++i) {
    if (strcmp(procs[i].kp_proc.p_comm, "pianousb-shell")) continue;
    for (size_t j = 0; j < count; ++j) {
      time_t when;
      if (procs[j].kp_eproc.e_ppid != procs[i].kp_proc.p_pid || procs[j].kp_eproc.e_tdev == NODEV || used(procs[j].kp_eproc.e_tdev, &when))
        continue;
      const uint64_t s = when < now ? (uint64_t)(now - when) : 0;
      if (s < idle) idle = s;
    }
  }
  return idle;
}

static inline int ka_tty_used(dev_t tty, time_t *when)
{
  char name[64], path[80];
  struct stat st;
  if (!devname_r(tty, S_IFCHR, name, sizeof name)) return -1;
  snprintf(path, sizeof path, "/dev/%s", name);
  if (stat(path, &st)) return -1;
  *when = st.st_atime > st.st_mtime ? st.st_atime : st.st_mtime;
  return 0;
}

// The signs on interface BSD ("" while the link has no name yet: nothing can have used it).
static inline struct ka_signs ka_signs_read(const char *bsd)
{
  struct ka_signs s = {0, 0, 0, UINT64_MAX};
  struct ka_address addresses[KA_LINK_ADDRESSES];
  unsigned count = 0;
  struct ifaddrs *all = NULL;
  if (*bsd && getifaddrs(&all)) s.unreadable = 1;
  for (const struct ifaddrs *i = all; i; i = i->ifa_next) {
    if (!i->ifa_addr || strcmp(i->ifa_name, bsd)) continue;
    if (i->ifa_addr->sa_family == AF_LINK && i->ifa_data) {
      const struct if_data *d = i->ifa_data;
      s.unicast = d->ifi_ipackets - d->ifi_imcasts;
    } else if (count < KA_LINK_ADDRESSES && i->ifa_addr->sa_family == AF_INET) {
      addresses[count++] = ka_address_of(AF_INET, &((const struct sockaddr_in *)(const void *)i->ifa_addr)->sin_addr);
    } else if (count < KA_LINK_ADDRESSES && i->ifa_addr->sa_family == AF_INET6) {
      addresses[count++] = ka_address_of(AF_INET6, &((const struct sockaddr_in6 *)(const void *)i->ifa_addr)->sin6_addr);
    }
  }
  if (all) freeifaddrs(all);
  if (count) {
    int mib[CTL_MAXNAME];
    size_t levels = CTL_MAXNAME, size = 0;
    void *buf = sysctlnametomib("net.inet.tcp.pcblist64", mib, &levels) ? NULL : ka_sysctl(mib, (unsigned)levels, &size);
    s.connections = buf ? ka_connections(buf, size, addresses, count) : -1;
    if (s.connections < 0) s.unreadable = 1;
    free(buf);
  }
  int procs[] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL};
  size_t size = 0;
  struct kinfo_proc *list = ka_sysctl(procs, 3, &size);
  if (list) s.console_idle = ka_console_idle(list, size / sizeof *list, time(NULL), ka_tty_used);
  else s.unreadable = 1;
  free(list);
  return s;
}

#endif
