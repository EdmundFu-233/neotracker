/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

/* System */
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Opentracker */
#include "ot_accesslist.h"
#include "ot_clean.h"
#include "ot_limit.h"
#include "ot_mutex.h"
#include "ot_stats.h"
#include "ot_vector.h"
#include "trackerlogic.h"

ot_time g_empty_torrent_timeout = OT_TORRENT_TIMEOUT;
ot_time g_peer_timeout          = OT_PEER_TIMEOUT;

static _Atomic uint64_t g_sweeps, g_expired_peers, g_expired_torrents, g_sweep_busy_ns, g_sweep_longest_ns;

void clean_get_report(ot_clean_report *report) {
  report->sweeps           = atomic_load_explicit(&g_sweeps, memory_order_relaxed);
  report->expired_peers    = atomic_load_explicit(&g_expired_peers, memory_order_relaxed);
  report->expired_torrents = atomic_load_explicit(&g_expired_torrents, memory_order_relaxed);
  report->sweep_busy_ns    = atomic_load_explicit(&g_sweep_busy_ns, memory_order_relaxed);
  report->sweep_longest_ns = atomic_load_explicit(&g_sweep_longest_ns, memory_order_relaxed);
}

/* Returns amount of removed peers */
static ssize_t clean_single_bucket(ot_peer *peers, size_t peer_count, size_t peer_size, time_t timedout, size_t *removed_seeders) {
  const ot_time peer_timeout = g_peer_timeout;
  ot_peer      *last_peer, *insert_point;

  if (!peer_count)
    return 0;

  last_peer = peers + peer_count * peer_size;

  /* Two scan modes: unless there is one peer removed, just increase ot_peertime */
  while (peers < last_peer) {
    time_t timediff = timedout + OT_PEERTIME(peers, peer_size);
    if (timediff >= peer_timeout)
      break;
    OT_PEERTIME(peers, peer_size)  = timediff;
    peers += peer_size;
  }

  /* If we at least remove one peer, we have to copy */
  for (insert_point = peers; peers < last_peer; peers += peer_size) {
    time_t timediff = timedout + OT_PEERTIME(peers, peer_size);

    if (timediff < peer_timeout) {
      OT_PEERTIME(peers, peer_size) = timediff;
      memcpy(insert_point, peers, peer_size);
      insert_point += peer_size;
    } else {
      if (OT_PEERFLAG_D(peers, peer_size) & PEER_FLAG_SEEDING)
        (*removed_seeders)++;
      limit_count_ip(peers, peer_size, -1);
    }
  }

  return (peers - insert_point) / peer_size;
}

/* Age one family's peers by timedout minutes. Releases and zeroes the vector
   once its last peer is gone, so an empty family costs nothing.
   Returns amount of removed peers */
static size_t clean_family_vector(ot_vector *peer_vector, size_t peer_size, ot_time timedout, size_t *removed_seeders) {
  ot_vector *bucket = peer_vector;
  size_t     num_buckets = 1, peer_count, removed_total = 0;

  if (OT_VECTOR_HASBUCKETS(peer_vector)) {
    num_buckets = peer_vector->size;
    bucket      = (ot_vector *)peer_vector->data;
  }

  while (num_buckets--) {
    size_t removed_peers = clean_single_bucket(bucket->data, bucket->size, peer_size, timedout, removed_seeders);
    bucket->size        -= removed_peers;
    removed_total       += removed_peers;
    if (removed_peers)
      vector_fixup_peers(bucket, peer_size);

    /* Skip to next bucket, a vector containing peers */
    ++bucket;
  }

  peer_count = vector_peer_count(peer_vector);

  /* Run dry: release the family (a collapsed bucket list or a plain vector) */
  if (!peer_count) {
    free_peer_vector(peer_vector);
    memset(peer_vector, 0, sizeof(*peer_vector));
    return removed_total;
  }

  /* See if we need to convert the vector from simple to bucket list or back */
  if ((peer_count > OT_PEER_BUCKET_MINCOUNT) || OT_VECTOR_HASBUCKETS(peer_vector))
    vector_redistribute_buckets(peer_vector, peer_size, peer_count);
  return removed_total;
}

