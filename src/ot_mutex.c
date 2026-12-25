/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

/* System */
#include <arpa/inet.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/uio.h>


/* Opentracker */
#include "ot_iovec.h"
#include "ot_mutex.h"
#include "ot_stats.h"
#include "trackerlogic.h"

/* #define MTX_DBG( STRING ) fprintf( stderr, STRING ) */
#define MTX_DBG(STRING)

/* Our global all torrents list. The tallies are written by whoever holds the
   bucket and read by anyone, so that adding them up needs no lock and does not
   have to visit a single torrent. They share a cache line with the vector. */
typedef struct {
  ot_vector        torrents;
  _Atomic uint32_t torrent_count;
  _Atomic uint32_t peer_count;
  _Atomic uint32_t seed_count;
} ot_bucket;

static ot_bucket          all_torrents[OT_BUCKET_COUNT];
static pthread_mutex_t    bucket_mutex[OT_BUCKET_COUNT];

/* Only touched by threads that have to wait anyway */
static _Atomic uint64_t   g_stall_count;
static _Atomic uint64_t   g_stall_ns;
static _Atomic uint64_t   g_stall_longest_ns;

static void bucket_wait(int bucket) {
  uint64_t started = time_now_ns(), waited, longest;

  pthread_mutex_lock(bucket_mutex + bucket);

  waited  = time_now_ns() - started;
  longest = atomic_load_explicit(&g_stall_longest_ns, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_stall_count, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_stall_ns, waited, memory_order_relaxed);
  while (waited > longest && !atomic_compare_exchange_weak(&g_stall_longest_ns, &longest, waited))
    ;
}

ot_vector *mutex_bucket_lock(int bucket) {
  if (pthread_mutex_trylock(bucket_mutex + bucket))
    bucket_wait(bucket);
  return &all_torrents[bucket].torrents;
}

/* The bucket is locked, so there is no other writer to race with */
static void tally(_Atomic uint32_t *count, int delta) {
  if (delta)
    atomic_store_explicit(count, atomic_load_explicit(count, memory_order_relaxed) + (uint32_t)delta, memory_order_relaxed);
}

/* Torrents are spread over buckets by the first four bytes of their info_hash,
   which may sit at any alignment, hence the memcpy */
static int bucket_from_hash(ot_hash const hash) {
  uint32_t bucket;
  memcpy(&bucket, hash, sizeof(bucket));
  return ntohl(bucket) >> OT_BUCKET_COUNT_SHIFT;
}

ot_vector *mutex_bucket_lock_by_hash(ot_hash const hash) { return mutex_bucket_lock(bucket_from_hash(hash)); }

void mutex_bucket_unlock(int bucket, int delta_torrentcount) {
  tally(&all_torrents[bucket].torrent_count, delta_torrentcount);
  pthread_mutex_unlock(bucket_mutex + bucket);
}

void mutex_bucket_count_peers(ot_hash const hash, int delta_peers, int delta_seeds) {
  ot_bucket *bucket = all_torrents + bucket_from_hash(hash);

  tally(&bucket->peer_count, delta_peers);
  tally(&bucket->seed_count, delta_seeds);
}

void mutex_bucket_unlock_by_hash(ot_hash const hash, int delta_torrentcount) {
  mutex_bucket_unlock(bucket_from_hash(hash), delta_torrentcount);
}

void mutex_get_totals(ot_bucket_totals *totals) {
  size_t i;

  memset(totals, 0, sizeof(*totals));
  for (i = 0; i < OT_BUCKET_COUNT; ++i) {
    size_t torrents   = atomic_load_explicit(&all_torrents[i].torrent_count, memory_order_relaxed);

    totals->torrents += torrents;
    totals->peers    += atomic_load_explicit(&all_torrents[i].peer_count, memory_order_relaxed);
    totals->seeds    += atomic_load_explicit(&all_torrents[i].seed_count, memory_order_relaxed);
    if (!torrents)
      totals->empty_buckets++;
    if (torrents > totals->largest_bucket)
      totals->largest_bucket = torrents;
  }

  /* A peer may have come or gone between the two reads */
  if (totals->seeds > totals->peers)
    totals->seeds = totals->peers;
}

size_t mutex_get_torrent_count(void) {
  ot_bucket_totals totals;

  mutex_get_totals(&totals);
  return totals.torrents;
}

void mutex_get_contention(ot_contention *contention) {
  contention->count      = atomic_load_explicit(&g_stall_count, memory_order_relaxed);
  contention->wait_ns    = atomic_load_explicit(&g_stall_ns, memory_order_relaxed);
  contention->longest_ns = atomic_load_explicit(&g_stall_longest_ns, memory_order_relaxed);
}

void mutex_init(void) {
  size_t i;
  for (i = 0; i < OT_BUCKET_COUNT; ++i)
    pthread_mutex_init(bucket_mutex + i, NULL);
  memset(all_torrents, 0, sizeof(all_torrents));
}

void mutex_deinit(void) {
  size_t i;
  for (i = 0; i < OT_BUCKET_COUNT; ++i)
    pthread_mutex_destroy(bucket_mutex + i);
  memset(all_torrents, 0, sizeof(all_torrents));
}
