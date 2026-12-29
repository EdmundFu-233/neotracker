/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

#ifndef OT_TRACKERLOGIC_H__
#define OT_TRACKERLOGIC_H__

#include <arpa/inet.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>

typedef uint8_t ot_hash[20];
typedef time_t  ot_time;
typedef char    ot_ip6[16];
typedef struct {
  ot_ip6 address;
  int    bits;
} ot_net;
/* List of peers should fit in a single UDP packet (around 1200 bytes) */
#define OT_MAX_PEERS_UDP6               66
#define OT_MAX_PEERS_UDP4               200

#define OT_IP_SIZE6                     16
#define OT_IP_SIZE4                     4
#define OT_PORT_SIZE                    2
#define OT_FLAG_SIZE                    1
#define OT_TIME_SIZE                    1

/* Some tracker behaviour tunable */
#ifndef OT_CLIENT_TIMEOUT
#define OT_CLIENT_TIMEOUT               30
#endif
#ifndef OT_CLIENT_TIMEOUT_CHECKINTERVAL
#define OT_CLIENT_TIMEOUT_CHECKINTERVAL 10
#endif
#define OT_CLIENT_TIMEOUT_SEND          (60 * 15)
#define OT_CLIENT_REQUEST_INTERVAL      (60 * 30)
#define OT_CLIENT_REQUEST_VARIATION     (60 * 6)
#define OT_CLIENT_REJECT_INTERVAL       (60 * 120)

/* When clients are asked to come back, in seconds, and the width of the range
   this is spread over. Default to the first two of the above and are set, in
   minutes, by tracker.announce_interval and tracker.announce_jitter, which is
   half the width. */
extern int g_announce_interval;
extern int g_announce_variation;
#define OT_ANNOUNCE_INTERVAL_MAX        120 /* minutes */

#define OT_TORRENT_TIMEOUT_HOURS        24
#define OT_TORRENT_TIMEOUT              (60 * OT_TORRENT_TIMEOUT_HOURS)

/* How long a torrent kept only for its download count, with no peers in either
   family, is held, in minutes. Defaults to OT_TORRENT_TIMEOUT and is lowered by
   tracker.empty_torrent_timeout. */
extern ot_time g_empty_torrent_timeout;

#define OT_CLIENT_REQUEST_INTERVAL_RANDOM                                                                                                                      \
  (g_announce_interval - g_announce_variation / 2 + (int)random_below(ws, (uint32_t)g_announce_variation))
#define OT_CLIENT_REJECT_INTERVAL_RANDOM                                                                                                                       \
  (OT_CLIENT_REJECT_INTERVAL - OT_CLIENT_REQUEST_VARIATION / 2 + (int)random_below(ws, OT_CLIENT_REQUEST_VARIATION))

/* If WANT_MODEST_FULLSCRAPES is on, ip addresses may not
   fullscrape more frequently than this amount in seconds */
#define OT_MODEST_PEER_TIMEOUT        (60 * 5)

/* If peers come back before 10 minutes, don't live sync them */
#define OT_CLIENT_SYNC_RENEW_BOUNDARY 10

/* Number of tracker admin ip addresses allowed */
#define OT_ADMINIP_MAX                64
#define OT_MAX_THREADS                64

/* Number of minutes after announce before peer is removed, unless
   tracker.peer_timeout says otherwise. A peer's age has to fit a byte. */
#define OT_PEER_TIMEOUT               45
#define OT_PEER_TIMEOUT_MAX           180
extern ot_time g_peer_timeout;

/* We maintain a list of 1024 pointers to sorted list of ot_torrent structs
 Sort key is, of course, its hash.
 Can be tweked from the Makefile, sensible values are between 8 in 16. More
 buckets means shorter vectors and a cheaper insert, which only pays for a
 tracker carrying millions of torrents. Consult the DESIGN document. */
#ifndef OT_BUCKET_COUNT_BITS
#define OT_BUCKET_COUNT_BITS          10
#endif

#define OT_BUCKET_COUNT               (1 << OT_BUCKET_COUNT_BITS)
#define OT_BUCKET_COUNT_SHIFT         (32 - OT_BUCKET_COUNT_BITS)

/* if _DEBUG_RANDOMTORRENTS is set, this is the amount of torrents to create
   on startup */
#define RANDOMTORRENTS                (1024 * 1024 * 1)

#if defined(CLOCK_MONOTONIC_COARSE)
#define OT_CLOCK_CHEAP CLOCK_MONOTONIC_COARSE /* Linux and FreeBSD */
#elif defined(CLOCK_MONOTONIC_FAST)
#define OT_CLOCK_CHEAP CLOCK_MONOTONIC_FAST /* the other BSDs */
#else
#define OT_CLOCK_CHEAP CLOCK_MONOTONIC /* macOS and whatever else */
#endif

