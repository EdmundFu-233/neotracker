/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
 It is considered beerware. Prost. Skol. Cheers or whatever. */

/* System */
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>
#ifdef WANT_SYSLOGS
#include <syslog.h>
#endif

/* Opentracker */
#include "ot_accesslist.h"
#include "ot_clean.h"
#include "ot_event.h"
#include "ot_hex.h"
#include "ot_iovec.h"
#include "ot_limit.h"
#include "ot_ip.h"
#include "ot_mutex.h"
#include "ot_workqueue.h"
#include "ot_fmt.h"
#include "ot_socket.h"
#include "ot_state.h"
#include "ot_stats.h"
#include "ot_udp.h"
#include "trackerlogic.h"

#ifndef NO_FULLSCRAPE_LOGGING
#define LOG_TO_STDERR(...) fprintf(stderr, __VA_ARGS__)
#else
#define LOG_TO_STDERR(...)
#endif

/* Forward declaration */
static void stats_make(size_t *iovec_entries, struct iovec **iovector, ot_tasktype mode);
#define OT_STATS_TMPSIZE 8192

/* Each serving thread keeps its own statistics tally. The list is linked
   through intrusive next pointers within the workstruct.

   Registration happens once per thread and the adding up once per statistics
   request, so this lock is never on anybody's hot path. */
static struct ot_workstruct *g_counter_contexts;
static ot_counter            g_retired[OT_COUNTER_COUNT];
static pthread_mutex_t       g_counter_mutex = PTHREAD_MUTEX_INITIALIZER;

/* When counting began, which was in an earlier process if that left its state.
   Before the epoch of the clock then, if the machine was restarted since. */
static ot_time               ot_start_time;
static ot_time               g_process_start_time;

void stats_counters_register(struct ot_workstruct *ws) {
  pthread_mutex_lock(&g_counter_mutex);
  ws->counters_next = g_counter_contexts;
  g_counter_contexts = ws;
  pthread_mutex_unlock(&g_counter_mutex);
}

void stats_counters_retire(struct ot_workstruct *ws) {
  struct ot_workstruct **link;
  size_t                 i;

  pthread_mutex_lock(&g_counter_mutex);
  for (link = &g_counter_contexts; *link; link = &(*link)->counters_next)
    if (*link == ws) {
      *link = ws->counters_next;
      break;
    }

  /* When retiring a worker thread, collect the counter tally in the global */
  for (i = 0; i < OT_COUNTER_COUNT; ++i)
    atomic_fetch_add_explicit(g_retired + i, atomic_load_explicit(ws->counters + i, memory_order_relaxed), memory_order_relaxed);
  pthread_mutex_unlock(&g_counter_mutex);
}

/* What every thread has counted so far, added together */
static void counters_total(unsigned long long *total) {
  struct ot_workstruct *ws;
  size_t                i;

  pthread_mutex_lock(&g_counter_mutex);
  for (i = 0; i < OT_COUNTER_COUNT; ++i)
    total[i] = atomic_load_explicit(g_retired + i, memory_order_relaxed);
  for (ws = g_counter_contexts; ws; ws = ws->counters_next)
    for (i = 0; i < OT_COUNTER_COUNT; ++i)
      total[i] += atomic_load_explicit(ws->counters + i, memory_order_relaxed);
  pthread_mutex_unlock(&g_counter_mutex);
}

int64_t stats_get_totals(uint64_t totals[OT_COUNTER_COUNT]) {
  unsigned long long total[OT_COUNTER_COUNT];
  size_t             i;

  counters_total(total);
  for (i = 0; i < OT_COUNTER_COUNT; ++i)
    totals[i] = total[i];
  return time_since_seconds(ot_start_time);
}

void stats_set_totals(const uint64_t totals[OT_COUNTER_COUNT], int64_t uptime) {
  size_t i;

  for (i = 0; i < OT_COUNTER_COUNT; ++i)
    atomic_store_explicit(g_retired + i, (unsigned long)totals[i], memory_order_relaxed);
  ot_start_time = time_now_seconds() - (ot_time)uptime;
}

/* Only the thread owning a workstruct counts there, so a plain load and store
   will do. An atomic add would lock the bus several times per request. */
static inline void counter_add(ot_counter *counter, unsigned long by) {
  atomic_store_explicit(counter, atomic_load_explicit(counter, memory_order_relaxed) + by, memory_order_relaxed);
}

#define COUNT(index, by) counter_add(ws->counters + (index), (unsigned long)(by))

static const char        *ot_failed_request_names[] = {
    "302 Redirect", "400 Parse Error", "400 Invalid Parameter", "400 Invalid Parameter (compact=0)", "400 Not Modest",
    "402 Payment Required", "403 Access Denied", "404 Not found", "500 Internal Server Error"};


#ifdef WANT_SPOT_WOODPECKER
#define STATS_NETWORK_NODE_BITWIDTH 4
#define STATS_NETWORK_NODE_COUNT    (1 << STATS_NETWORK_NODE_BITWIDTH)

#define __BYTE(P, D)                (((uint8_t *)(P))[(D) / 8])
#define __MSK                       (STATS_NETWORK_NODE_COUNT - 1)
#define __SHFT(D)                   (((D) ^ STATS_NETWORK_NODE_BITWIDTH) & STATS_NETWORK_NODE_BITWIDTH)

#define __LDR(P, D)                 ((__BYTE((P), (D)) >> __SHFT((D))) & __MSK)
#define __STR(P, D, V)              __BYTE((P), (D)) = (__BYTE((P), (D)) & ~(__MSK << __SHFT((D)))) | ((V) << __SHFT((D)))

#if 0
// XXX
#define STATS_NETWORK_NODE_MAXDEPTH (68 - STATS_NETWORK_NODE_BITWIDTH)
#define STATS_NETWORK_NODE_LIMIT    (48 - STATS_NETWORK_NODE_BITWIDTH)
#endif
#define STATS_NETWORK_NODE_MAXDEPTH (28 - STATS_NETWORK_NODE_BITWIDTH)
#define STATS_NETWORK_NODE_LIMIT    (24 - STATS_NETWORK_NODE_BITWIDTH)

typedef union stats_network_node stats_network_node;
union stats_network_node {
  size_t              counters[STATS_NETWORK_NODE_COUNT];
  stats_network_node *children[STATS_NETWORK_NODE_COUNT];
};

