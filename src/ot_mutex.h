/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

#ifndef OT_MUTEX_H__
#define OT_MUTEX_H__

#include <sys/uio.h>
#include "trackerlogic.h"

void       mutex_init(void);
void       mutex_deinit(void);

ot_vector *mutex_bucket_lock(int bucket);
ot_vector *mutex_bucket_lock_by_hash(ot_hash const hash);

void       mutex_bucket_unlock(int bucket, int delta_torrentcount);
void       mutex_bucket_unlock_by_hash(ot_hash const hash, int delta_torrentcount);

/* Get the memory an announce or scrape is going to read on its way into the
   cache. Each step follows a pointer the one before has asked for, so do one
   step for many hashes before the next. */
typedef enum { OT_PREFETCH_BUCKET, OT_PREFETCH_TORRENT, OT_PREFETCH_PEERLIST, OT_PREFETCH_PEERS, OT_PREFETCH_STEPS } ot_prefetch_step;
void       mutex_prefetch(ot_hash const hash, ot_prefetch_step step);

/* Tell the bucket a hash belongs to that peers came or went. The caller holds
   that bucket's lock. */
void       mutex_bucket_count_peers(ot_hash const hash, int delta_peers, int delta_seeds);

/* What all buckets hold, added up without taking a lock */
typedef struct {
  size_t torrents, peers, seeds;
  size_t empty_buckets, largest_bucket;
} ot_bucket_totals;

void       mutex_get_totals(ot_bucket_totals *totals);
size_t     mutex_get_torrent_count(void);

/* How often a bucket was found locked, and the time spent waiting for it */
typedef struct {
  unsigned long long count, wait_ns, longest_ns;
} ot_contention;

void       mutex_get_contention(ot_contention *contention);

#endif
