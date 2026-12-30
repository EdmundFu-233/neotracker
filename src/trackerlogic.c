/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

/* System */
#include <arpa/inet.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


/* Opentracker */
#include "ot_accesslist.h"
#include "ot_clean.h"
#include "ot_fmt.h"
#include "ot_fullscrape.h"
#include "ot_http.h"
#include "ot_ip.h"
#include "ot_limit.h"
#include "ot_livesync.h"
#include "ot_mutex.h"
#include "ot_workqueue.h"
#include "ot_random.h"
#include "ot_stats.h"
#include "ot_udp.h"
#include "ot_vector.h"
#include "trackerlogic.h"

/* Forward declaration */
static size_t return_peers_for_torrent(struct ot_workstruct *ws, ot_torrent *torrent, size_t amount, char *reply, PROTO_FLAG proto, ot_peer const *self);

int  g_announce_interval  = OT_CLIENT_REQUEST_INTERVAL;
int  g_announce_variation = OT_CLIENT_REQUEST_VARIATION;

void free_peer_vector(ot_vector *peer_vector) {
  if (OT_VECTOR_HASBUCKETS(peer_vector))
    vector_clean_list((ot_vector *)peer_vector->data, peer_vector->size);
  else
    free(peer_vector->data); /* free(NULL) on an absent family is fine */
}

void free_peerlist(ot_peerlist *peer_list) {
  if (!peer_list)
    return;
  free_peer_vector(&peer_list->peers6);
  free_peer_vector(&peer_list->peers4);
  free(peer_list);
}

/* How many minutes before this moment the torrent was last touched, which is
   what a state dump records. */
void add_torrent_from_saved_state(ot_hash const hash, ot_time age, size_t down_count) {
  int         exactmatch;
  ot_time     now = time_now_minutes();
  ot_torrent *torrent;
  ot_vector  *torrents_list;

  if (age > OT_TORRENT_TIMEOUT)
    return;

  torrents_list = mutex_bucket_lock_by_hash(hash);

  if (!accesslist_hashisvalid(hash)) {
    mutex_bucket_unlock_by_hash(hash, 0);
    return;
  }

  torrent = vector_find_or_insert_torrent(torrents_list, hash, &exactmatch);
  if (!torrent || exactmatch) {
    mutex_bucket_unlock_by_hash(hash, 0);
    return;
  }

  /* A restored torrent starts with no peers, carrying only its base and its
     download count until the first announce brings a family list to life */
  memset(torrent, 0, sizeof(ot_torrent));
  memcpy(torrent->hash, hash, sizeof(ot_hash));
  torrent->base       = now > age ? (uint32_t)(now - age) : 0;
  torrent->down_count = (uint32_t)down_count;

  mutex_bucket_unlock_by_hash(hash, 1);
}

#ifdef WANT_PEER_LIMITS
/* Somebody new, and there is no place left. Tell it who else is there, that
   costs nothing, but leave everything as it is. The bucket stays locked.
   Returns 0 if the peer may be added. */
static __attribute__((noinline)) int turn_away_peer(PROTO_FLAG proto, struct ot_workstruct *ws, ot_vector *torrents_list, size_t amount) {
  static ot_peerlist nobody;
  int                exactmatch;
  ot_torrent        *torrent, stranger = {.peer_list = &nobody};
  size_t             peer_size; /* initialized in next line */
  ot_peer const     *peer = peer_from_peer6(&ws->peer, &peer_size);

  if (limit_admits_anybody(peer, peer_size))
    return 0;

  torrent = vector_find_torrent(torrents_list, *ws->hash, &exactmatch);
  if (exactmatch) {
    /* A peer that has timed out has to queue up again */
    clean_single_torrent(torrent);
    if (torrent->peer_list && vector_has_peer(peer_size == OT_PEER_SIZE6 ? &torrent->peer_list->peers6 : &torrent->peer_list->peers4, peer, peer_size))
      return 0;
  }
  if (limit_admits(peer, peer_size, !exactmatch))
    return 0;

  if (exactmatch) {
    stranger.down_count = torrent->down_count;
    if (torrent->peer_list)
      stranger.peer_list = torrent->peer_list;
  }
  ws->reply_size = proto == FLAG_MCA ? 0 : return_peers_for_torrent(ws, &stranger, amount, ws->reply, proto, NULL);
  return 1;
}
#endif