static int stat_increase_network_count(stats_network_node **pnode, int depth, uintptr_t ip) {
  int                 foo = __LDR(ip, depth);
  stats_network_node *node;

  if (!*pnode) {
    *pnode = malloc(sizeof(stats_network_node));
    if (!*pnode)
      return -1;
    memset(*pnode, 0, sizeof(stats_network_node));
  }
  node = *pnode;

  if (depth < STATS_NETWORK_NODE_MAXDEPTH)
    return stat_increase_network_count(node->children + foo, depth + STATS_NETWORK_NODE_BITWIDTH, ip);

  node->counters[foo]++;
  return 0;
}

static int stats_shift_down_network_count(stats_network_node **node, int depth, int shift) {
  size_t i, rest = 0;

  if (!*node)
    return 0;

  for (i = 0; i < STATS_NETWORK_NODE_COUNT; ++i)
    if (depth < STATS_NETWORK_NODE_MAXDEPTH)
      rest += stats_shift_down_network_count((*node)->children + i, depth + STATS_NETWORK_NODE_BITWIDTH, shift);
    else
      rest += (*node)->counters[i] >>= shift;

  if (!rest) {
    free(*node);
    *node = NULL;
  }

  return rest;
}

static size_t stats_get_highscore_networks(stats_network_node *node, int depth, ot_ip6 node_value, size_t *scores, ot_ip6 *networks, int network_count,
                                           int limit) {
  size_t i, score = 0;

  if (!node)
    return 0;

  if (depth < limit) {
    for (i = 0; i < STATS_NETWORK_NODE_COUNT; ++i)
      if (node->children[i]) {
        __STR(node_value, depth, i);
        score += stats_get_highscore_networks(node->children[i], depth + STATS_NETWORK_NODE_BITWIDTH, node_value, scores, networks, network_count, limit);
      }
    return score;
  }

  if (depth > limit && depth < STATS_NETWORK_NODE_MAXDEPTH) {
    for (i = 0; i < STATS_NETWORK_NODE_COUNT; ++i)
      if (node->children[i])
        score += stats_get_highscore_networks(node->children[i], depth + STATS_NETWORK_NODE_BITWIDTH, node_value, scores, networks, network_count, limit);
    return score;
  }

  if (depth > limit && depth == STATS_NETWORK_NODE_MAXDEPTH) {
    for (i = 0; i < STATS_NETWORK_NODE_COUNT; ++i)
      score += node->counters[i];
    return score;
  }

  /* if( depth == limit ) */
  for (i = 0; i < STATS_NETWORK_NODE_COUNT; ++i) {
    int    j = 1;
    size_t node_score;

    if (depth == STATS_NETWORK_NODE_MAXDEPTH)
      node_score = node->counters[i];
    else
      node_score = stats_get_highscore_networks(node->children[i], depth + STATS_NETWORK_NODE_BITWIDTH, node_value, scores, networks, network_count, limit);

    score += node_score;

    if (node_score <= scores[0])
      continue;

    __STR(node_value, depth, i);
    while (j < network_count && node_score > scores[j])
      ++j;
    --j;

    memmove(scores, scores + 1, j * sizeof(*scores));
    memmove(networks, networks + 1, j * sizeof(*networks));
    scores[j] = node_score;
    memcpy(networks + j, node_value, sizeof(*networks));
  }

  return score;
}

static void stats_return_busy_networks(char **reply, const char *reply_end, stats_network_node *tree, size_t amount, int limit) {
  ot_ip6 networks[amount];
  ot_ip6 node_value;
  size_t scores[amount];
  size_t i;

  memset(scores, 0, sizeof(scores));
  memset(networks, 0, sizeof(networks));
  memset(node_value, 0, sizeof(node_value));

  stats_get_highscore_networks(tree, 0, node_value, scores, networks, amount, limit);

  fmt_append(reply, reply_end, "Networks, limit /%d:\n", limit + STATS_NETWORK_NODE_BITWIDTH);
  for (i = amount; i > 0; --i) {
    if (scores[i - 1]) {
      char ip_readable[64];

      ip_readable[ip_format(ip_readable, networks[i - 1])] = 0;
      fmt_append(reply, reply_end, "%08zd: %s\n", scores[i - 1], ip_readable);
    }
  }
  fmt_append(reply, reply_end, "\n");
}

static stats_network_node *stats_woodpeckers_tree;
static pthread_mutex_t     g_woodpeckers_mutex = PTHREAD_MUTEX_INITIALIZER;

static void              stats_return_woodpeckers(char **reply, const char *reply_end, int amount) {
  pthread_mutex_lock(&g_woodpeckers_mutex);
  stats_return_busy_networks(reply, reply_end, stats_woodpeckers_tree, amount, STATS_NETWORK_NODE_MAXDEPTH);
  pthread_mutex_unlock(&g_woodpeckers_mutex);
}
#endif

/* Converter function from memory to human readable hex strings */
typedef struct {
  size_t  val;
  ot_hash hash;
} ot_record;

static inline void stats_insert_into_highscore(size_t val, ot_record* list, size_t amount, ot_hash* hash) {
  size_t i;
  for (i = 0; (i < amount) && (list[i].val > val); ++i)
     {}
  /* if we score better than a record in the list, we need to make room in the high
     score array by moving lower scoring entries up */
  if (i < amount) {
    memmove(list + i + 1, list + i, (amount - i - 1) * sizeof(ot_record));

    memcpy(&list[i].hash, hash, sizeof(ot_hash));
    list[i].val = val;
  }
}