static inline ot_time time_now_seconds(void) {
  struct timespec now;
  clock_gettime(OT_CLOCK_CHEAP, &now);
  return (ot_time)now.tv_sec;
}

/* For measuring how long something took, where the cheap clock's tick of a few
   milliseconds is too coarse */
static inline uint64_t time_now_ns(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
}

static inline ot_time time_now_minutes(void) { return time_now_seconds() / 60; }

/* For the deadlines the tracker sets on itself, which read better as the
   span they allow than as an addition to the current second */
static inline ot_time time_future_seconds(int span) { return time_now_seconds() + span; }

/* How long ago a stamp was taken. */
_Static_assert((ot_time)-1 < 0, "ot_time has to be signed for time_since_* to clamp");

static inline ot_time time_since_seconds(ot_time then) {
  ot_time now = time_now_seconds();
  return now > then ? now - then : 0;
}

static inline ot_time time_since_minutes(ot_time then) {
  ot_time now = time_now_minutes();
  return now > then ? now - then : 0;
}

/* Has a deadline the tracker set on itself gone by? */
static inline int time_is_past(ot_time deadline) { return time_now_seconds() > deadline; }

/* The wall clock, which the state file uses and nothing else does: it has to
   survive a restart, and the clock above counts from boot. */
static inline ot_time time_wall_minutes(void) { return time(NULL) / 60; }

/* Appends a 32 bit value in network byte order to a binary reply and
   advances the cursor. The caller has made sure of the room. */
static inline void pack_uint32(char **cursor, uint32_t value) {
  value = htonl(value);
  memcpy(*cursor, &value, sizeof(value));
  *cursor += sizeof(value);
}

/* Cleared from the interrupt handler and read by every worker */
extern _Atomic int    g_opentracker_running;

/* Sent to a thread parked in a blocking read */
#define OT_SIGNAL_WAKE SIGUSR1


extern uint32_t g_tracker_id;
typedef enum { FLAG_TCP, FLAG_UDP, FLAG_MCA, FLAG_SELFPIPE } PROTO_FLAG;

#define OT_PEER_COMPARE_SIZE6                          ((OT_IP_SIZE6) + (OT_PORT_SIZE))
#define OT_PEER_COMPARE_SIZE4                          ((OT_IP_SIZE4) + (OT_PORT_SIZE))
#define OT_PEER_COMPARE_SIZE_FROM_PEER_SIZE(PEER_SIZE) ((PEER_SIZE) - (OT_TIME_SIZE) - (OT_FLAG_SIZE))

#define OT_PEER_SIZE6                                  ((OT_TIME_SIZE) + (OT_FLAG_SIZE) + (OT_PEER_COMPARE_SIZE6))
#define OT_PEER_SIZE4                                  ((OT_TIME_SIZE) + (OT_FLAG_SIZE) + (OT_PEER_COMPARE_SIZE4))

typedef uint8_t      ot_peer; /* Generic pointer to a v6 or v4 peer */
typedef uint8_t      ot_peer6[OT_PEER_SIZE6];
typedef uint8_t      ot_peer4[OT_PEER_SIZE4];
static const uint8_t PEER_FLAG_SEEDING   = 0x80;
static const uint8_t PEER_FLAG_COMPLETED = 0x40;
static const uint8_t PEER_FLAG_STOPPED   = 0x20;
static const uint8_t PEER_FLAG_FROM_SYNC = 0x10;
static const uint8_t PEER_FLAG_LEECHING  = 0x00;

/* Takes an ot_peer6 and returns the proper pointer to the peer and sets peer_size */
ot_peer             *peer_from_peer6(ot_peer6 *peer, size_t *peer_size);
size_t               peer_size_from_peer6(ot_peer6 *peer);

/* New style */
#define OT_SETIP(peer, ip)            memcpy((uint8_t *)(peer), (ip), OT_IP_SIZE6)
#define OT_SETPORT(peer, port)        memcpy(((uint8_t *)(peer)) + (OT_IP_SIZE6), (port), 2)
#define OT_PEERFLAG(peer)             (((uint8_t *)(peer))[(OT_IP_SIZE6) + 2])
#define OT_PEERFLAG_D(peer, peersize) (((uint8_t *)(peer))[(peersize) - 2])
#define OT_PEERTIME(peer, peersize)   (((uint8_t *)(peer))[(peersize) - 1])

#define PEERS_BENCODED6               "6:peers6"
#define PEERS_BENCODED4               "5:peers"