size_t add_peer_to_torrent_and_return_peers(PROTO_FLAG proto, struct ot_workstruct *ws, size_t amount) {
  int            exactmatch, delta_torrentcount = 0, completed = 0, delta_seeds = 0;
  ot_torrent    *torrent;
  ot_peer       *peer_dest;
  ot_vector     *torrents_list = mutex_bucket_lock_by_hash(*ws->hash);
  ot_peerlist   *peer_list;
  size_t         peer_size; /* initialized in next line */
  ot_peer const *peer_src = peer_from_peer6(&ws->peer, &peer_size);

  if (!accesslist_hashisvalid(*ws->hash)) {
    mutex_bucket_unlock_by_hash(*ws->hash, 0);
    if (proto == FLAG_TCP) {
      const char invalid_hash[] = "d14:failure reason63:Requested download is not authorized for use with this tracker.e";
      memcpy(ws->reply, invalid_hash, strlen(invalid_hash));
      return strlen(invalid_hash);
    }
    if (proto == FLAG_UDP) {
      char *r = ws->reply;
      pack_uint32(&r, OT_CLIENT_REJECT_INTERVAL_RANDOM);
      pack_uint32(&r, 0);
      pack_uint32(&r, 0);
      return r - ws->reply;
    }
    return 0;
  }

#ifdef WANT_PEER_LIMITS
  if (limits_in_use() && turn_away_peer(proto, ws, torrents_list, amount)) {
    mutex_bucket_unlock_by_hash(*ws->hash, 0);
    return ws->reply_size;
  }
#endif

  torrent = vector_find_or_insert_torrent(torrents_list, *ws->hash, &exactmatch);
  if (!torrent) {
    mutex_bucket_unlock_by_hash(*ws->hash, 0);
    return 0;
  }

  if (!exactmatch) {
    /* Create a new torrent entry, then */
    memset(torrent, 0, sizeof(ot_torrent));
    memcpy(torrent->hash, *ws->hash, sizeof(ot_hash));
    delta_torrentcount = 1;
  } else
    clean_single_torrent(torrent);

  torrent->base = time_now_minutes();

  /* The peerlist, holding both families, is created on the first peer */
  if (!torrent->peer_list && !(torrent->peer_list = calloc(1, sizeof(ot_peerlist)))) {
    if (delta_torrentcount)
      vector_remove_torrent(torrents_list, torrent);
    mutex_bucket_unlock_by_hash(*ws->hash, 0);
    return 0;
  }
  peer_list = torrent->peer_list;

  /* Check for peer in its family's vector */
  peer_dest = vector_find_or_insert_peer(peer_size == OT_PEER_SIZE6 ? &peer_list->peers6 : &peer_list->peers4, peer_src, peer_size, &exactmatch);
  if (!peer_dest) {
    mutex_bucket_unlock_by_hash(*ws->hash, delta_torrentcount);
    return 0;
  }

  /* Tell peer that it's fresh */
  OT_PEERTIME(ws->peer, OT_PEER_SIZE6) = 0;

  /* Sanitize flags: Whoever claims to have completed download, must be a seeder */
  if ((OT_PEERFLAG(ws->peer) & (PEER_FLAG_COMPLETED | PEER_FLAG_SEEDING)) == PEER_FLAG_COMPLETED)
    OT_PEERFLAG(ws->peer) ^= PEER_FLAG_COMPLETED;

  /* If we hadn't had a match create peer there */
  if (!exactmatch) {

#ifdef WANT_SYNC_LIVE
    if (proto == FLAG_MCA)
      OT_PEERFLAG(ws->peer) |= PEER_FLAG_FROM_SYNC;
    else
      livesync_tell(ws);
#endif

    if (OT_PEERFLAG(ws->peer) & PEER_FLAG_COMPLETED) {
      torrent->down_count++;
      completed = 1; /* the event, which may syslog, is issued after unlock */
    }
    if (OT_PEERFLAG(ws->peer) & PEER_FLAG_SEEDING)
      delta_seeds = 1;

  } else {
    stats_issue_event(ws, EVENT_RENEW, 0, OT_PEERTIME(peer_dest, peer_size));
#ifdef WANT_SPOT_WOODPECKER
    if ((OT_PEERTIME(peer_dest, peer_size) > 0) && (OT_PEERTIME(peer_dest, peer_size) < 20))
      stats_issue_event(ws, EVENT_WOODPECKER, 0, (uintptr_t)&ws->peer);
#endif
#ifdef WANT_SYNC_LIVE
    /* Won't live sync peers that come back too fast. Only exception:
       fresh "completed" reports */
    if (proto != FLAG_MCA) {
      if (OT_PEERTIME(peer_dest, peer_size) > OT_CLIENT_SYNC_RENEW_BOUNDARY ||
          (!(OT_PEERFLAG_D(peer_dest, peer_size) & PEER_FLAG_COMPLETED) && (OT_PEERFLAG(ws->peer) & PEER_FLAG_COMPLETED)))
        livesync_tell(ws);
    }
#endif

    if ((OT_PEERFLAG_D(peer_dest, peer_size) & PEER_FLAG_SEEDING) && !(OT_PEERFLAG(ws->peer) & PEER_FLAG_SEEDING))
      delta_seeds = -1;
    if (!(OT_PEERFLAG_D(peer_dest, peer_size) & PEER_FLAG_SEEDING) && (OT_PEERFLAG(ws->peer) & PEER_FLAG_SEEDING))
      delta_seeds = 1;
    if (!(OT_PEERFLAG_D(peer_dest, peer_size) & PEER_FLAG_COMPLETED) && (OT_PEERFLAG(ws->peer) & PEER_FLAG_COMPLETED)) {
      torrent->down_count++;
      completed = 1; /* the event, which may syslog, is issued after unlock */
    }
    if (OT_PEERFLAG_D(peer_dest, peer_size) & PEER_FLAG_COMPLETED)
      OT_PEERFLAG(ws->peer) |= PEER_FLAG_COMPLETED;
  }

  peer_list->seed_count += delta_seeds;
  mutex_bucket_count_peers(*ws->hash, !exactmatch, delta_seeds);
  if (!exactmatch)
    limit_count_ip(peer_src, peer_size, 1);

  memcpy(peer_dest, peer_src, peer_size);
#ifdef WANT_SYNC
  if (proto == FLAG_MCA) {
    mutex_bucket_unlock_by_hash(*ws->hash, delta_torrentcount);
    if (completed)
      stats_issue_event(ws, EVENT_COMPLETED, 0, 0);
    return 0;
  }
#endif

  ws->reply_size = return_peers_for_torrent(ws, torrent, amount, ws->reply, proto, peer_dest);
  mutex_bucket_unlock_by_hash(*ws->hash, delta_torrentcount);

  /* Issued after bucket unlock, so a slow syslog cannot stall the bucket */
  if (completed)
    stats_issue_event(ws, EVENT_COMPLETED, 0, 0);
  return ws->reply_size;
}