/* Fetches stats from tracker */
void stats_top_txt(char **reply, const char *reply_end, size_t amount) {
  size_t    j, idx, bucket;
  ot_record top100s[100], top100c[100], top100l[100];
  char      hex_out[42];

  if (amount > 100)
    amount = 100;

  memset(top100s, 0, sizeof(top100s));
  memset(top100c, 0, sizeof(top100c));
  memset(top100l, 0, sizeof(top100l));

  /* Iterate over complete torrent list */
  for (bucket = 0; bucket < OT_BUCKET_COUNT; ++bucket) {
    ot_vector *torrents_list = mutex_bucket_lock(bucket);
    for (j = 0; j < torrents_list->size; ++j) {
      ot_torrent *torrent     = (ot_torrent *)(torrents_list->data) + j;
      size_t      peer_count  = torrent_peer_count(torrent);
      size_t      seed_count  = torrent_seed_count(torrent);
      size_t      leech_count = peer_count - seed_count;

      stats_insert_into_highscore(peer_count,  top100c, amount, &torrent->hash);
      stats_insert_into_highscore(seed_count,  top100s, amount, &torrent->hash);
      stats_insert_into_highscore(leech_count, top100l, amount, &torrent->hash);
    }
    mutex_bucket_unlock(bucket, 0);
    if (!g_opentracker_running)
      return;
  }

  fmt_append(reply, reply_end, "Top %zd torrents by peers:\n", amount);
  for (idx = 0; idx < amount; ++idx)
    if (top100c[idx].val)
      fmt_append(reply, reply_end, "\t%zd\t%s\n", top100c[idx].val, hex_from_hash(hex_out, top100c[idx].hash));
  fmt_append(reply, reply_end, "Top %zd torrents by seeds:\n", amount);
  for (idx = 0; idx < amount; ++idx)
    if (top100s[idx].val)
      fmt_append(reply, reply_end, "\t%zd\t%s\n", top100s[idx].val, hex_from_hash(hex_out, top100s[idx].hash));
  fmt_append(reply, reply_end, "Top %zd torrents by leechers:\n", amount);
  for (idx = 0; idx < amount; ++idx)
    if (top100l[idx].val)
      fmt_append(reply, reply_end, "\t%zd\t%s\n", top100l[idx].val, hex_from_hash(hex_out, top100l[idx].hash));
}

static unsigned long events_per_time(unsigned long long events, time_t t) { return events / ((unsigned int)t ? (unsigned int)t : 1); }

static void        stats_connections_mrtg(char **reply, const char *reply_end) {
  ot_time t = time_since_seconds(ot_start_time);
  unsigned long long total[OT_COUNTER_COUNT];

  counters_total(total);

  fmt_append(reply, reply_end, "%llu\n%llu\n%i seconds (%i hours)\nopentracker connections, %lu conns/s :: %lu success/s.",
                    total[OT_COUNTER_TCP_CONNECTIONS] + total[OT_COUNTER_UDP_CONNECTIONS],
                    total[OT_COUNTER_TCP_ANNOUNCES] + total[OT_COUNTER_UDP_ANNOUNCES] + total[OT_COUNTER_UDP_CONNECTS], (int)t, (int)(t / 3600),
                    events_per_time(total[OT_COUNTER_TCP_CONNECTIONS] + total[OT_COUNTER_UDP_CONNECTIONS], t),
                    events_per_time(total[OT_COUNTER_TCP_ANNOUNCES] + total[OT_COUNTER_UDP_ANNOUNCES] + total[OT_COUNTER_UDP_CONNECTS], t));
}

static void stats_udpconnections_mrtg(char **reply, const char *reply_end) {
  ot_time t = time_since_seconds(ot_start_time);
  unsigned long long total[OT_COUNTER_COUNT];

  counters_total(total);

  fmt_append(reply, reply_end, "%llu\n%llu\n%i seconds (%i hours)\nopentracker udp4 stats, %lu conns/s :: %lu success/s.", total[OT_COUNTER_UDP_CONNECTIONS],
                    total[OT_COUNTER_UDP_ANNOUNCES] + total[OT_COUNTER_UDP_CONNECTS], (int)t, (int)(t / 3600),
                    events_per_time(total[OT_COUNTER_UDP_CONNECTIONS], t),
                    events_per_time(total[OT_COUNTER_UDP_ANNOUNCES] + total[OT_COUNTER_UDP_CONNECTS], t));
}

static void stats_tcpconnections_mrtg(char **reply, const char *reply_end) {
  ot_time t = time_since_seconds(ot_start_time);
  unsigned long long total[OT_COUNTER_COUNT];

  counters_total(total);

  fmt_append(reply, reply_end, "%llu\n%llu\n%i seconds (%i hours)\nopentracker tcp4 stats, %lu conns/s :: %lu success/s.", total[OT_COUNTER_TCP_CONNECTIONS],
                    total[OT_COUNTER_TCP_ANNOUNCES], (int)t, (int)(t / 3600), events_per_time(total[OT_COUNTER_TCP_CONNECTIONS], t),
                    events_per_time(total[OT_COUNTER_TCP_ANNOUNCES], t));
}

static void stats_scrape_mrtg(char **reply, const char *reply_end) {
  ot_time t = time_since_seconds(ot_start_time);
  unsigned long long total[OT_COUNTER_COUNT];

  counters_total(total);

  fmt_append(reply, reply_end, "%llu\n%llu\n%i seconds (%i hours)\nopentracker scrape stats, %lu scrape/s (tcp and udp)",
                    total[OT_COUNTER_TCP_SCRAPES], total[OT_COUNTER_UDP_SCRAPES], (int)t, (int)(t / 3600),
                    events_per_time((total[OT_COUNTER_TCP_SCRAPES] + total[OT_COUNTER_UDP_SCRAPES]), t));
}

static void stats_fullscrapes_mrtg(char **reply, const char *reply_end) {
  ot_time t = time_since_seconds(ot_start_time);
  unsigned long long total[OT_COUNTER_COUNT];

  counters_total(total);

  fmt_append(reply, reply_end, "%llu\n%llu\n%i seconds (%i hours)\nopentracker full scrape stats, %lu conns/s :: %lu bytes/s.",
                    total[OT_COUNTER_FULLSCRAPES] * 1000, total[OT_COUNTER_FULLSCRAPE_BYTES], (int)t, (int)(t / 3600),
                    events_per_time(total[OT_COUNTER_FULLSCRAPES], t),
                    events_per_time(total[OT_COUNTER_FULLSCRAPE_BYTES], t));
}

static void stats_peers_mrtg(char **reply, const char *reply_end) {
  ot_bucket_totals totals;

  mutex_get_totals(&totals);

  fmt_append(reply, reply_end, "%zu\n%zu\nopentracker serving %zu torrents\nopentracker", totals.peers, totals.seeds, totals.torrents);
}

static void stats_torrents_mrtg(char **reply, const char *reply_end) {
  size_t torrent_count = mutex_get_torrent_count();

  fmt_append(reply, reply_end, "%zd\n%zd\nopentracker serving %zd torrents\nopentracker", torrent_count, (size_t)0, torrent_count);
}

