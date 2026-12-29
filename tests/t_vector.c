/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

/* System */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Opentracker */
#include "ot_vector.h"
#include "trackerlogic.h"
#include "test.h"

/* vector_binary_search returns the matching member when there is one, and otherwise
   the position at which the key would have to be inserted to keep the vector
   sorted. exactmatch distinguishes the two. */

static const unsigned char sorted[5][4] = {{0, 0, 0, 1}, {0, 0, 0, 3}, {0, 0, 0, 5}, {0, 0, 0, 7}, {0, 0, 0, 9}};

static void                case_search_finds_member(void) {
  const unsigned char key[4] = {0, 0, 0, 5};
  int                 exactmatch;
  void               *found;

  test_case("an existing key is found");
  found = vector_binary_search(key, sorted, 5, 4, 4, &exactmatch);
  CHECK(exactmatch != 0);
  CHECK_PTR(found, sorted[2]);
}

static void case_search_finds_first_and_last(void) {
  const unsigned char first[4] = {0, 0, 0, 1};
  const unsigned char last[4]  = {0, 0, 0, 9};
  int                 exactmatch;

  test_case("the first and last members are found");
  CHECK_PTR(vector_binary_search(first, sorted, 5, 4, 4, &exactmatch), sorted[0]);
  CHECK(exactmatch != 0);
  CHECK_PTR(vector_binary_search(last, sorted, 5, 4, 4, &exactmatch), sorted[4]);
  CHECK(exactmatch != 0);
}

static void case_search_insert_position(void) {
  const unsigned char middle[4] = {0, 0, 0, 4};
  const unsigned char before[4] = {0, 0, 0, 0};
  int                 exactmatch;
  void               *slot;

  test_case("a missing key yields its insert position");
  slot = vector_binary_search(middle, sorted, 5, 4, 4, &exactmatch);
  CHECK_INT(exactmatch, 0);
  CHECK_PTR(slot, sorted[2]);

  slot = vector_binary_search(before, sorted, 5, 4, 4, &exactmatch);
  CHECK_INT(exactmatch, 0);
  CHECK_PTR(slot, sorted[0]);
}

static void case_search_past_the_end(void) {
  const unsigned char beyond[4] = {0, 0, 0, 0xff};
  int                 exactmatch;
  void               *slot;

  test_case("a key above every member yields the position past the end");
  slot = vector_binary_search(beyond, sorted, 5, 4, 4, &exactmatch);
  CHECK_INT(exactmatch, 0);
  CHECK_PTR(slot, sorted[5]);
}

static void case_search_empty(void) {
  int   exactmatch;
  void *base = (void *)sorted;

  test_case("searching an empty vector reports no match at the base");
  CHECK_PTR(vector_binary_search(sorted[0], base, 0, 4, 4, &exactmatch), base);
  CHECK_INT(exactmatch, 0);
}

static void case_insert_keeps_order(void) {
  ot_vector           vector = {NULL, 0, 0};
  const unsigned char five[4] = {0, 0, 0, 5};
  const unsigned char one[4]  = {0, 0, 0, 1};
  const unsigned char nine[4] = {0, 0, 0, 9};
  int                 exactmatch;
  void               *slot;

  test_case("inserts land in sorted order and grow the vector");
  slot = vector_find_or_insert(&vector, (void *)five, 4, 4, &exactmatch);
  CHECK(slot != NULL);
  CHECK_INT(exactmatch, 0);
  memcpy(slot, five, 4);
  CHECK_INT(vector.size, 1);
  CHECK_INT(vector.space, OT_VECTOR_MIN_MEMBERS);

  slot = vector_find_or_insert(&vector, (void *)one, 4, 4, &exactmatch);
  CHECK(slot != NULL);
  CHECK_INT(exactmatch, 0);
  memcpy(slot, one, 4);
  CHECK_INT(vector.size, 2);

  slot = vector_find_or_insert(&vector, (void *)nine, 4, 4, &exactmatch);
  CHECK(slot != NULL);
  CHECK_INT(exactmatch, 0);
  memcpy(slot, nine, 4);
  CHECK_INT(vector.size, 3);
  CHECK_INT(vector.space, OT_VECTOR_MIN_MEMBERS * OT_VECTOR_GROW_RATIO);

  CHECK_MEM(vector.data, "\0\0\0\1\0\0\0\5\0\0\0\11", 12);

  free(vector.data);
}

/* The peer variant is reached with an empty vector on every first announce
   for a torrent, and again whenever a swarm empties and refills, because
   vector_fixup_peers drops the allocation and nulls the data pointer. */