/* Leechers fill the reply from the front, seeders from the back. The peer is
   stored at both ends of the gap and only one of them moves, because a branch
   on the seeding flag would be mispredicted half of the time. */
static inline void return_peer(ot_peer const *peer, size_t peer_size, char **front, char **back) {
  size_t compare_size = OT_PEER_COMPARE_SIZE_FROM_PEER_SIZE(peer_size);
  size_t seeding      = !!(OT_PEERFLAG_D(peer, peer_size) & PEER_FLAG_SEEDING);

  memcpy(*front, peer, compare_size);
  memcpy(*back - compare_size, peer, compare_size);
  *front += compare_size * (1 - seeding);
  *back  -= compare_size * seeding;
}

/* Copies of a constant size are single instructions, so tell the compiler that
   there are only two sizes */
#define RETURN_PEER(peer, peer_size, front, back)                                                                                                              \
  do {                                                                                                                                                         \
    if ((peer_size) == OT_PEER_SIZE4)                                                                                                                          \
      return_peer((peer), OT_PEER_SIZE4, (front), (back));                                                                                                     \
    else                                                                                                                                                       \
      return_peer((peer), OT_PEER_SIZE6, (front), (back));                                                                                                     \
  } while (0)

static void return_peers_range(ot_peer const *peers, ot_peer const *end, size_t peer_size, char **front, char **back) {
  for (; peers < end; peers += peer_size)
    RETURN_PEER(peers, peer_size, front, back);
}