static void stats_httperrors_txt(char **reply, const char *reply_end) {
  unsigned long long total[OT_COUNTER_COUNT];

  counters_total(total);

  fmt_append(reply, reply_end, "302 RED %llu\n400 ... %llu\n400 PAR %llu\n400 COM %llu\n403 IP  %llu\n404 INV %llu\n500 SRV %llu\n",
                    total[OT_COUNTER_FAILED + 0], total[OT_COUNTER_FAILED + 1], total[OT_COUNTER_FAILED + 2], total[OT_COUNTER_FAILED + 3],
                    total[OT_COUNTER_FAILED + 4], total[OT_COUNTER_FAILED + 5], total[OT_COUNTER_FAILED + 6]);
}

static void stats_return_renew_bucket(char **reply, const char *reply_end) {
  unsigned long long total[OT_COUNTER_COUNT];

  counters_total(total);

  int i;

  for (i = 0; i < (int)g_peer_timeout; ++i)
    fmt_append(reply, reply_end, "%02i %llu\n", i, total[OT_COUNTER_RENEWED + i]);
}

static void stats_return_sync_mrtg(char **reply, const char *reply_end) {
  ot_time t = time_since_seconds(ot_start_time);
  unsigned long long total[OT_COUNTER_COUNT];

  counters_total(total);

  fmt_append(reply, reply_end, "%llu\n%llu\n%i seconds (%i hours)\nopentracker connections, %lu conns/s :: %lu success/s.", total[OT_COUNTER_SYNCS], 0LL,
                    (int)t, (int)(t / 3600), events_per_time(total[OT_COUNTER_TCP_CONNECTIONS] + total[OT_COUNTER_UDP_CONNECTIONS], t),
                    events_per_time(total[OT_COUNTER_TCP_ANNOUNCES] + total[OT_COUNTER_UDP_ANNOUNCES] + total[OT_COUNTER_UDP_CONNECTS], t));
}

static void stats_return_completed_mrtg(char **reply, const char *reply_end) {
  ot_time t = time_since_seconds(ot_start_time);
  unsigned long long total[OT_COUNTER_COUNT];

  counters_total(total);


  fmt_append(reply, reply_end, "%llu\n%llu\n%i seconds (%i hours)\nopentracker, %lu completed/h.", total[OT_COUNTER_COMPLETED], 0LL, (int)t, (int)(t / 3600),
                    events_per_time(total[OT_COUNTER_COMPLETED], t / 3600));
}

#ifdef WANT_LOG_NUMWANT
extern unsigned long long numwants[201];
static void             stats_return_numwants(char **reply, const char *reply_end) {
  int i;
  for (i = 0; i <= 200; ++i)
    fmt_append(reply, reply_end, "%03d => %llu\n", i, numwants[i]);
}
#endif

/* How the tracker is doing rather than what it is tracking. Nothing here says
   where it runs or which build it is. */
