/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

#ifndef OT_XDP_H__
#define OT_XDP_H__

#include <stdint.h>

#include "trackerlogic.h"

/* Requests taken from the driver of a network card, and answers given back to
   it, without passing through the kernel's network stack: AF_XDP, Linux only.

   A few BPF instructions run for every packet the card receives. Those for the
   udp address given here go to memory shared with a worker of ours, everything
   else goes on to the kernel as if nothing was there. That includes requests
   the program does not care to read, fragments for example, so there still has
   to be a udp socket bound to the same address.

   The program is gone once the process is, however it ends. */
#ifdef WANT_XDP

typedef struct {
  int                queues;    /* 0 if there is none */
  int                native;    /* those run by the driver, not on its behalf */
  int                zerocopy;  /* those the card reads and writes itself */
  unsigned long long dropped;   /* there was no room for the request */
  unsigned long long malformed; /* checksum or lengths were wrong */
} ot_xdp_report;

/* Needs privileges, so call it before they are dropped. Nothing is taken from
   the kernel until xdp_start. Returns 0, or -1 having said why, and then the
   udp socket gets everything. */
int  xdp_open(const char *interface, const ot_ip6 ip, uint16_t port);

/* One worker for every receive queue */
void xdp_start(void);

/* Leave what arrives from now on to the kernel again */
void xdp_stop(void);

/* Not before the workers have left */
void xdp_close(void);

void xdp_get_report(ot_xdp_report *report);

#endif
#endif