/* Everybody there is, except for who can be of no use to the peer that asks:
   itself, which most torrents have nobody besides, and other seeders if it is
   a seeder. self points to it in the vector, and is NULL if it is of the other
   family. */
static size_t return_peers_all(ot_vector *peer_vector, size_t peer_size, size_t peer_count, ot_peer const *self, int seeding, char *reply) {
  size_t       bucket, num_buckets = 1;
  ot_vector   *bucket_list  = peer_vector;
  size_t       compare_size = OT_PEER_COMPARE_SIZE_FROM_PEER_SIZE(peer_size);
  char        *front        = reply;
  char        *back         = reply + compare_size * (peer_count - (self != NULL));
  size_t       result       = back - front;

  if (OT_VECTOR_HASBUCKETS(peer_vector)) {
    num_buckets = bucket_list->size;
    bucket_list = (ot_vector *)bucket_list->data;
  }

  for (bucket = 0; bucket < num_buckets; ++bucket) {
    ot_peer const *peers = bucket_list[bucket].data;
    ot_peer const *end   = peers + bucket_list[bucket].size * peer_size;

    if (seeding) {
      /* Written over by the next one unless it is a leecher */
      for (; peers < end; peers += peer_size) {
        memcpy(front, peers, compare_size);
        front += compare_size * !(OT_PEERFLAG_D(peers, peer_size) & PEER_FLAG_SEEDING);
      }
    } else if (self >= peers && self < end) {
      return_peers_range(peers, self, peer_size, &front, &back);
      return_peers_range(self + peer_size, end, peer_size, &front, &back);
    } else
      return_peers_range(peers, end, peer_size, &front, &back);
  }
  return seeding ? (size_t)(front - reply) : result;
}

static size_t return_peers_selection(struct ot_workstruct *ws, ot_vector *peer_vector, size_t peer_size, size_t amount, size_t peer_count, char *reply) {
  size_t       bucket_offset, bucket_index = 0, num_buckets = 1;
  ot_vector   *bucket_list  = peer_vector;
  unsigned int shifted_pc   = peer_count;
  unsigned int shifted_step = 0;
  unsigned int shift        = 0;
  size_t       compare_size = OT_PEER_COMPARE_SIZE_FROM_PEER_SIZE(peer_size);
  size_t       result       = compare_size * amount;
  char        *r_end        = reply + result;

  if (OT_VECTOR_HASBUCKETS(peer_vector)) {
    num_buckets = bucket_list->size;
    bucket_list = (ot_vector *)bucket_list->data;
  }

  /* Make fixpoint arithmetic as exact as possible */
#define MAXPRECBIT (1 << (8 * sizeof(int) - 3))
  while (!(shifted_pc & MAXPRECBIT)) {
    shifted_pc <<= 1;
    shift++;
  }
  shifted_step = shifted_pc / amount;
#undef MAXPRECBIT

  /* Initialize somewhere in the middle of peers so that
   fixpoint's aliasing doesn't alway miss the same peers */
  bucket_offset = random_below(ws, peer_count);

  while (amount--) {
    ot_peer *peer;

    /* This is the aliased, non shifted range, next value may fall into */
    unsigned int diff  = (((amount + 1) * shifted_step) >> shift) - ((amount * shifted_step) >> shift);
    bucket_offset     += 1 + random_below(ws, diff);

    while (bucket_offset >= bucket_list[bucket_index].size) {
      bucket_offset -= bucket_list[bucket_index].size;
      if (++bucket_index == num_buckets)
        bucket_index = 0;
    }
    peer = (ot_peer*)bucket_list[bucket_index].data + peer_size * bucket_offset;
    RETURN_PEER(peer, peer_size, &reply, &r_end);
  }
  return result;
}

