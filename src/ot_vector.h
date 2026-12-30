/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

#ifndef OT_VECTOR_H__
#define OT_VECTOR_H__

#include <stddef.h>

/* These defines control vectors behaviour */
#define OT_VECTOR_MIN_MEMBERS   2
#define OT_VECTOR_GROW_RATIO    2
#define OT_VECTOR_SHRINK_THRESH 4
#define OT_VECTOR_SHRINK_RATIO  2

#define OT_PEER_BUCKET_MINCOUNT 512
#define OT_PEER_BUCKET_MAXCOUNT 256

typedef struct {
  void  *data;
  size_t size;
  size_t space;
} ot_vector;

/* trackerlogic.h needs ot_vector, break circular dependency here */
#include "trackerlogic.h"

void    *vector_binary_search(const void *const key, const void *base, const size_t member_count, const size_t member_size, size_t compare_size, int *exactmatch);
void    *vector_find_or_insert(ot_vector *vector, void *key, size_t member_size, size_t compare_size, int *exactmatch);
/* The same two for a bucket's torrents, making use of how info hashes are spread */
ot_torrent *vector_find_torrent(const ot_vector *vector, ot_hash const hash, int *exactmatch);
/* Where among count torrents of its bucket a hash is to be expected */
size_t      vector_guess_torrent(ot_hash const hash, size_t count);
ot_torrent *vector_find_or_insert_torrent(ot_vector *vector, ot_hash const hash, int *exactmatch);

/* Whether a peer is there already. Only with WANT_PEER_LIMITS */
int      vector_has_peer(const ot_vector *vector, ot_peer const *peer, size_t peer_size);
ot_peer *vector_find_or_insert_peer(ot_vector *vector, ot_peer const *peer, size_t peer_size, int *exactmatch);

int      vector_remove_peer(ot_vector *vector, ot_peer const *peer, size_t peer_size);
void     vector_remove_torrent(ot_vector *vector, ot_torrent *match);

/* Fills an empty vector with peers that come from another one, in any order.
   Returns -1 if there is no memory for them. */
int      vector_from_peers(ot_vector *vector, ot_peer const *peers, size_t peer_count, size_t peer_size);

/* For ot_clean.c */
void     vector_redistribute_buckets(ot_vector *peer_vector, size_t peer_size, size_t peer_count);
void     vector_fixup_peers(ot_vector *vector, size_t peer_size);
void     vector_clean_list(ot_vector *vector, size_t num_buckets);

#endif