#define OT_HASH_COMPARE_SIZE          (sizeof(ot_hash))

struct ot_peerlist;
typedef struct ot_peerlist ot_peerlist;
typedef struct {
  ot_hash      hash;
  ot_peerlist *peer_list;  /* NULL until the torrent has a peer in either family */
  uint32_t     base;       /* epoch minutes, when the torrent was last cleaned */
  uint32_t     down_count; /* completed events */
} ot_torrent;

#include "ot_vector.h"

struct ot_peerlist {
  uint32_t  seed_count;
  /* each family's peers: a normal vector, or a pointer to ot_vector[] buckets
     when data != NULL and space == 0 (size then holds the bucket count) */
  ot_vector peers6;
  ot_vector peers4;
};

/* A peer vector becomes a bucket list of peer vectors, marker is size > space (usually 0) */
#define OT_VECTOR_HASBUCKETS(v) ((v)->size > (v)->space)

/* Peers in one family: a plain vector's size is the count, a bucket list's is
   the sum of its buckets. O(1) for the small torrents that dominate a table. */
static inline size_t vector_peer_count(const ot_vector *v) {
  const ot_vector *b;
  size_t           n, total = 0;
  if (!OT_VECTOR_HASBUCKETS(v))
    return v->size;
  b = (const ot_vector *)v->data;
  for (n = 0; n < v->size; ++n)
    total += b[n].size;
  return total;
}
static inline size_t   torrent_peer_count(const ot_torrent *t) {
  return t->peer_list ? vector_peer_count(&t->peer_list->peers6) + vector_peer_count(&t->peer_list->peers4) : 0;
}
static inline uint32_t torrent_seed_count(const ot_torrent *t) { return t->peer_list ? t->peer_list->seed_count : 0; }

/* The http replies the tracker counts when it has to refuse a request. */
enum {
  CODE_HTTPERROR_302,
  CODE_HTTPERROR_400,
  CODE_HTTPERROR_400_PARAM,
  CODE_HTTPERROR_400_COMPACT,
  CODE_HTTPERROR_402_NOTMODEST,
  CODE_HTTPERROR_402_PAYMENT_REQUIRED,
  CODE_HTTPERROR_403_IP,
  CODE_HTTPERROR_404,
  CODE_HTTPERROR_500,

  CODE_HTTPERROR_COUNT
};

/* One statistic. Used when workers report stats to their workstruct */
typedef _Atomic unsigned long ot_counter;

/* Histograms over powers of two. Batches hold 1, 2-3, 4-7, 8-15, 16-31 and 32
   datagrams. Service times start below 1024 ns, and the last one is open. */
#define OT_UDP_BATCH_SLOTS   6
#define OT_UDP_LATENCY_SLOTS 16
#define OT_UDP_LATENCY_SHIFT 10

/* What each thread counts for itself. The runs at the end are indexed by the
   http error code, by the age in minutes of a renewed peer and by the slots
   of the two histograms above */
typedef enum {
  OT_COUNTER_TCP_CONNECTIONS,
  OT_COUNTER_UDP_CONNECTIONS,
  OT_COUNTER_TCP_ANNOUNCES,
  OT_COUNTER_UDP_ANNOUNCES,
  OT_COUNTER_TCP_SCRAPES,
  OT_COUNTER_UDP_SCRAPES,
  OT_COUNTER_TCP_CONNECTS,
  OT_COUNTER_UDP_CONNECTS,
  OT_COUNTER_UDP_CONNID_MISSMATCH,
  OT_COUNTER_COMPLETED,
  OT_COUNTER_FULLSCRAPES,
  OT_COUNTER_FULLSCRAPE_REQUESTS,
  OT_COUNTER_FULLSCRAPE_BYTES,
  OT_COUNTER_SYNCS,
  OT_COUNTER_UDP_BATCHES,
  OT_COUNTER_UDP_HANDLE_NS, /* looking things up and building replies */
  OT_COUNTER_UDP_SEND_NS,   /* handing them to the kernel */
  OT_COUNTER_UDP_UNSENT,

  OT_COUNTER_FAILED,                                             /* CODE_HTTPERROR_COUNT of them */
  OT_COUNTER_RENEWED = OT_COUNTER_FAILED + CODE_HTTPERROR_COUNT, /* OT_PEER_TIMEOUT_MAX of them */

  OT_COUNTER_UDP_BATCH_SIZE = OT_COUNTER_RENEWED + OT_PEER_TIMEOUT_MAX,
  OT_COUNTER_UDP_LATENCY    = OT_COUNTER_UDP_BATCH_SIZE + OT_UDP_BATCH_SLOTS,

  OT_COUNTER_COUNT          = OT_COUNTER_UDP_LATENCY + OT_UDP_LATENCY_SLOTS
} ot_counter_index;