static size_t return_peers_for_torrent_udp(struct ot_workstruct *ws, ot_torrent *torrent, size_t amount, char *reply, ot_peer const *self) {
  char        *r          = reply;
  size_t       peer_size  = peer_size_from_peer6(&ws->peer);
  ot_peerlist *peer_list  = torrent->peer_list;
  ot_vector   *family     = peer_size == OT_PEER_SIZE6 ? &peer_list->peers6 : &peer_list->peers4;
  size_t       list_count = vector_peer_count(family);
  size_t       peer_count = torrent_peer_count(torrent);
  size_t       seed_count = torrent_seed_count(torrent);

  if (amount > list_count)
    amount = list_count;

  pack_uint32(&r, OT_CLIENT_REQUEST_INTERVAL_RANDOM);
  pack_uint32(&r, peer_count - seed_count);
  pack_uint32(&r, seed_count);

  if (amount) {
    /* The peer itself is left out, so one more than was asked for is fine */
    if (amount + (self != NULL) >= list_count)
      r += return_peers_all(family, peer_size, list_count, self, OT_PEERFLAG(ws->peer) & PEER_FLAG_SEEDING, r);
    else
      r += return_peers_selection(ws, family, peer_size, amount, list_count, r);
  }
  return r - reply;
}

/* The peers of one family as a bencoded string. Its length comes first but is
   only known afterwards, so leave some room and close the gap. */
static void return_peers_bencoded(struct ot_workstruct *ws, ot_vector *family, size_t peer_size, size_t amount, size_t count, ot_peer const *self, char **r,
                                  const char *r_end) {
  enum { ROOM = 16 }; /* for "6:peers6", up to five digits and a colon */
  char  *peers = *r + ROOM;
  size_t size;

  if (!amount)
    return;
  if (amount == count)
    size = return_peers_all(family, peer_size, count, self, OT_PEERFLAG(ws->peer) & PEER_FLAG_SEEDING, peers);
  else
    size = return_peers_selection(ws, family, peer_size, amount, count, peers);

  fmt_append(r, r_end, "%s%zd:", peer_size == OT_PEER_SIZE6 ? PEERS_BENCODED6 : PEERS_BENCODED4, size);
  memmove(*r, peers, size);
  *r += size;
}

