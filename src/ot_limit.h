/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

#ifndef OT_LIMIT_H__
#define OT_LIMIT_H__

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "trackerlogic.h"

/* Anybody can announce peers that do not exist, and one machine does so fast
   enough to use up all memory within minutes. These put an end to that. Each
   is off if it is 0.

   Who is known already is served as always, however full it is. A newcomer
   still gets the peers it asked for, but is not remembered.

   This costs time with every announce, see DESIGN, so it is only there if built
   with WANT_PEER_LIMITS. */
#ifdef WANT_PEER_LIMITS
extern size_t g_max_peers;
extern size_t g_max_torrents;     /* those without peers have a download count to remember */
extern size_t g_max_peers_per_ip; /* or per /64 in IPv6 */

/* What there is. Only kept up to date if there is any limit. */
extern _Atomic int64_t g_limited_peers;
extern _Atomic int64_t g_limited_torrents;

static inline int limits_in_use(void) { return __builtin_expect((g_max_peers | g_max_torrents | g_max_peers_per_ip) != 0, 0); }

static inline void limit_count_peers(int delta) {
  if (delta && limits_in_use())
    atomic_fetch_add_explicit(&g_limited_peers, delta, memory_order_relaxed);
}

static inline void limit_count_torrents(int delta) {
  if (delta && limits_in_use())
    atomic_fetch_add_explicit(&g_limited_torrents, delta, memory_order_relaxed);
}

/* Whether there is a place for a peer that is not known yet, and for a torrent
   along with it if that is new as well. The place is not taken by this, so
   there may be as many over the limit as there are threads. */
int  limit_admits(ot_peer const *peer, size_t peer_size, int new_torrent);

/* The same for a peer and a torrent that may be known or not, and nobody is
   counted as turned away. Most of the time this saves looking them up. */
int  limit_admits_anybody(ot_peer const *peer, size_t peer_size);

/* Peers of this address came or went. For those who move peers around: this is
   in addition to what the bucket is told about them. */
void limit_count_ip(ot_peer const *peer, size_t peer_size, int delta);
void limit_count_ips(const ot_peerlist *peer_list, int delta);

/* A peer of this address is about to be looked at */
void limit_prefetch_ip(ot_ip6 const ip);

/* Torrents without peers have to make room earlier then */
int  limit_torrents_are_short(void);

/* Called every now and then, says so in the log if somebody was turned away */
void limit_warn(void);

typedef struct {
  unsigned long long peers, torrents, ips; /* newcomers not remembered, for want of which */
} ot_limit_report;

void limit_get_report(ot_limit_report *report);

void limit_init(void);
void limit_deinit(void);

#else
#define limit_count_peers(delta)               ((void)(delta))
#define limit_count_torrents(delta)            ((void)(delta))
#define limit_count_ip(peer, peer_size, delta) ((void)0)
#define limit_count_ips(peer_list, delta)      ((void)0)
#define limit_prefetch_ip(ip)                  ((void)0)
#define limit_torrents_are_short()             0
#define limit_warn()                           ((void)0)
#define limit_init()                           ((void)0)
#define limit_deinit()                         ((void)0)
#endif

#endif