/* Clean a single torrent
   return 1 if torrent timed out
*/
int clean_single_torrent(ot_torrent *torrent) {
  ot_time      timedout        = time_since_minutes(torrent->base);
  ot_peerlist *peer_list       = torrent->peer_list;
  size_t       removed_seeders = 0, removed_peers;

  /* Touched since the last sweep: nothing to do */
  if (!timedout)
    return 0;

  /* Torrent has idled out */
  if (timedout > OT_TORRENT_TIMEOUT) {
    if (peer_list) {
      mutex_bucket_count_peers(torrent->hash, -(int)torrent_peer_count(torrent), -(int)peer_list->seed_count);
      limit_count_ips(peer_list, -1);
      free_peerlist(peer_list);
      torrent->peer_list = NULL;
    }
    return 1;
  }

  /* Already empty and nothing arrived before the peer timeout: keep it only
     while a down count is worth remembering, and somebody else does not need
     the place more */
  if (timedout > g_peer_timeout && !peer_list)
    return (torrent->down_count && timedout <= g_empty_torrent_timeout && !limit_torrents_are_short()) ? 0 : 1;

  /* Peers past the peer timeout are gone regardless, which caps how far the
     lists are aged in this pass */
  if (timedout > g_peer_timeout)
    timedout = g_peer_timeout;

  if (peer_list) {
    removed_peers  = clean_family_vector(&peer_list->peers6, OT_PEER_SIZE6, timedout, &removed_seeders);
    removed_peers += clean_family_vector(&peer_list->peers4, OT_PEER_SIZE4, timedout, &removed_seeders);
    peer_list->seed_count -= removed_seeders;
    if (removed_peers) {
      mutex_bucket_count_peers(torrent->hash, -(int)removed_peers, -(int)removed_seeders);
      atomic_fetch_add_explicit(&g_expired_peers, removed_peers, memory_order_relaxed);
    }

    /* Both families gone: drop the peerlist, the torrent keeps only its count */
    if (!vector_peer_count(&peer_list->peers6) && !vector_peer_count(&peer_list->peers4)) {
      free_peerlist(peer_list);
      torrent->peer_list = peer_list = NULL;
    }
  }

  if (peer_list)
    torrent->base = time_now_minutes(); /* still carrying peers */
  else {
    /* Fell empty: hold base a peer timeout back so a later idle sweep makes
       the keep-or-drop decision above */
    ot_time now   = time_now_minutes();
    torrent->base = now > g_peer_timeout ? (uint32_t)(now - g_peer_timeout) : 0;
  }
  return 0;
}

/* Written to once, by clean_deinit, and never read: the byte stays in and
   every sleep after it returns at once */
static int g_clean_pipe[2] = {-1, -1};

static void clean_sleep(void) {
  struct pollfd pfd;

  pfd.fd      = g_clean_pipe[0];
  pfd.events  = POLLIN;
  pfd.revents = 0;

  poll(&pfd, 1, OT_CLEAN_SLEEP / 1000);
}

/* Clean up all peers in one bucket, remove timedout pools and torrents */
static void clean_bucket(size_t bucket) {
  ot_vector *torrents_list = mutex_bucket_lock((int)bucket);
  size_t     toffs;
  int        delta_torrentcount = 0;

  for (toffs = 0; toffs < torrents_list->size; ++toffs) {
    ot_torrent *torrent = ((ot_torrent *)(torrents_list->data)) + toffs;

    /* Every torrent's peers are somewhere else in memory. Ask for those of the
       torrents ahead, so that waiting for them overlaps. */
    if (toffs + 8 < torrents_list->size) {
      __builtin_prefetch(torrent[8].peer_list);
      if (torrent[4].peer_list)
        __builtin_prefetch(torrent[4].peer_list->peers4.data);
    }
    if (clean_single_torrent(torrent)) {
      vector_remove_torrent(torrents_list, torrent);
      --delta_torrentcount;
      --toffs;
    }
  }
  mutex_bucket_unlock((int)bucket, delta_torrentcount);
  if (delta_torrentcount)
    atomic_fetch_add_explicit(&g_expired_torrents, (uint64_t)-delta_torrentcount, memory_order_relaxed);
}

static void *clean_worker(void *args) {
  (void)args;
  while (1) {
    size_t   bucket = OT_BUCKET_COUNT;
    uint64_t busy = 0, longest = 0;

    while (bucket) {
      size_t todo = bucket < OT_CLEAN_BUCKETS_PER_WAKE ? bucket : OT_CLEAN_BUCKETS_PER_WAKE;

      /* One bucket is locked at a time, however many a wake gets through */
      while (todo--) {
        uint64_t took = time_now_ns();

        clean_bucket(--bucket);
        took  = time_now_ns() - took;
        busy += took;
        if (took > longest)
          longest = took;
      }

      if (!g_opentracker_running)
        return NULL;
      clean_sleep();
    }
    atomic_store_explicit(&g_sweep_busy_ns, busy, memory_order_relaxed);
    atomic_store_explicit(&g_sweep_longest_ns, longest, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_sweeps, 1, memory_order_relaxed);

    stats_cleanup();
    limit_warn();
#ifdef WANT_ACCESSLIST
    accesslist_cleanup();
#endif
  }
  return NULL;
}

static pthread_t thread_id;
void clean_init(void) {
  if (pipe(g_clean_pipe) == -1)
    fprintf(stderr, "Warning: the cleaner has no pipe to be woken through and will take up to one sleep interval to stop.\n");
  if (pthread_create(&thread_id, NULL, clean_worker, NULL))
    exerr("Cannot create cleanup worker thread.");
}

void clean_deinit(void) {
  const char byte = 0;

  (void)!write(g_clean_pipe[1], &byte, 1);
  pthread_join(thread_id, NULL);

  close(g_clean_pipe[0]);
  close(g_clean_pipe[1]);
}