static size_t return_peers_for_torrent_tcp(struct ot_workstruct *ws, ot_torrent *torrent, size_t amount, char *reply, ot_peer const *self) {
  int         self_is_v6 = peer_size_from_peer6(&ws->peer) == OT_PEER_SIZE6;
  char       *r          = reply;
  const char *r_end      = ws->outbuf + G_OUTBUF_SIZE;
  int         erval      = OT_CLIENT_REQUEST_INTERVAL_RANDOM;
  ot_peerlist *peer_list = torrent->peer_list;
  size_t      count6     = vector_peer_count(&peer_list->peers6);
  size_t      count4     = vector_peer_count(&peer_list->peers4);
  size_t      seed_count = peer_list->seed_count;
  size_t      down_count = torrent->down_count;
  size_t      peer_count = count6 + count4 - seed_count;

  /* Simple case: amount of peers in both lists is less than requested, here we return all results */
  size_t amount_v4  = count4;
  size_t amount_v6  = count6;

  /* Complex case: both lists have more than enough entries and we need to split between v4 and v6 clients */
  if (amount_v4 + amount_v6 > amount) {
    size_t       amount_left, percent_v6 = 0, percent_v4 = 0, left_v6, left_v4;
    const size_t SCALE = 1024;

    /* If possible, fill at least a quarter of peer from each family */
    if (amount / 4 <= amount_v4)
      amount_v4 = amount / 4;
    if (amount / 4 <= amount_v6)
      amount_v6 = amount / 4;

    /* Fill the rest according to which family's pool provides more peers */
    amount_left = amount - (amount_v4 + amount_v6);

    left_v4     = count4 - amount_v4;
    left_v6     = count6 - amount_v6;

    if (left_v4 + left_v6) {
      percent_v4 = (SCALE * left_v4) / (left_v4 + left_v6);
      percent_v6 = (SCALE * left_v6) / (left_v4 + left_v6);
    }

    amount_v4 += (amount_left * percent_v4) / SCALE;
    amount_v6 += (amount_left * percent_v6) / SCALE;

    /* Integer division rounding can leave out a peer */
    if (amount_v4 + amount_v6 < amount && amount_v6 < count6)
      ++amount_v6;
    if (amount_v4 + amount_v6 < amount && amount_v4 < count4)
      ++amount_v4;
  }

  fmt_append(&r, r_end, "d8:completei%zde10:downloadedi%zde10:incompletei%zde8:intervali%ie12:min intervali%ie", seed_count, down_count, peer_count, erval,
             erval / 2);

  return_peers_bencoded(ws, &peer_list->peers4, OT_PEER_SIZE4, amount_v4, count4, self_is_v6 ? NULL : self, &r, r_end);
  return_peers_bencoded(ws, &peer_list->peers6, OT_PEER_SIZE6, amount_v6, count6, self_is_v6 ? self : NULL, &r, r_end);

  fmt_append(&r, r_end, "e");

  return r - reply;
}

/* Compiles a list of random peers for a torrent
 * Reply must have enough space to hold:
 * 92 + 6 * amount bytes for TCP/IPv4
 * 92 + 18 * amount bytes for TCP/IPv6
 * 12 + 6 * amount bytes for UDP/IPv4
 * 12 + 18 * amount bytes for UDP/IPv6
 * Leaves out self, the peer that asks, unless it comes up in a selection from
 * a swarm larger than amount
 */
static size_t return_peers_for_torrent(struct ot_workstruct *ws, ot_torrent *torrent, size_t amount, char *reply, PROTO_FLAG proto, ot_peer const *self) {
  return proto == FLAG_TCP ? return_peers_for_torrent_tcp(ws, torrent, amount, reply, self) : return_peers_for_torrent_udp(ws, torrent, amount, reply, self);
}

/* Fetches scrape info for a specific torrent */
size_t return_udp_scrape_for_torrent(ot_hash const hash, char *reply) {
  int         exactmatch, delta_torrentcount = 0;
  ot_vector  *torrents_list = mutex_bucket_lock_by_hash(hash);
  ot_torrent *torrent       = vector_find_torrent(torrents_list, hash, &exactmatch);

  uint32_t    seeders = 0, completed = 0, leechers = 0;
  char       *r = reply;

  if (exactmatch) {
    if (clean_single_torrent(torrent)) {
      vector_remove_torrent(torrents_list, torrent);
      delta_torrentcount = -1;
    } else {
      seeders   = torrent_seed_count(torrent);
      completed = torrent->down_count;
      leechers  = torrent_peer_count(torrent) - torrent_seed_count(torrent);
    }
  }
  mutex_bucket_unlock_by_hash(hash, delta_torrentcount);

  pack_uint32(&r, seeders);
  pack_uint32(&r, completed);
  pack_uint32(&r, leechers);
  return r - reply;
}

/* Fetches scrape info for a specific torrent */
void return_tcp_scrape_for_torrent(ot_hash const *hash_list, size_t amount, char **reply, const char *reply_end) {
  int    exactmatch;
  size_t i;

  fmt_append(reply, reply_end, "d5:filesd");

  for (i = 0; i < amount; ++i) {
    int            delta_torrentcount = 0;
    ot_hash const *hash               = hash_list + i;
    ot_vector     *torrents_list      = mutex_bucket_lock_by_hash(*hash);
    ot_torrent    *torrent            = vector_find_torrent(torrents_list, *hash, &exactmatch);

    if (exactmatch) {
      if (clean_single_torrent(torrent)) {
        vector_remove_torrent(torrents_list, torrent);
        delta_torrentcount = -1;
      } else {
        fmt_append(reply, reply_end, "20:");
        fmt_bytes(reply, reply_end, hash, sizeof(ot_hash));
        size_t seed_count = torrent_seed_count(torrent);
        size_t peer_count = torrent_peer_count(torrent);
        fmt_append(reply, reply_end, "d8:completei%zde10:downloadedi%zde10:incompletei%zdee", seed_count, (size_t)torrent->down_count, peer_count - seed_count);
      }
    }
    mutex_bucket_unlock_by_hash(*hash, delta_torrentcount);
  }

  fmt_append(reply, reply_end, "ee");
}