static void stats_return_runtime(char **reply, const char *reply_end, const unsigned long long *total, const ot_bucket_totals *buckets) {
  struct ot_workstruct *ws;
  struct rusage         usage;
  ot_clean_report       clean;
  ot_contention         stalls;
#ifdef WANT_PEER_LIMITS
  ot_limit_report       refused;
#endif
  int                   i, listed = 0;

  clean_get_report(&clean);
  mutex_get_contention(&stalls);
  memset(&usage, 0, sizeof(usage));
  getrusage(RUSAGE_SELF, &usage);
#ifdef __APPLE__
  usage.ru_maxrss /= 1024; /* bytes here, KiB elsewhere */
#endif

  fmt_append(reply, reply_end, "  <runtime>\n");
  fmt_append(reply, reply_end, "    <events>%s</events>\n", event_mechanism());
#ifdef WANT_RESTRICT_STATS
  /* Not for everybody, but whoever may read this can decide to show it */
  fmt_append(reply, reply_end, "    <version>%s</version>\n    <commit>%s</commit>\n", OT_VERSION, GIT_VERSION);
#endif
  fmt_append(reply, reply_end, "    <state_kept>%d</state_kept>\n", state_is_kept());
#ifdef WANT_ACCESSLIST_BLACK
  fmt_append(reply, reply_end, "    <blacklist>%zu</blacklist>\n", accesslist_size());
#endif

  fmt_append(reply, reply_end, "    <timers>\n");
  fmt_append(reply, reply_end, "      <announce_interval>%d</announce_interval>\n", g_announce_interval);
  fmt_append(reply, reply_end, "      <announce_jitter>%d</announce_jitter>\n", g_announce_variation / 2);
  fmt_append(reply, reply_end, "      <peer_timeout>%d</peer_timeout>\n", (int)g_peer_timeout * 60);
  fmt_append(reply, reply_end, "      <torrent_timeout>%d</torrent_timeout>\n", OT_TORRENT_TIMEOUT * 60);
  fmt_append(reply, reply_end, "      <connection_id_age>%llu</connection_id_age>\n", (unsigned long long)udp_connectionid_age_minutes() * 60);
  fmt_append(reply, reply_end, "      <clean_sweep>%d</clean_sweep>\n", OT_CLEAN_INTERVAL_MINUTES * 60);
  fmt_append(reply, reply_end, "      <clean_sleep_us>%d</clean_sleep_us>\n", OT_CLEAN_SLEEP);
  fmt_append(reply, reply_end, "    </timers>\n");

  fmt_append(reply, reply_end, "    <buckets>\n");
  fmt_append(reply, reply_end, "      <count>%d</count>\n      <empty>%zu</empty>\n      <largest>%zu</largest>\n", OT_BUCKET_COUNT,
             buckets->empty_buckets, buckets->largest_bucket);
  fmt_append(reply, reply_end, "      <stalls>%llu</stalls>\n      <stall_ns>%llu</stall_ns>\n      <stall_longest_ns>%llu</stall_longest_ns>\n",
             stalls.count, stalls.wait_ns, stalls.longest_ns);
  fmt_append(reply, reply_end, "    </buckets>\n");

  fmt_append(reply, reply_end, "    <cleaner>\n");
  fmt_append(reply, reply_end, "      <sweeps>%llu</sweeps>\n      <busy_ns>%llu</busy_ns>\n      <longest_lock_ns>%llu</longest_lock_ns>\n", clean.sweeps,
             clean.sweep_busy_ns, clean.sweep_longest_ns);
  fmt_append(reply, reply_end, "      <buckets_per_wake>%d</buckets_per_wake>\n", OT_CLEAN_BUCKETS_PER_WAKE);
  fmt_append(reply, reply_end, "      <expired_peers>%llu</expired_peers>\n      <expired_torrents>%llu</expired_torrents>\n", clean.expired_peers,
             clean.expired_torrents);
  fmt_append(reply, reply_end, "    </cleaner>\n");

#ifdef WANT_PEER_LIMITS
  if (limits_in_use()) {
    limit_get_report(&refused);
    fmt_append(reply, reply_end, "    <limits>\n      <peers>%zu</peers>\n      <torrents>%zu</torrents>\n      <peers_per_ip>%zu</peers_per_ip>\n", g_max_peers,
               g_max_torrents, g_max_peers_per_ip);
    fmt_append(reply, reply_end, "      <refused_peers>%llu</refused_peers>\n      <refused_torrents>%llu</refused_torrents>\n      <refused_per_ip>%llu</refused_per_ip>\n",
               refused.peers, refused.torrents, refused.ips);
    fmt_append(reply, reply_end, "    </limits>\n");
  }
#endif

  /* The uptime above goes on when a new version takes over, this does not */
  fmt_append(reply, reply_end, "    <process>\n");
  fmt_append(reply, reply_end, "      <seconds>%llu</seconds>\n", (unsigned long long)time_since_seconds(g_process_start_time));
  fmt_append(reply, reply_end, "      <user_us>%llu</user_us>\n      <system_us>%llu</system_us>\n",
             (unsigned long long)usage.ru_utime.tv_sec * 1000000 + (unsigned long long)usage.ru_utime.tv_usec,
             (unsigned long long)usage.ru_stime.tv_sec * 1000000 + (unsigned long long)usage.ru_stime.tv_usec);
  fmt_append(reply, reply_end, "      <peak_rss_kib>%ld</peak_rss_kib>\n", usage.ru_maxrss);
  fmt_append(reply, reply_end, "      <page_faults>%ld</page_faults>\n      <switches_voluntary>%ld</switches_voluntary>\n      <switches_forced>%ld</switches_forced>\n",
             usage.ru_minflt + usage.ru_majflt, usage.ru_nvcsw, usage.ru_nivcsw);
  fmt_append(reply, reply_end, "    </process>\n");

  fmt_append(reply, reply_end, "    <udp>\n");
  fmt_append(reply, reply_end, "      <batch_limit>%d</batch_limit>\n      <batches>%llu</batches>\n", OT_SOCKET_BATCH, total[OT_COUNTER_UDP_BATCHES]);
  fmt_append(reply, reply_end, "      <handle_ns>%llu</handle_ns>\n      <send_ns>%llu</send_ns>\n      <unsent>%llu</unsent>\n", total[OT_COUNTER_UDP_HANDLE_NS],
             total[OT_COUNTER_UDP_SEND_NS], total[OT_COUNTER_UDP_UNSENT]);
  for (i = 0; i < OT_UDP_BATCH_SLOTS; ++i)
    fmt_append(reply, reply_end, "      <batch from=\"%d\">%llu</batch>\n", 1 << i, total[OT_COUNTER_UDP_BATCH_SIZE + i]);
  for (i = 0; i < OT_UDP_LATENCY_SLOTS; ++i)
    fmt_append(reply, reply_end, "      <latency below_ns=\"%llu\">%llu</latency>\n",
               i + 1 < OT_UDP_LATENCY_SLOTS ? 1ULL << (OT_UDP_LATENCY_SHIFT + i) : 0, total[OT_COUNTER_UDP_LATENCY + i]);
  fmt_append(reply, reply_end, "    </udp>\n");

  /* Threads that have served udp, to see how evenly the kernel spreads it */
  pthread_mutex_lock(&g_counter_mutex);
  for (ws = g_counter_contexts; ws && listed < OT_MAX_THREADS; ws = ws->counters_next)
    if (atomic_load_explicit(ws->counters + OT_COUNTER_UDP_BATCHES, memory_order_relaxed)) {
      fmt_append(reply, reply_end, "    <worker requests=\"%lu\" busy_ns=\"%lu\"/>\n",
                 atomic_load_explicit(ws->counters + OT_COUNTER_UDP_CONNECTIONS, memory_order_relaxed),
                 atomic_load_explicit(ws->counters + OT_COUNTER_UDP_HANDLE_NS, memory_order_relaxed) +
                     atomic_load_explicit(ws->counters + OT_COUNTER_UDP_SEND_NS, memory_order_relaxed));
      ++listed;
    }
  pthread_mutex_unlock(&g_counter_mutex);

  fmt_append(reply, reply_end, "  </runtime>\n");
}

#ifdef WANT_RESTRICT_STATS
void stats_note_source(struct ot_workstruct *ws, const char *peer_id) {
  static _Atomic unsigned rings;
  ot_sources             *sources = atomic_load_explicit(&ws->sources, memory_order_relaxed);
  const uint8_t          *ip      = (const uint8_t *)&ws->peer;
  uint64_t                net, client = 0, count;
  int                     i;

  if (!sources) {
    if (!(sources = calloc(1, sizeof(*sources))))
      return;
    sources->id = atomic_fetch_add(&rings, 1);
    atomic_store_explicit(&ws->sources, sources, memory_order_release);
  }

  if (ip_is_v4mapped(ip))
    net = (uint64_t)4 << 56 | (uint64_t)ip[12] << 16 | (uint64_t)ip[13] << 8 | ip[14];
  else {
    for (net = 0, i = 0; i < 6; ++i)
      net = net << 8 | ip[i];
    net |= (uint64_t)6 << 56;
  }
  if (peer_id)
    for (i = 0; i < 8; ++i)
      client = client << 8 | (uint8_t)peer_id[i];

  count = atomic_load_explicit(&sources->count, memory_order_relaxed);
  atomic_store_explicit(&sources->slots[count % OT_SOURCE_SLOTS].net, net, memory_order_relaxed);
  atomic_store_explicit(&sources->slots[count % OT_SOURCE_SLOTS].client, client, memory_order_relaxed);
  atomic_store_explicit(&sources->count, count + 1, memory_order_release);
}

/* For every thread a line with its number, how many samples it ever took and
   how many of them follow, oldest first. Whoever asks again finds the new ones
   at the end. The threads go on writing meanwhile, so the oldest of these may
   already be one that is newer. */
