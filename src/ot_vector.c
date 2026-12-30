/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

/* System */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Opentracker */
#include "trackerlogic.h"

static int vector_compare_peer6(const void *peer1, const void *peer2) { return memcmp(peer1, peer2, OT_PEER_COMPARE_SIZE6); }
static int vector_compare_peer4(const void *peer1, const void *peer2) { return memcmp(peer1, peer2, OT_PEER_COMPARE_SIZE4); }

/* This function gives us a binary search that returns a pointer, even if
   no exact match is found. In that case it sets exactmatch 0 and gives
   calling functions the chance to insert data
*/
void *vector_binary_search(const void *const key, const void *base, const size_t member_count, const size_t member_size, size_t compare_size, int *exactmatch) {
  size_t interval = member_count;

  while (interval) {
    uint8_t *lookat = ((uint8_t *)base) + member_size * (interval / 2);
    int      cmp    = memcmp(lookat, key, compare_size);
    if (cmp == 0) {
      base = lookat;
      break;
    }
    if (cmp < 0) {
      base = lookat + member_size;
      interval--;
    }
    interval /= 2;
  }

  *exactmatch = interval;
  return (void *)base;
}

static uint8_t vector_hash_peer(ot_peer const *peer, size_t compare_size, size_t bucket_count) {
  unsigned int hash = 5381;
  uint8_t     *p    = (uint8_t *)peer;
  while (compare_size--)
    hash += (hash << 5) + *(p++);
  return hash % bucket_count;
}

/* Compilers turn this into one load and a byte swap */
static inline uint64_t load_big64(const void *data) {
  const uint8_t *p = data;
  return (uint64_t)p[0] << 56 | (uint64_t)p[1] << 48 | (uint64_t)p[2] << 40 | (uint64_t)p[3] << 32 | (uint64_t)p[4] << 24 | (uint64_t)p[5] << 16 |
         (uint64_t)p[6] << 8 | (uint64_t)p[7];
}

static inline int torrent_before(const ot_torrent *torrent, const uint8_t *hash, uint64_t prefix) {
  uint64_t other = load_big64(torrent->hash);
  if (other != prefix)
    return other < prefix;
  return memcmp(torrent->hash + 8, hash + 8, sizeof(ot_hash) - 8) < 0;
}

size_t vector_guess_torrent(ot_hash const hash, size_t count) {
  return (size_t)(((uint64_t)(uint32_t)(load_big64(hash) >> OT_BUCKET_COUNT_SHIFT) * count) >> 32);
}

/* Info hashes are uniformly distributed, so the bits following the bucket
   number predict the position to within a few cache lines. Gallop outwards
   from there. Hand picked hashes can defeat the guess, but the search stays
   logarithmic. */
ot_torrent *vector_find_torrent(const ot_vector *vector, ot_hash const hash, int *exactmatch) {
  ot_torrent *items = vector->data;
  size_t      low = 0, high = vector->size, step = 8, probe;
  uint64_t    prefix = load_big64(hash);

  *exactmatch = 0;
  if (!high)
    return items;

  /* Everything below low sorts before hash, nothing from high on does */
  probe = vector_guess_torrent(hash, high);
  if (torrent_before(items + probe, hash, prefix)) {
    for (low = probe + 1; high - low > step; step *= 2) {
      probe = low + step;
      if (!torrent_before(items + probe, hash, prefix)) {
        high = probe;
        break;
      }
      low = probe + 1;
    }
  } else {
    for (high = probe; high - low > step; step *= 2) {
      probe = high - step;
      if (torrent_before(items + probe, hash, prefix)) {
        low = probe + 1;
        break;
      }
      high = probe;
    }
  }

  while (low < high) {
    probe = low + (high - low) / 2;
    if (torrent_before(items + probe, hash, prefix))
      low = probe + 1;
    else
      high = probe;
  }

  *exactmatch = low < vector->size && !memcmp(items[low].hash, hash, sizeof(ot_hash));
  return items + low;
}

/* Address and port are the upper 48 bits of an 8 byte v4 peer. Comparing them
   as integers avoids calls to memcmp and branches that cannot be predicted. */