size_t remove_peer_from_torrent(PROTO_FLAG proto, struct ot_workstruct *ws) {
  int            exactmatch;
  ot_vector     *torrents_list = mutex_bucket_lock_by_hash(*ws->hash);
  ot_torrent    *torrent = vector_find_torrent(torrents_list, *ws->hash, &exactmatch);
  size_t         peer_size; /* initialized in next line */
  ot_peer const *peer_src   = peer_from_peer6(&ws->peer, &peer_size);
  size_t         peer_count = 0, seed_count = 0;

#ifdef WANT_SYNC_LIVE
  if (proto != FLAG_MCA) {
    OT_PEERFLAG(ws->peer) |= PEER_FLAG_STOPPED;
    livesync_tell(ws);
  }
#endif

  if (exactmatch && torrent->peer_list) {
    ot_vector *family = peer_size == OT_PEER_SIZE6 ? &torrent->peer_list->peers6 : &torrent->peer_list->peers4;
    int        removed = vector_remove_peer(family, peer_src, peer_size);

    if (removed) {
      torrent->peer_list->seed_count -= removed == 2;
      mutex_bucket_count_peers(*ws->hash, -1, -(removed == 2));
      limit_count_ip(peer_src, peer_size, -1);
    }

    peer_count = torrent_peer_count(torrent);
    seed_count = torrent_seed_count(torrent);
  }

  if (proto == FLAG_TCP) {
    int   erval = OT_CLIENT_REQUEST_INTERVAL_RANDOM;
    char *r     = ws->reply;

    fmt_append(&r, ws->outbuf + G_OUTBUF_SIZE, "d8:completei%zde10:incompletei%zde8:intervali%ie12:min intervali%ie%s0:e", seed_count, peer_count - seed_count,
               erval, erval / 2, peer_size == OT_PEER_SIZE6 ? PEERS_BENCODED6 : PEERS_BENCODED4);
    ws->reply_size = r - ws->reply;
  }

  /* Handle UDP reply */
  if (proto == FLAG_UDP) {
    char *r = ws->reply;
    pack_uint32(&r, OT_CLIENT_REQUEST_INTERVAL_RANDOM);
    pack_uint32(&r, peer_count - seed_count);
    pack_uint32(&r, seed_count);
    ws->reply_size = r - ws->reply;
  }

  mutex_bucket_unlock_by_hash(*ws->hash, 0);
  return ws->reply_size;
}

void iterate_all_torrents(int (*for_each)(ot_torrent *torrent, uintptr_t data), uintptr_t data) {
  size_t bucket, j;

  for (bucket = 0; bucket < OT_BUCKET_COUNT; ++bucket) {
    ot_vector  *torrents_list = mutex_bucket_lock(bucket);
    ot_torrent *torrents      = (ot_torrent *)(torrents_list->data);

    for (j = 0; j < torrents_list->size; ++j)
      if (for_each(torrents + j, data))
        break;

    mutex_bucket_unlock(bucket, 0);
    if (!g_opentracker_running)
      return;
  }
}

ot_peer *peer_from_peer6(ot_peer6 *peer, size_t *peer_size) {
  ot_ip6 *ip = (ot_ip6 *)peer;
  if (!ip_is_v4mapped(ip)) {
    *peer_size = OT_PEER_SIZE6;
    return (ot_peer *)peer;
  }
  *peer_size = OT_PEER_SIZE4;
  return (ot_peer *)(((uint8_t *)peer) + 12);
}