static void case_insert_peer_into_empty_vector(void) {
  ot_vector vector = {NULL, 0, 0};
  ot_peer6  low, high;
  int       exactmatch;
  ot_peer  *slot;

  memset(low, 0x11, sizeof(low));
  memset(high, 0x99, sizeof(high));

  test_case("the first peer goes into a vector that has no allocation yet");
  slot = vector_find_or_insert_peer(&vector, low, OT_PEER_SIZE6, &exactmatch);
  CHECK(slot != NULL);
  CHECK_INT(exactmatch, 0);
  memcpy(slot, low, OT_PEER_SIZE6);
  CHECK_INT(vector.size, 1);
  CHECK_INT(vector.space, OT_VECTOR_MIN_MEMBERS);
  CHECK_PTR(slot, vector.data);

  test_case("a second peer keeps the order");
  slot = vector_find_or_insert_peer(&vector, high, OT_PEER_SIZE6, &exactmatch);
  CHECK(slot != NULL);
  CHECK_INT(exactmatch, 0);
  memcpy(slot, high, OT_PEER_SIZE6);
  CHECK_INT(vector.size, 2);
  CHECK_MEM((char *)vector.data, low, OT_PEER_COMPARE_SIZE6);
  CHECK_MEM((char *)vector.data + OT_PEER_SIZE6, high, OT_PEER_COMPARE_SIZE6);

  test_case("and emptying the vector hands the allocation back");
  CHECK(vector_remove_peer(&vector, low, OT_PEER_SIZE6) != 0);
  CHECK(vector_remove_peer(&vector, high, OT_PEER_SIZE6) != 0);
  CHECK_INT(vector.size, 0);
  CHECK_PTR(vector.data, NULL);

  test_case("so the next peer starts from no allocation again");
  slot = vector_find_or_insert_peer(&vector, low, OT_PEER_SIZE6, &exactmatch);
  CHECK(slot != NULL);
  CHECK_INT(vector.size, 1);

  free(vector.data);
}

static void case_insert_finds_existing(void) {
  ot_vector           vector = {NULL, 0, 0};
  const unsigned char five[4] = {0, 0, 0, 5};
  int                 exactmatch;
  void               *slot, *again;

  test_case("a second insert of the same key returns the existing member");
  slot = vector_find_or_insert(&vector, (void *)five, 4, 4, &exactmatch);
  CHECK(slot != NULL);
  memcpy(slot, five, 4);

  again = vector_find_or_insert(&vector, (void *)five, 4, 4, &exactmatch);
  CHECK(exactmatch != 0);
  CHECK_PTR(again, vector.data);
  CHECK_INT(vector.size, 1);

  free(vector.data);
}

static void case_insert_compare_prefix(void) {
  ot_vector     vector = {NULL, 0, 0};
  unsigned char first[6]  = {1, 2, 3, 0xaa, 0xaa, 0xaa};
  unsigned char second[6] = {1, 2, 3, 0xbb, 0xbb, 0xbb};
  int           exactmatch;
  void         *slot;

  test_case("only the compare prefix decides identity");
  slot = vector_find_or_insert(&vector, first, 6, 3, &exactmatch);
  CHECK(slot != NULL);
  memcpy(slot, first, 6);

  slot = vector_find_or_insert(&vector, second, 6, 3, &exactmatch);
  CHECK(exactmatch != 0);
  CHECK_INT(vector.size, 1);
  CHECK_MEM(slot, first, 6);

  free(vector.data);
}

/* ------------------------------------------------- bucket redistribution */

/* A flat peer list of count distinct v4 peers. The low byte of the index goes
   into the first address byte, so the peers are distinct but arrive in no
   particular order: a list generated in ascending order would come back
   sorted whether or not vector_redistribute_buckets sorted it. */
static void build_flat_vector(ot_vector *peers, size_t count) {
  size_t i;

  memset(peers, 0, sizeof(*peers));
  peers->data  = malloc(count * OT_PEER_SIZE4);
  peers->size  = count;
  peers->space = count;

  for (i = 0; i < count; ++i) {
    uint8_t *peer = (uint8_t *)peers->data + i * OT_PEER_SIZE4;

    memset(peer, 0, OT_PEER_SIZE4);
    peer[0] = (uint8_t)i;
    peer[1] = (uint8_t)(i >> 8);
    peer[2] = (uint8_t)(i >> 16);
    peer[3] = 1;
  }
}