static ot_peer *vector_find_peer4(const ot_vector *vector, ot_peer const *peer, int *exactmatch) {
  ot_peer *base  = vector->data;
  size_t   count = vector->size;
  uint64_t key   = load_big64(peer) >> 16;

  *exactmatch = 0;
  if (!count)
    return base;

  while (count > 1) {
    size_t half  = count / 2;
    base        += (load_big64(base + (half - 1) * OT_PEER_SIZE4) >> 16) < key ? half * OT_PEER_SIZE4 : 0;
    count       -= half;
  }
  base        += (load_big64(base) >> 16) < key ? OT_PEER_SIZE4 : 0;
  *exactmatch  = base < (ot_peer *)vector->data + vector->size * OT_PEER_SIZE4 && (load_big64(base) >> 16) == key;
  return base;
}

static ot_peer *vector_find_peer(const ot_vector *vector, ot_peer const *peer, size_t peer_size, int *exactmatch) {
  if (peer_size == OT_PEER_SIZE4)
    return vector_find_peer4(vector, peer, exactmatch);
  return vector_binary_search(peer, vector->data, vector->size, peer_size, OT_PEER_COMPARE_SIZE_FROM_PEER_SIZE(peer_size), exactmatch);
}

/* Make room for one member at match, which points into the vector or to its
   end. Returns NULL if resizing the vector failed. */
static void *vector_make_room(ot_vector *vector, void *match, size_t member_size) {
  /* Hold the insertion point as an offset rather than a pointer: it survives
     the realloc below, and an empty vector has no data pointer to offset from
     in the first place */
  size_t match_offset = vector->size ? (size_t)((uint8_t *)match - (uint8_t *)vector->data) : 0;
  size_t bytes_after  = member_size * vector->size - match_offset;

  if (vector->size + 1 > vector->space) {
    size_t new_space = vector->space ? OT_VECTOR_GROW_RATIO * vector->space : OT_VECTOR_MIN_MEMBERS;
    void  *new_data  = realloc(vector->data, new_space * member_size);

    if (!new_data)
      return NULL;

    vector->data  = new_data;
    vector->space = new_space;
  }

  match = (uint8_t *)vector->data + match_offset;
  memmove((uint8_t *)match + member_size, match, bytes_after);

  vector->size++;
  return match;
}

/* This is the generic insert operation for our vector type.
   It tries to locate the object at "key" with size "member_size" by comparing its first "compare_size" bytes with
   those of objects in vector. Our special "vector_binary_search" function does that and either returns the match or a
   pointer to where the object is to be inserted. vector_find_or_insert makes space for the object and copies it,
   if it wasn't found in vector. Caller needs to check the passed "exactmatch" variable to see, whether an insert
   took place. If resizing the vector failed, NULL is returned, else the pointer to the object in vector.
*/
void *vector_find_or_insert(ot_vector *vector, void *key, size_t member_size, size_t compare_size, int *exactmatch) {
  void *match = vector_binary_search(key, vector->data, vector->size, member_size, compare_size, exactmatch);

  return *exactmatch ? match : vector_make_room(vector, match, member_size);
}

ot_torrent *vector_find_or_insert_torrent(ot_vector *vector, ot_hash const hash, int *exactmatch) {
  ot_torrent *match = vector_find_torrent(vector, hash, exactmatch);

  return *exactmatch ? match : vector_make_room(vector, match, sizeof(ot_torrent));
}

#ifdef WANT_PEER_LIMITS
int vector_has_peer(const ot_vector *vector, ot_peer const *peer, size_t peer_size) {
  int exactmatch;

  if (OT_VECTOR_HASBUCKETS(vector))
    vector = ((ot_vector *)vector->data) + vector_hash_peer(peer, OT_PEER_COMPARE_SIZE_FROM_PEER_SIZE(peer_size), vector->size);
  vector_find_peer(vector, peer, peer_size, &exactmatch);
  return exactmatch;
}
#endif

ot_peer *vector_find_or_insert_peer(ot_vector *vector, ot_peer const *peer, size_t peer_size, int *exactmatch) {
  ot_peer *match;

  /* If space is zero but size is set, we're dealing with a list of vector->size buckets */
  if (vector->space < vector->size)
    vector = ((ot_vector *)vector->data) + vector_hash_peer(peer, OT_PEER_COMPARE_SIZE_FROM_PEER_SIZE(peer_size), vector->size);
  match = vector_find_peer(vector, peer, peer_size, exactmatch);

  return *exactmatch ? match : vector_make_room(vector, match, peer_size);
}