size_t peer_size_from_peer6(ot_peer6 *peer) {
  ot_ip6 *ip = (ot_ip6 *)peer;
  if (!ip_is_v4mapped(ip))
    return OT_PEER_SIZE6;
  return OT_PEER_SIZE4;
}

#ifdef _DEBUG_RANDOMTORRENTS
void trackerlogic_add_random_torrents(size_t amount) {
  struct ot_workstruct ws;
  memset(&ws, 0, sizeof(ws));

  ws.inbuf  = malloc(G_INBUF_SIZE);
  ws.outbuf = malloc(G_OUTBUF_SIZE);
  ws.reply  = ws.outbuf;
  ws.hash   = (ot_hash *)ws.inbuf;

  while (amount--) {
    random_bytes(ws.hash, sizeof(ot_hash));
    random_bytes(&ws.peer, sizeof(ws.peer));

    OT_PEERFLAG(ws.peer) &= PEER_FLAG_SEEDING | PEER_FLAG_COMPLETED | PEER_FLAG_STOPPED;

    add_peer_to_torrent_and_return_peers(FLAG_TCP, &ws, 1);
  }

  free(ws.inbuf);
  free(ws.outbuf);
}
#endif

void exerr(const char *message) {
  fprintf(stderr, "%s\n", message);
  exit(111);
}

void trackerlogic_init(void) {
  g_tracker_id = random_uint32();

  if (!g_stats_path)
    g_stats_path = "stats";
  g_stats_path_len = strlen(g_stats_path);

  /* Initialise background worker threads */
  mutex_init();
  limit_init();
  workqueue_init();
  clean_init();
  fullscrape_init();
  accesslist_init();
  stats_init();
}

/* Live sync reads whole packets rather than requests and wants a larger
   inbuf than the request path does, hence the size. */
int workstruct_init(struct ot_workstruct *ws, size_t inbuf_size) {
  memset(ws, 0, sizeof(*ws));
  ws->inbuf  = malloc(inbuf_size);
  ws->outbuf = malloc(G_OUTBUF_SIZE);
#ifdef _DEBUG_HTTPERROR
  ws->debugbuf = malloc(G_DEBUGBUF_SIZE);
#endif
  if (!ws->inbuf || !ws->outbuf) {
    free(ws->inbuf);
    free(ws->outbuf);
#ifdef _DEBUG_HTTPERROR
    free(ws->debugbuf);
#endif
    return -1;
  }

  /* Picking which peers to hand out starts here, so two workers seeded alike
     would hand out alike */
  random_bytes(&ws->random_state, sizeof(ws->random_state));

  stats_counters_register(ws);
  return 0;
}

void workstruct_deinit(struct ot_workstruct *ws) {
  /* The tally goes to the global before this struct goes out of scope */
  stats_counters_retire(ws);

  free(ws->udp_batch);
#ifdef WANT_RESTRICT_STATS
  free(ws->sources);
#endif
  free(ws->inbuf);
  free(ws->outbuf);
#ifdef _DEBUG_HTTPERROR
  free(ws->debugbuf);
#endif
}

void trackerlogic_deinit(void) {
  size_t bucket, j;

  clean_deinit();
  stats_deinit();
  accesslist_deinit();
  fullscrape_deinit();

  /* Free all torrents... */
  for (bucket = 0; bucket < OT_BUCKET_COUNT; ++bucket) {
    ot_vector *torrents_list      = mutex_bucket_lock(bucket);
    int        delta_torrentcount = 0;
    if (torrents_list->size) {
      for (j = 0; j < torrents_list->size; ++j) {
        ot_torrent *torrent = ((ot_torrent *)(torrents_list->data)) + j;
        free_peerlist(torrent->peer_list);
        delta_torrentcount -= 1;
      }
      free(torrents_list->data);
    }
    mutex_bucket_unlock(bucket, delta_torrentcount);
  }

  /* Release mutexes */
  workqueue_deinit();
  mutex_deinit();
  limit_deinit();
}