#ifdef WANT_RESTRICT_STATS
/* Where announces come from and which client sent them, for every so many of
   them, the latest ones of each thread. Only the network is kept, not the
   address. Not there if everybody may read the statistics. */
#define OT_SOURCE_EVERY 8 /* a power of two */
#define OT_SOURCE_SLOTS 2048
typedef struct {
  unsigned         id;
  _Atomic uint64_t count; /* ever written */
  struct {
    _Atomic uint64_t net;    /* 4 and 24 bits, or 6 and 48 bits */
    _Atomic uint64_t client; /* start of the peer id, or 0 */
  } slots[OT_SOURCE_SLOTS];
} ot_sources;
#endif

struct ot_workstruct {
  /* Thread specific, static */

  /* This thread's own statistics, and the link ot_stats keeps them on */
  ot_counter            counters[OT_COUNTER_COUNT];
  struct ot_workstruct *counters_next;

  char *inbuf;
#define G_INBUF_SIZE 8192
  char *outbuf;
#define G_OUTBUF_SIZE 8192
#ifdef _DEBUG_HTTPERROR
  char *debugbuf;
#define G_DEBUGBUF_SIZE 8192
#endif

  /* The peer currently in the working */
  ot_peer6 peer; /* Can fit v6 and v4 peers */

  /* Pointers into the request buffer */
  ot_hash *hash;
  char    *peer_id;

  /* HTTP specific, non static */
  char    *request;
  ssize_t  request_size;
  ssize_t  header_size;
  char    *reply;
  ssize_t  reply_size;

  /* Datagram buffers, for a thread that serves udp */
  struct ot_socket_batch *udp_batch;

#ifdef WANT_RESTRICT_STATS
  /* Allocated with the first sample */
  unsigned int        announces;
  ot_sources *_Atomic sources;
#endif

  /* Random state so that threads don't need to acquire mutexes for global
     random() or arc4random() state, which causes heavy load on linuxes */
  uint64_t random_state;

  int      keep_alive;

  /* Set when a request path gave the connection to a worker thread. */
  int      handed_off;
};

/* SplitMix64, good enough to pick peers and spread intervals with, and scaled
   to 0 <= result < limit without a division */
static inline uint32_t random_below(struct ot_workstruct *ws, uint32_t limit) {
  uint64_t mixed = ws->random_state += 0x9e3779b97f4a7c15ULL;
  mixed          = (mixed ^ (mixed >> 30)) * 0xbf58476d1ce4e5b9ULL;
  mixed          = (mixed ^ (mixed >> 27)) * 0x94d049bb133111ebULL;
  return (uint32_t)(((mixed >> 32) * limit) >> 32);
}

/* Everything a thread that serves requests needs for itself. Set up and torn
   down in one place so that a new kind of worker cannot miss a piece.
   Returns -1 if the buffers could not be had. */
int  workstruct_init(struct ot_workstruct *ws, size_t inbuf_size);
void workstruct_deinit(struct ot_workstruct *ws);

/*
   Exported functions
*/

#ifdef WANT_SYNC_LIVE
#define WANT_SYNC
#endif

#ifdef WANT_SYNC
#define WANT_SYNC_PARAM(param) , param
#else
#define WANT_SYNC_PARAM(param)
#endif

void   trackerlogic_init(void);
void   trackerlogic_deinit(void);
void   exerr(const char *message);

/* add_peer_to_torrent does only release the torrent bucket if from_sync is set,
   otherwise it is released in return_peers_for_torrent */
size_t add_peer_to_torrent_and_return_peers(PROTO_FLAG proto, struct ot_workstruct *ws, size_t amount);
size_t remove_peer_from_torrent(PROTO_FLAG proto, struct ot_workstruct *ws);
void   return_tcp_scrape_for_torrent(ot_hash const *hash_list, size_t amount, char **reply, const char *reply_end);
size_t return_udp_scrape_for_torrent(ot_hash const hash, char *reply);
void   add_torrent_from_saved_state(ot_hash const hash, ot_time age, size_t down_count);
#ifdef _DEBUG_RANDOMTORRENTS
void trackerlogic_add_random_torrents(size_t amount);
#endif

/* torrent iterator */
void iterate_all_torrents(int (*for_each)(ot_torrent *torrent, uintptr_t data), uintptr_t data);

/* Helper, before it moves to its own object */
void free_peerlist(ot_peerlist *peer_list);
void free_peer_vector(ot_vector *peer_vector);

#endif