/* This is the non-generic delete from vector-operation specialized for peers in pools.
   It returns 0 if no peer was found (and thus not removed)
              1 if a non-seeding peer was removed
              2 if a seeding peer was removed
*/
int vector_remove_peer(ot_vector *vector, ot_peer const *peer, size_t peer_size) {
  int      exactmatch, was_seeder;
  ot_peer *match, *end;
  size_t   compare_size = OT_PEER_COMPARE_SIZE_FROM_PEER_SIZE(peer_size);

  if (!vector->size)
    return 0;

  /* If space is zero but size is set, we're dealing with a list of vector->size buckets */
  if (vector->space < vector->size)
    vector = ((ot_vector *)vector->data) + vector_hash_peer(peer, compare_size, vector->size);

  end   = ((ot_peer *)vector->data) + peer_size * vector->size;
  match = vector_find_peer(vector, peer, peer_size, &exactmatch);
  if (!exactmatch)
    return 0;

  was_seeder = (OT_PEERFLAG_D(match, peer_size) & PEER_FLAG_SEEDING) ? 2 : 1;
  memmove(match, match + peer_size, end - match - peer_size);

  vector->size--;
  vector_fixup_peers(vector, peer_size);
  return was_seeder;
}

void vector_remove_torrent(ot_vector *vector, ot_torrent *match) {
  ot_torrent *end;

  if (!vector->size)
    return;

  end = ((ot_torrent *)vector->data) + vector->size;

  free_peerlist(match->peer_list);

  memmove(match, match + 1, sizeof(ot_torrent) * (end - match - 1));
  if ((--vector->size * OT_VECTOR_SHRINK_THRESH < vector->space) && (vector->space >= OT_VECTOR_SHRINK_RATIO * OT_VECTOR_MIN_MEMBERS)) {
    void *new_data = realloc(vector->data, (vector->space / OT_VECTOR_SHRINK_RATIO) * sizeof(ot_torrent));
    if (new_data) {
      vector->space /= OT_VECTOR_SHRINK_RATIO;
      vector->data   = new_data;
    }
  }
}

void vector_clean_list(ot_vector *vector, size_t num_buckets) {
  while (num_buckets--)
    free(vector[num_buckets].data);
  free(vector);
  return;
}

