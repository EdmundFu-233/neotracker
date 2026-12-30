/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

/* System */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Opentracker */
#include "ot_ip.h"
#include "ot_limit.h"
#include "ot_random.h"
#include "ot_siphash.h"
#include "ot_vector.h"
#include "trackerlogic.h"

#ifdef WANT_PEER_LIMITS
size_t          g_max_peers;
size_t          g_max_torrents;
size_t          g_max_peers_per_ip;

_Atomic int64_t g_limited_peers;
_Atomic int64_t g_limited_torrents;

static _Atomic uint64_t g_refused_peers, g_refused_torrents, g_refused_ips;

/* How many peers an address has, without a list of addresses. Each one belongs
   to a counter in either row, which it shares with whoever hashes to the same.
   The lower of the two is right unless both are shared with somebody who has
   many. The key is secret, so nobody can choose whom to share with. */
#define IP_SLOT_BITS 20
#define IP_SLOTS     ((size_t)1 << IP_SLOT_BITS)

static _Atomic uint32_t *g_ip_counts; /* two rows of them */
static uint64_t          g_ip_key[2];

static void ip_slots(ot_peer const *peer, size_t peer_size, _Atomic uint32_t *slots[2]) {
  uint64_t message = 0, hash;

  /* The first 64 bits are what a single customer gets */
  memcpy(&message, peer, peer_size == OT_PEER_SIZE6 ? 8 : 4);
  hash     = siphash(g_ip_key, &message, 1);
  slots[0] = g_ip_counts + (hash & (IP_SLOTS - 1));
  slots[1] = g_ip_counts + IP_SLOTS + (hash >> (64 - IP_SLOT_BITS));
}

void limit_count_ip(ot_peer const *peer, size_t peer_size, int delta) {
  _Atomic uint32_t *slots[2];

  if (!g_ip_counts)
    return;
  ip_slots(peer, peer_size, slots);
  atomic_fetch_add_explicit(slots[0], (uint32_t)delta, memory_order_relaxed);
  atomic_fetch_add_explicit(slots[1], (uint32_t)delta, memory_order_relaxed);
}

void limit_prefetch_ip(ot_ip6 const ip) {
  _Atomic uint32_t *slots[2];

  if (!g_ip_counts)
    return;
  if (ip_is_v4mapped(ip))
    ip_slots((ot_peer const *)(ip + 12), OT_PEER_SIZE4, slots);
  else
    ip_slots((ot_peer const *)ip, OT_PEER_SIZE6, slots);
  __builtin_prefetch((const void *)slots[0]);
  __builtin_prefetch((const void *)slots[1]);
}

static void limit_count_family(const ot_vector *family, size_t peer_size, int delta) {
  const ot_vector *bucket      = family;
  size_t           num_buckets = 1, i;

  if (OT_VECTOR_HASBUCKETS(family)) {
    num_buckets = family->size;
    bucket      = family->data;
  }
  for (; num_buckets--; ++bucket)
    for (i = 0; i < bucket->size; ++i)
      limit_count_ip((ot_peer *)bucket->data + i * peer_size, peer_size, delta);
}

void limit_count_ips(const ot_peerlist *peer_list, int delta) {
  if (!g_ip_counts || !peer_list)
    return;
  limit_count_family(&peer_list->peers6, OT_PEER_SIZE6, delta);
  limit_count_family(&peer_list->peers4, OT_PEER_SIZE4, delta);
}

static int is_full(_Atomic int64_t *count, size_t limit) { return limit && atomic_load_explicit(count, memory_order_relaxed) >= (int64_t)limit; }

static int is_ip_full(ot_peer const *peer, size_t peer_size) {
  _Atomic uint32_t *slots[2];

  if (!g_ip_counts)
    return 0;
  ip_slots(peer, peer_size, slots);
  return atomic_load_explicit(slots[0], memory_order_relaxed) >= g_max_peers_per_ip && atomic_load_explicit(slots[1], memory_order_relaxed) >= g_max_peers_per_ip;
}

int limit_admits_anybody(ot_peer const *peer, size_t peer_size) {
  return !is_full(&g_limited_peers, g_max_peers) && !is_full(&g_limited_torrents, g_max_torrents) && !is_ip_full(peer, peer_size);
}

static int refuse(_Atomic uint64_t *counter) {
  atomic_fetch_add_explicit(counter, 1, memory_order_relaxed);
  return 0;
}

int limit_admits(ot_peer const *peer, size_t peer_size, int new_torrent) {
  if (is_full(&g_limited_peers, g_max_peers))
    return refuse(&g_refused_peers);
  if (new_torrent && is_full(&g_limited_torrents, g_max_torrents))
    return refuse(&g_refused_torrents);
  if (is_ip_full(peer, peer_size))
    return refuse(&g_refused_ips);
  return 1;
}

int limit_torrents_are_short(void) { return is_full(&g_limited_torrents, g_max_torrents - g_max_torrents / 8); }

void limit_get_report(ot_limit_report *report) {
  report->peers    = atomic_load_explicit(&g_refused_peers, memory_order_relaxed);
  report->torrents = atomic_load_explicit(&g_refused_torrents, memory_order_relaxed);
  report->ips      = atomic_load_explicit(&g_refused_ips, memory_order_relaxed);
}

/* Only the cleaner gets here */
void limit_warn(void) {
  static ot_limit_report before;
  static ot_time         quiet_until;
  ot_limit_report        now;

  if (!limits_in_use() || !time_is_past(quiet_until))
    return;
  limit_get_report(&now);
  if (now.peers == before.peers && now.torrents == before.torrents && now.ips == before.ips)
    return;

  fprintf(stderr, "Warning: did not add %llu peers because of tracker.max_peers, %llu of tracker.max_torrents and %llu of tracker.max_peers_per_ip.\n",
          now.peers - before.peers, now.torrents - before.torrents, now.ips - before.ips);
  before      = now;
  quiet_until = time_future_seconds(60 * 60);
}

void limit_init(void) {
  if (limits_in_use())
    fprintf(stderr, "Limits: tracker.max_peers %zu, tracker.max_torrents %zu, tracker.max_peers_per_ip %zu, 0 is none.%s\n", g_max_peers, g_max_torrents, g_max_peers_per_ip,
            g_max_peers_per_ip ? " The last one takes about 4% more cpu time for each announce." : "");

  /* A counter has 32 bits, and more than that is no limit */
  if (!g_max_peers_per_ip || g_max_peers_per_ip > UINT32_MAX)
    return;
  random_bytes(g_ip_key, sizeof(g_ip_key));
  if (!(g_ip_counts = calloc(2 * IP_SLOTS, sizeof(*g_ip_counts))))
    exerr("Could not allocate the counters for tracker.max_peers_per_ip.");
}

void limit_deinit(void) {
  free(g_ip_counts);
  g_ip_counts = NULL;
}

#endif