static char *stats_return_sources(size_t *iovec_entries, struct iovec **iovector, char *r) {
  enum { LINE = 2 * 16 + 2, HEAD = 64 };
  struct ot_workstruct *ws;

  pthread_mutex_lock(&g_counter_mutex);
  for (ws = g_counter_contexts; ws && r; ws = ws->counters_next) {
    ot_sources *sources = atomic_load_explicit(&ws->sources, memory_order_acquire);
    uint64_t    count, i;
    size_t      size;
    char       *r_end;

    if (!sources)
      continue;
    count = atomic_load_explicit(&sources->count, memory_order_acquire);
    i     = count > OT_SOURCE_SLOTS ? count - OT_SOURCE_SLOTS : 0;
    size  = HEAD + (size_t)(count - i) * LINE + 1;
    if (!(r = iovec_next_chunk(iovec_entries, iovector, r, size)))
      break;
    r_end = r + size;
    fmt_append(&r, r_end, "%u %llu %llu\n", sources->id, (unsigned long long)count, (unsigned long long)(count - i));
    for (; i < count; ++i)
      fmt_append(&r, r_end, "%016llx %016llx\n", (unsigned long long)atomic_load_explicit(&sources->slots[i % OT_SOURCE_SLOTS].net, memory_order_relaxed),
                 (unsigned long long)atomic_load_explicit(&sources->slots[i % OT_SOURCE_SLOTS].client, memory_order_relaxed));
  }
  pthread_mutex_unlock(&g_counter_mutex);
  return r;
}
#endif