void vector_redistribute_buckets(ot_vector *peer_vector, size_t peer_size, size_t peer_count) {
  size_t     bucket, bucket_size_new, num_buckets_new, num_buckets_old = 1;
  ot_vector *bucket_list_new, *bucket_list_old = peer_vector;
  int (*sort_func)(const void *, const void *) = peer_size == OT_PEER_SIZE6 ? &vector_compare_peer6 : &vector_compare_peer4;

  if (OT_VECTOR_HASBUCKETS(peer_vector)) {
    num_buckets_old = peer_vector->size;
    bucket_list_old = peer_vector->data;
  }

  if (peer_count < 255)
    num_buckets_new = 1;
  else if (peer_count > 8192)
    num_buckets_new = 64;
  else if (peer_count >= 512 && peer_count < 4096)
    num_buckets_new = 16;
  else if (peer_count < 512 && num_buckets_old <= 16)
    num_buckets_new = num_buckets_old;
  else if (peer_count < 512)
    num_buckets_new = 1;
  else if (peer_count < 8192 && num_buckets_old > 1)
    num_buckets_new = num_buckets_old;
  else
    num_buckets_new = 16;

  if (num_buckets_new == num_buckets_old)
    return;

  /* Assume near perfect distribution */
  bucket_list_new = calloc(1, num_buckets_new * sizeof(ot_vector));
  if (!bucket_list_new)
    return;

  bucket_size_new = OT_VECTOR_MIN_MEMBERS;
  while (bucket_size_new * num_buckets_new < peer_count)
    bucket_size_new *= OT_VECTOR_GROW_RATIO;

  /* preallocate vectors to hold all peers */
  for (bucket = 0; bucket < num_buckets_new; ++bucket) {
    bucket_list_new[bucket].space = bucket_size_new;
    bucket_list_new[bucket].data  = malloc(bucket_size_new * peer_size);
    if (!bucket_list_new[bucket].data) {
      vector_clean_list(bucket_list_new, num_buckets_new);
      return;
    }
  }

  /* Now sort them into the correct bucket */
  for (bucket = 0; bucket < num_buckets_old; ++bucket) {
    ot_peer *peers_old      = bucket_list_old[bucket].data;
    size_t   peer_count_old = bucket_list_old[bucket].size;
    while (peer_count_old--) {
      ot_vector *bucket_dest = bucket_list_new;
      if (num_buckets_new > 1)
        bucket_dest += vector_hash_peer(peers_old, OT_PEER_COMPARE_SIZE_FROM_PEER_SIZE(peer_size), num_buckets_new);
      if (bucket_dest->size + 1 > bucket_dest->space) {
        void *tmp = realloc(bucket_dest->data, peer_size * OT_VECTOR_GROW_RATIO * bucket_dest->space);
        if (!tmp) {
          vector_clean_list(bucket_list_new, num_buckets_new);
          return;
        }
        bucket_dest->data   = tmp;
        bucket_dest->space *= OT_VECTOR_GROW_RATIO;
      }
      memcpy((ot_peer *)bucket_dest->data + peer_size * bucket_dest->size++, peers_old, peer_size);
      peers_old += peer_size;
    }
  }

  /* Now sort each bucket to later allow bsearch */
  for (bucket = 0; bucket < num_buckets_new; ++bucket)
    qsort(bucket_list_new[bucket].data, bucket_list_new[bucket].size, peer_size, sort_func);

  /* Everything worked fine. Now link new bucket_list to the vector */
  if (OT_VECTOR_HASBUCKETS(peer_vector))
    vector_clean_list((ot_vector *)peer_vector->data, peer_vector->size);
  else
    free(peer_vector->data);

  if (num_buckets_new > 1) {
    peer_vector->data  = bucket_list_new;
    peer_vector->size  = num_buckets_new;
    peer_vector->space = 0; /* Magic marker for "is list of buckets" */
  } else {
    peer_vector->data  = bucket_list_new->data;
    peer_vector->size  = bucket_list_new->size;
    peer_vector->space = bucket_list_new->space;
    free(bucket_list_new);
  }
}

int vector_from_peers(ot_vector *vector, ot_peer const *peers, size_t peer_count, size_t peer_size) {
  int (*compare)(const void *, const void *) = peer_size == OT_PEER_SIZE6 ? &vector_compare_peer6 : &vector_compare_peer4;
  size_t space = OT_VECTOR_MIN_MEMBERS, i;

  if (!peer_count)
    return 0;
  while (space < peer_count)
    space *= OT_VECTOR_GROW_RATIO;
  if (!(vector->data = malloc(space * peer_size)))
    return -1;
  memcpy(vector->data, peers, peer_count * peer_size);
  vector->size  = peer_count;
  vector->space = space;

  /* Only those of a list of buckets are not sorted already */
  for (i = 1; i < peer_count; ++i)
    if (compare(peers + (i - 1) * peer_size, peers + i * peer_size) > 0) {
      qsort(vector->data, peer_count, peer_size, compare);
      break;
    }
  if (peer_count > OT_PEER_BUCKET_MINCOUNT)
    vector_redistribute_buckets(vector, peer_size, peer_count);
  return 0;
}

void vector_fixup_peers(ot_vector *vector, size_t peer_size) {
  int need_fix = 0;

  if (!vector->size) {
    free(vector->data);
    vector->data  = NULL;
    vector->space = 0;
    return;
  }

  while ((vector->size * OT_VECTOR_SHRINK_THRESH < vector->space) && (vector->space >= OT_VECTOR_SHRINK_RATIO * OT_VECTOR_MIN_MEMBERS)) {
    vector->space /= OT_VECTOR_SHRINK_RATIO;
    need_fix++;
  }
  if (need_fix) {
    void *new_data = realloc(vector->data, vector->space * peer_size);
    if (new_data)
      vector->data = new_data;
  }
}