static void case_redistribute_holds_every_peer(void) {
  const size_t count = 513;
  ot_vector    peers;
  size_t       bucket, total_size = 0, empty = 0, largest = 0;
  ot_vector   *buckets;

  test_case("a peer list past the threshold is split into buckets");
  build_flat_vector(&peers, count);
  CHECK(peers.data != NULL);
  vector_redistribute_buckets(&peers, OT_PEER_SIZE4, count);
  CHECK_INT(OT_VECTOR_HASBUCKETS(&peers), 1);
  CHECK_INT(peers.size, 16);

  buckets = peers.data;
  for (bucket = 0; bucket < peers.size; ++bucket) {
    total_size += buckets[bucket].size;
    if (!buckets[bucket].size)
      ++empty;
    if (buckets[bucket].size > largest)
      largest = buckets[bucket].size;
  }

  test_case("no peer is lost on the way");
  CHECK_INT(total_size, count);

  /* The point of the exercise is that a lookup only searches one bucket, so
     a hash that piled everything into one would defeat it. The input and the
     hash are both fixed, so this is not a matter of luck. */
  test_case("and they are spread over the buckets rather than piled up");
  CHECK_INT(empty, 0);
  CHECK(largest < count / 2);

  vector_clean_list(peers.data, peers.size);
}

static void case_redistribute_sorts_each_bucket(void) {
  const size_t count = 1000;
  ot_vector    peers;
  size_t       bucket, i, out_of_order = 0;
  ot_vector   *buckets;

  test_case("every bucket comes back sorted, so bsearch can be used on it");
  build_flat_vector(&peers, count);
  CHECK(peers.data != NULL);
  vector_redistribute_buckets(&peers, OT_PEER_SIZE4, count);
  CHECK_INT(OT_VECTOR_HASBUCKETS(&peers), 1);

  buckets = peers.data;
  for (bucket = 0; bucket < peers.size; ++bucket)
    for (i = 1; i < buckets[bucket].size; ++i) {
      const uint8_t *prev = (uint8_t *)buckets[bucket].data + (i - 1) * OT_PEER_SIZE4;
      const uint8_t *next = (uint8_t *)buckets[bucket].data + i * OT_PEER_SIZE4;

      if (memcmp(prev, next, OT_PEER_COMPARE_SIZE4) >= 0)
        ++out_of_order;
    }
  CHECK_INT(out_of_order, 0);

  vector_clean_list(peers.data, peers.size);
}

static void case_redistribute_below_threshold(void) {
  ot_vector peers;

  test_case("a small peer list is left flat");
  build_flat_vector(&peers, 100);
  CHECK(peers.data != NULL);
  vector_redistribute_buckets(&peers, OT_PEER_SIZE4, 100);
  CHECK_INT(OT_VECTOR_HASBUCKETS(&peers), 0);
  CHECK_INT(peers.size, 100);
  free(peers.data);
}

/* ------------------------------------- the searches for torrents and peers */

static void build_torrents(ot_vector *torrents, int skewed, uint32_t *seed) {
  int i, exactmatch;

  memset(torrents, 0, sizeof(*torrents));
  for (i = 0; i < 3000; ++i) {
    ot_hash     hash;
    ot_torrent *slot;
    size_t      j;

    for (j = 0; j < sizeof(hash); ++j)
      hash[j] = (uint8_t)((*seed = *seed * 1103515245u + 12345u) >> 16);
    /* Everything in one spot, some of it telling apart late */
    if (skewed)
      memset(hash + 1, 0xff, i % 2 ? 6 : 14);
    if (!(slot = vector_find_or_insert_torrent(torrents, hash, &exactmatch)))
      return;
    if (!exactmatch) {
      memset(slot, 0, sizeof(*slot));
      memcpy(slot->hash, hash, sizeof(hash));
    }
  }
}

/* Whatever the shortcut does, it has to agree with the plain binary search */
static void case_torrents_are_found_like_by_binary_search(void) {
  int      skewed, i;
  uint32_t seed = 4711;

  test_case("torrents are found, or placed, where a binary search says");
  for (skewed = 0; skewed < 2; ++skewed) {
    ot_vector   torrents;
    ot_torrent *all;
    size_t      n;

    build_torrents(&torrents, skewed, &seed);
    all = torrents.data;
    CHECK(torrents.size > 1000);
    for (n = 1; n < torrents.size; ++n)
      CHECK(memcmp(all[n - 1].hash, all[n].hash, sizeof(ot_hash)) < 0);

    for (n = 0; n < torrents.size; ++n)
      for (i = -1; i < 2; ++i) {
        ot_hash hash;
        int     exact, wanted;
        void   *found;

        memcpy(hash, all[n].hash, sizeof(hash));
        hash[19] = (uint8_t)(hash[19] + i);
        found    = vector_binary_search(hash, all, torrents.size, sizeof(ot_torrent), OT_HASH_COMPARE_SIZE, &wanted);
        CHECK_PTR(vector_find_torrent(&torrents, hash, &exact), found);
        CHECK_INT(!!exact, !!wanted);
      }
    free(torrents.data);
  }
}