static void stats_return_everything(char **reply, const char *reply_end) {
  unsigned long long total[OT_COUNTER_COUNT];

  counters_total(total);

  ot_bucket_totals buckets;
  ot_contention    stalls;
  int              i;

  mutex_get_totals(&buckets);
  mutex_get_contention(&stalls);

  fmt_append(reply, reply_end, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n");
  fmt_append(reply, reply_end, "<stats>\n");
  fmt_append(reply, reply_end, "  <uptime>%llu</uptime>\n", (unsigned long long)time_since_seconds(ot_start_time));
  fmt_append(reply, reply_end, "  <torrents>\n");
  fmt_append(reply, reply_end, "    <count_mutex>%zu</count_mutex>\n", buckets.torrents);
  fmt_append(reply, reply_end, "    <count_iterator>%zu</count_iterator>\n", buckets.torrents);
  fmt_append(reply, reply_end, "  </torrents>\n");
  fmt_append(reply, reply_end, "  <peers>\n    <count>%zu</count>\n  </peers>\n", buckets.peers);
  fmt_append(reply, reply_end, "  <seeds>\n    <count>%zu</count>\n  </seeds>\n", buckets.seeds);
  fmt_append(reply, reply_end, "  <completed>\n    <count>%llu</count>\n  </completed>\n", total[OT_COUNTER_COMPLETED]);
  fmt_append(reply, reply_end, "  <connections>\n");
  fmt_append(reply, reply_end, "    <tcp>\n      <accept>%llu</accept>\n      <announce>%llu</announce>\n      <scrape>%llu</scrape>\n    </tcp>\n",
             total[OT_COUNTER_TCP_CONNECTIONS], total[OT_COUNTER_TCP_ANNOUNCES], total[OT_COUNTER_TCP_SCRAPES]);
  fmt_append(reply, reply_end, "    <udp>\n      <overall>%llu</overall>\n      <connect>%llu</connect>\n      <announce>%llu</announce>\n      <scrape>%llu</scrape>\n      <missmatch>%llu</missmatch>\n    </udp>\n",
             total[OT_COUNTER_UDP_CONNECTIONS], total[OT_COUNTER_UDP_CONNECTS], total[OT_COUNTER_UDP_ANNOUNCES], total[OT_COUNTER_UDP_SCRAPES],
             total[OT_COUNTER_UDP_CONNID_MISSMATCH]);
  fmt_append(reply, reply_end, "    <livesync>\n      <count>%llu</count>\n    </livesync>\n", total[OT_COUNTER_SYNCS]);
  fmt_append(reply, reply_end, "  </connections>\n");
  fmt_append(reply, reply_end, "  <debug>\n");
  fmt_append(reply, reply_end, "    <renew>\n");
  for (i = 0; i < (int)g_peer_timeout; ++i)
    fmt_append(reply, reply_end, "      <count interval=\"%02i\">%llu</count>\n", i, total[OT_COUNTER_RENEWED + i]);
  fmt_append(reply, reply_end, "    </renew>\n");
  fmt_append(reply, reply_end, "    <http_error>\n");
  for (i = 0; i < CODE_HTTPERROR_COUNT; ++i)
    fmt_append(reply, reply_end, "      <count code=\"%s\">%llu</count>\n", ot_failed_request_names[i], total[OT_COUNTER_FAILED + i]);
  fmt_append(reply, reply_end, "    </http_error>\n");
  fmt_append(reply, reply_end, "    <mutex_stall>\n      <count>%llu</count>\n    </mutex_stall>\n", stalls.count);
  fmt_append(reply, reply_end, "  </debug>\n");
  stats_return_runtime(reply, reply_end, total, &buckets);
  fmt_append(reply, reply_end, "</stats>");
}

/* The names as the Makefile spells them, so that what a binary reports maps
   straight back onto the FEATURES lines it was built from */
static const char *const build_features[] = {
#ifdef WANT_V4_ONLY
    "WANT_V4_ONLY",
#endif
#ifdef WANT_ACCESSLIST_BLACK
    "WANT_ACCESSLIST_BLACK",
#endif
#ifdef WANT_ACCESSLIST_WHITE
    "WANT_ACCESSLIST_WHITE",
#endif
#ifdef WANT_DYNAMIC_ACCESSLIST
    "WANT_DYNAMIC_ACCESSLIST",
#endif
#ifdef WANT_SYNC_LIVE
    "WANT_SYNC_LIVE",
#endif
#ifdef WANT_IP_FROM_QUERY_STRING
    "WANT_IP_FROM_QUERY_STRING",
#endif
#ifdef WANT_IP_FROM_PROXY
    "WANT_IP_FROM_PROXY",
#endif
#ifdef WANT_COMPRESSION_GZIP
    "WANT_COMPRESSION_GZIP",
#endif
#ifdef WANT_COMPRESSION_GZIP_ALWAYS
    "WANT_COMPRESSION_GZIP_ALWAYS",
#endif
#ifdef WANT_COMPRESSION_ZSTD
    "WANT_COMPRESSION_ZSTD",
#endif
#ifdef WANT_COMPRESSION_ZSTD_ALWAYS
    "WANT_COMPRESSION_ZSTD_ALWAYS",
#endif
#ifdef WANT_FULLSCRAPE
    "WANT_FULLSCRAPE",
#endif
#ifdef WANT_MODEST_FULLSCRAPES
    "WANT_MODEST_FULLSCRAPES",
#endif
#ifdef WANT_KEEPALIVE
    "WANT_KEEPALIVE",
#endif
#ifdef WANT_PEER_LIMITS
    "WANT_PEER_LIMITS",
#endif
#ifdef WANT_RESTRICT_STATS
    "WANT_RESTRICT_STATS",
#endif
#ifdef WANT_RESTRICT_FULLSCRAPE
    "WANT_RESTRICT_FULLSCRAPE",
#endif
#ifdef WANT_LOG_NUMWANT
    "WANT_LOG_NUMWANT",
#endif
#ifdef WANT_SPOT_WOODPECKER
    "WANT_SPOT_WOODPECKER",
#endif
#ifdef WANT_SYSLOGS
    "WANT_SYSLOGS",
#endif
#ifdef WANT_DEV_RANDOM
    "WANT_DEV_RANDOM",
#endif
#ifdef WANT_INSECURE_RANDOM_FALLBACK
    "WANT_INSECURE_RANDOM_FALLBACK",
#endif
#ifdef _DEBUG
    "_DEBUG",
#endif
#ifdef _DEBUG_HTTPERROR
    "_DEBUG_HTTPERROR",
#endif
#ifdef _DEBUG_RANDOMTORRENTS
    "_DEBUG_RANDOMTORRENTS",
#endif
    NULL};

void stats_return_tracker_features(char **reply, const char *reply_end) {
  size_t i;

  fmt_append(reply, reply_end, "events: %s\n", event_mechanism());
  fmt_append(reply, reply_end, "features:");
  for (i = 0; build_features[i]; ++i)
    fmt_append(reply, reply_end, " %s", build_features[i]);
  if (!build_features[0])
    fmt_append(reply, reply_end, " none");
  fmt_append(reply, reply_end, "\n");
}

void stats_return_tracker_version(char **reply, const char *reply_end) {
  fmt_append(reply, reply_end, "opentracker %s", OT_VERSION);
  if (*GIT_VERSION && strcmp(GIT_VERSION, OT_TAG))
    fmt_append(reply, reply_end, " (%s)", GIT_VERSION);
  fmt_append(reply, reply_end, "\n");
  if (*OT_TAG)
    fmt_append(reply, reply_end, "https://erdgeist.org/gitweb/opentracker/tag/?h=%s\n", OT_TAG);
}

void return_stats_for_tracker(char **reply, const char *reply_end, int mode, int format) {
  (void)format;
  switch (mode & TASK_TASK_MASK) {
  case TASK_STATS_CONNS:
    stats_connections_mrtg(reply, reply_end);
    break;
  case TASK_STATS_SCRAPE:
    stats_scrape_mrtg(reply, reply_end);
    break;
  case TASK_STATS_UDP:
    stats_udpconnections_mrtg(reply, reply_end);
    break;
  case TASK_STATS_TCP:
    stats_tcpconnections_mrtg(reply, reply_end);
    break;
  case TASK_STATS_FULLSCRAPE:
    stats_fullscrapes_mrtg(reply, reply_end);
    break;
  case TASK_STATS_COMPLETED:
    stats_return_completed_mrtg(reply, reply_end);
    break;
  case TASK_STATS_HTTPERRORS:
    stats_httperrors_txt(reply, reply_end);
    break;
  case TASK_STATS_RENEW:
    stats_return_renew_bucket(reply, reply_end);
    break;
  case TASK_STATS_SYNCS:
    stats_return_sync_mrtg(reply, reply_end);
    break;
#ifdef WANT_LOG_NUMWANT
  case TASK_STATS_NUMWANTS:
    stats_return_numwants(reply, reply_end);
    break;
#endif
  default:
    break;
  }
}

static void stats_make(size_t *iovec_entries, struct iovec **iovector, ot_tasktype mode) {
  char       *r;
  const char *r_end;

  *iovec_entries = 0;
  *iovector      = NULL;
  if (!(r = iovec_new_chunk(iovec_entries, iovector, OT_STATS_TMPSIZE)))
    return;
  r_end = r + OT_STATS_TMPSIZE;

  switch (mode & TASK_TASK_MASK) {
  case TASK_STATS_TORRENTS:
    stats_torrents_mrtg(&r, r_end);
    break;
  case TASK_STATS_PEERS:
    stats_peers_mrtg(&r, r_end);
    break;
  case TASK_STATS_TOP10:
    stats_top_txt(&r, r_end, 10);
    break;
  case TASK_STATS_TOP100:
    r = iovec_next_chunk(iovec_entries, iovector, r, 4 * OT_STATS_TMPSIZE);
    if (!r)
      return;
    r_end = r + 4 * OT_STATS_TMPSIZE;
    stats_top_txt(&r, r_end, 100);
    break;
  case TASK_STATS_EVERYTHING:
    r = iovec_next_chunk(iovec_entries, iovector, r, 4 * OT_STATS_TMPSIZE);
    if (!r)
      return;
    r_end = r + 4 * OT_STATS_TMPSIZE;
    stats_return_everything(&r, r_end);
    break;
#ifdef WANT_RESTRICT_STATS
  case TASK_STATS_SOURCES:
    r = stats_return_sources(iovec_entries, iovector, r);
    if (!r)
      return;
    break;
#endif
#ifdef WANT_SPOT_WOODPECKER
  case TASK_STATS_WOODPECKERS:
    stats_return_woodpeckers(&r, r_end, 128);
    break;
#endif
  default:
    iovec_free(iovec_entries, iovector);
    return;
  }
  iovec_trim_last(iovec_entries, iovector, r);
}

void stats_issue_event(struct ot_workstruct *ws, ot_status_event event, PROTO_FLAG proto, uintptr_t event_data) {
  if (!ws)
    return;

  switch (event) {
  case EVENT_ACCEPT:
    if (proto == FLAG_TCP)
      COUNT(OT_COUNTER_TCP_CONNECTIONS, 1);
    else
      COUNT(OT_COUNTER_UDP_CONNECTIONS, 1);
    break;
  case EVENT_ANNOUNCE:
    if (proto == FLAG_TCP)
      COUNT(OT_COUNTER_TCP_ANNOUNCES, 1);
    else
      COUNT(OT_COUNTER_UDP_ANNOUNCES, 1);
    break;
  case EVENT_CONNECT:
    if (proto == FLAG_TCP)
      COUNT(OT_COUNTER_TCP_CONNECTS, 1);
    else
      COUNT(OT_COUNTER_UDP_CONNECTS, 1);
    break;
  case EVENT_COMPLETED:
#ifdef WANT_SYSLOGS
    {
      char                  timestring[64];
      char                  hash_hex[42], peerid_hex[42], ip_readable[64];
      struct tm             time_now;
      time_t                ttt;

      time(&ttt);
      localtime_r(&ttt, &time_now);
      if (!strftime(timestring, sizeof(timestring), "%FT%T%z", &time_now))
        timestring[0] = 0;

      hex_from_hash(hash_hex, *ws->hash);
      if (ws->peer_id)
        hex_from_hash(peerid_hex, (uint8_t *)ws->peer_id);
      else {
        *peerid_hex = 0;
      }

      ip_readable[ip_format(ip_readable, (char *)&ws->peer)] = 0;
      syslog(LOG_INFO, "time=%s event=completed info_hash=%s peer_id=%s ip=%s", timestring, hash_hex, peerid_hex, ip_readable);
    }
#endif
    COUNT(OT_COUNTER_COMPLETED, 1);
    break;
  case EVENT_SCRAPE:
    if (proto == FLAG_TCP)
      COUNT(OT_COUNTER_TCP_SCRAPES, 1);
    else
      COUNT(OT_COUNTER_UDP_SCRAPES, 1);
    break;
  case EVENT_FULLSCRAPE:
    COUNT(OT_COUNTER_FULLSCRAPES, 1);
    COUNT(OT_COUNTER_FULLSCRAPE_BYTES, event_data);
    break;
  case EVENT_FULLSCRAPE_REQUEST: {
    ot_ip6 *ip = (ot_ip6 *)event_data; /* ugly hack to transfer ip to stats */
    char    _debug[512];
    int     off  = snprintf(_debug, sizeof(_debug), "[%08d] scrp:  ", (unsigned int)time_since_seconds(ot_start_time) / 60);
    off         += ip_format(_debug + off, *ip);
    off         += snprintf(_debug + off, sizeof(_debug) - off, " - FULL SCRAPE\n");
    (void)!write(2, _debug, off);
    COUNT(OT_COUNTER_FULLSCRAPE_REQUESTS, 1);
  } break;
  case EVENT_FULLSCRAPE_REQUEST_GZIP: {
    ot_ip6 *ip = (ot_ip6 *)event_data; /* ugly hack to transfer ip to stats */
    char    _debug[512];
    int     off  = snprintf(_debug, sizeof(_debug), "[%08d] scrp:  ", (unsigned int)time_since_seconds(ot_start_time) / 60);
    off         += ip_format(_debug + off, *ip);
    off         += snprintf(_debug + off, sizeof(_debug) - off, " - FULL SCRAPE\n");
    (void)!write(2, _debug, off);
    COUNT(OT_COUNTER_FULLSCRAPE_REQUESTS, 1);
  } break;
  case EVENT_FAILED:
    if (event_data < CODE_HTTPERROR_COUNT)
      COUNT(OT_COUNTER_FAILED + event_data, 1);
    break;
  case EVENT_RENEW:
    if (event_data < OT_PEER_TIMEOUT_MAX)
      COUNT(OT_COUNTER_RENEWED + event_data, 1);
    break;
  case EVENT_SYNC:
    COUNT(OT_COUNTER_SYNCS, event_data);
    break;
#ifdef WANT_SPOT_WOODPECKER
  case EVENT_WOODPECKER:
    pthread_mutex_lock(&g_woodpeckers_mutex);
    stat_increase_network_count(&stats_woodpeckers_tree, 0, event_data);
    pthread_mutex_unlock(&g_woodpeckers_mutex);
    break;
#endif
  case EVENT_CONNID_MISSMATCH:
    COUNT(OT_COUNTER_UDP_CONNID_MISSMATCH, 1);
  default:
    break;
  }
}

void stats_udp_batch(struct ot_workstruct *ws, int requests, int unsent, uint64_t handle_ns, uint64_t send_ns) {
  uint64_t span = (handle_ns + send_ns) >> OT_UDP_LATENCY_SHIFT;
  int      slot = 0;

  COUNT(OT_COUNTER_UDP_BATCHES, 1);
  COUNT(OT_COUNTER_UDP_HANDLE_NS, handle_ns);
  COUNT(OT_COUNTER_UDP_SEND_NS, send_ns);
  if (unsent)
    COUNT(OT_COUNTER_UDP_UNSENT, unsent);

  while (slot < OT_UDP_BATCH_SLOTS - 1 && requests >> (slot + 1))
    ++slot;
  COUNT(OT_COUNTER_UDP_BATCH_SIZE + slot, 1);

  /* Every request in a batch waited for all of it */
  for (slot = 0; slot < OT_UDP_LATENCY_SLOTS - 1 && span; ++slot)
    span >>= 1;
  COUNT(OT_COUNTER_UDP_LATENCY + slot, requests);
}

void stats_cleanup(void) {
#ifdef WANT_SPOT_WOODPECKER
  pthread_mutex_lock(&g_woodpeckers_mutex);
  stats_shift_down_network_count(&stats_woodpeckers_tree, 0, 1);
  pthread_mutex_unlock(&g_woodpeckers_mutex);
#endif
}

static void *stats_worker(void *args) {
  size_t        iovec_entries;
  struct iovec *iovector;

  (void)args;

  while (g_opentracker_running) {
    ot_tasktype tasktype = TASK_STATS;
    ot_taskid   taskid   = workqueue_poptask(&tasktype);
    if (!taskid)
      break;
    stats_make(&iovec_entries, &iovector, tasktype);
    if (workqueue_pushresult(taskid, iovec_entries, iovector))
      iovec_free(&iovec_entries, &iovector);
  }
  return NULL;
}

void stats_deliver(int64_t sock, int tasktype) { workqueue_pushtask(sock, tasktype); }

static pthread_t thread_id;
void stats_init(void) {
  ot_start_time = g_process_start_time = time_now_seconds();
  pthread_create(&thread_id, NULL, stats_worker, NULL);
}

void stats_deinit(void) {
  workqueue_wakeall();
  pthread_join(thread_id, NULL);
}