static void case_peers_are_kept_in_order(size_t peer_size) {
  const size_t compare_size = OT_PEER_COMPARE_SIZE_FROM_PEER_SIZE(peer_size);
  ot_vector    peers        = {NULL, 0, 0};
  uint32_t     seed         = 42;
  size_t       i, unique = 0;
  int          exactmatch;

  for (i = 0; i < 2000; ++i) {
    ot_peer6 peer;
    ot_peer *slot;
    int      wanted;

    /* Few enough values for some to come twice, and bytes on either side of
       the sign bit */
    memset(peer, 0xff, sizeof(peer));
    peer[0]                = (uint8_t)((seed = seed * 1103515245u + 12345u) >> 16);
    peer[compare_size - 1] = (uint8_t)((seed = seed * 1103515245u + 12345u) >> 29);
    vector_binary_search(peer, peers.data, peers.size, peer_size, compare_size, &wanted);
    slot = vector_find_or_insert_peer(&peers, peer, peer_size, &exactmatch);
    CHECK(slot != NULL);
    CHECK_INT(!!exactmatch, !!wanted);
    unique += !exactmatch;
    memcpy(slot, peer, peer_size);
  }
  CHECK_INT(peers.size, unique);
  CHECK(unique < 2000);
  for (i = 1; i < peers.size; ++i)
    CHECK(memcmp((ot_peer *)peers.data + (i - 1) * peer_size, (ot_peer *)peers.data + i * peer_size, compare_size) < 0);

  while (peers.size) {
    ot_peer6 peer;

    memcpy(peer, (ot_peer *)peers.data + peers.size / 2 * peer_size, peer_size);
    CHECK(vector_remove_peer(&peers, peer, peer_size) != 0);
    CHECK_INT(vector_remove_peer(&peers, peer, peer_size), 0);
    --unique;
    CHECK_INT(peers.size, unique);
  }
}

/* What comes out of a list of buckets is in the order of their hashes */
static void case_vector_from_peers(size_t peer_size) {
  static const size_t counts[] = {0, 1, 7, 8, 9, OT_PEER_BUCKET_MINCOUNT, OT_PEER_BUCKET_MINCOUNT + 1, 5000};
  size_t              i, j;

  for (i = 0; i < sizeof(counts) / sizeof(*counts); ++i) {
    uint8_t  *peers  = calloc(counts[i] + 1, peer_size);
    ot_vector vector = {NULL, 0, 0};
    size_t    found  = 0;

    for (j = 0; j < counts[i]; ++j) {
      uint32_t scrambled = (uint32_t)j * 2654435761u;
      memcpy(peers + j * peer_size, &scrambled, sizeof(scrambled));
    }
    CHECK_INT(vector_from_peers(&vector, peers, counts[i], peer_size), 0);
    CHECK_INT(vector_peer_count(&vector), counts[i]);
    CHECK_INT(OT_VECTOR_HASBUCKETS(&vector) != 0, counts[i] > OT_PEER_BUCKET_MINCOUNT);
    for (j = 0; j < counts[i]; ++j)
      found += vector_remove_peer(&vector, peers + j * peer_size, peer_size) != 0;
    CHECK_INT(found, counts[i]);
    CHECK_INT(vector_peer_count(&vector), 0);
    if (OT_VECTOR_HASBUCKETS(&vector))
      vector_clean_list(vector.data, vector.size);
    else
      free(vector.data);
    free(peers);
  }
}

static void case_peers_of_both_families(void) {
  test_case("lists of peers are made of any number of them, in any order");
  case_vector_from_peers(OT_PEER_SIZE4);
  case_vector_from_peers(OT_PEER_SIZE6);

  test_case("v4 peers are kept in order and found again");
  case_peers_are_kept_in_order(OT_PEER_SIZE4);
  test_case("and so are v6 peers");
  case_peers_are_kept_in_order(OT_PEER_SIZE6);
}

void test_vector(void) {
  case_search_finds_member();
  case_search_finds_first_and_last();
  case_search_insert_position();
  case_search_past_the_end();
  case_search_empty();
  case_insert_keeps_order();
  case_insert_peer_into_empty_vector();
  case_insert_finds_existing();
  case_insert_compare_prefix();
  case_redistribute_holds_every_peer();
  case_redistribute_sorts_each_bucket();
  case_redistribute_below_threshold();
  case_torrents_are_found_like_by_binary_search();
  case_peers_of_both_families();
}
