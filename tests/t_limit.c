/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

/* System */
#include <arpa/inet.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>

/* Opentracker, included for its counters */
#include "../src/ot_limit.c"
#include "ot_clean.h"
#include "ot_mutex.h"
#include "test.h"

static struct ot_workstruct g_ws;

static void set_hash(ot_hash *hash, unsigned int which) {
  memset(hash, 0x5a, sizeof(*hash));
  (*hash)[0] = (uint8_t)(which * 37);
  memcpy(*hash + 1, &which, sizeof(which));
}

static void set_peer4(struct ot_workstruct *ws, uint32_t ip, uint16_t port) {
  static const uint8_t v4mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};

  ip   = htonl(ip);
  port = htons(port);
  memset(&ws->peer, 0, sizeof(ws->peer));
  memcpy(&ws->peer, v4mapped, sizeof(v4mapped));
  memcpy((uint8_t *)&ws->peer + 12, &ip, sizeof(ip));
  OT_SETPORT(&ws->peer, &port);
}

static void set_peer6(struct ot_workstruct *ws, uint8_t network, uint8_t host) {
  uint8_t ip[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, network, 0, 0, 0, 0, 0, 0, 0, host};

  memset(&ws->peer, 0, sizeof(ws->peer));
  memcpy(&ws->peer, ip, sizeof(ip));
  OT_SETPORT(&ws->peer, &(uint16_t){6881});
}

static size_t go(struct ot_workstruct *ws, unsigned int which, size_t amount) {
  ot_hash hash;

  set_hash(&hash, which);
  ws->reply = ws->outbuf;
  ws->hash  = &hash;
  return add_peer_to_torrent_and_return_peers(FLAG_UDP, ws, amount);
}

static size_t announce4(unsigned int which, uint32_t ip, uint16_t port) {
  set_peer4(&g_ws, ip, port);
  return go(&g_ws, which, 50);
}

static void stop4(struct ot_workstruct *ws, unsigned int which, uint32_t ip, uint16_t port) {
  ot_hash hash;

  set_hash(&hash, which);
  set_peer4(ws, ip, port);
  ws->reply = ws->outbuf;
  ws->hash  = &hash;
  remove_peer_from_torrent(FLAG_UDP, ws);
}

static void age(unsigned int which, ot_time minutes) {
  ot_hash    hash;
  int        exactmatch;
  ot_vector *torrents;

  set_hash(&hash, which);
  torrents = mutex_bucket_lock_by_hash(hash);
  ot_torrent *torrent = vector_find_torrent(torrents, hash, &exactmatch);
  if (exactmatch)
    torrent->base -= (uint32_t)minutes;
  mutex_bucket_unlock_by_hash(hash, 0);
}

static void sweep(unsigned int which) {
  char    reply[64];
  ot_hash hash;

  set_hash(&hash, which);
  return_udp_scrape_for_torrent(hash, reply); /* cleans, and drops the torrent if it is over */
}

static int count_ips(ot_torrent *torrent, uintptr_t delta) {
  limit_count_ips(torrent->peer_list, (int)(intptr_t)delta);
  return 0;
}

/* What is counted is what a walk over everything finds */
static void check_counters(void) {
  ot_bucket_totals totals;
  size_t           i, wrong = 0;

  mutex_get_totals(&totals);
  CHECK_INT(g_limited_peers, totals.peers);
  CHECK_INT(g_limited_torrents, totals.torrents);

  if (!g_ip_counts)
    return;
  g_opentracker_running = 1; /* or the walk stops after one bucket */
  iterate_all_torrents(count_ips, (uintptr_t)-1);
  for (i = 0; i < 2 * IP_SLOTS; ++i)
    wrong += g_ip_counts[i] != 0;
  iterate_all_torrents(count_ips, 1);
  g_opentracker_running = 0;
  CHECK_INT(wrong, 0);
}

static void begin(size_t peers, size_t torrents, size_t per_ip) {
  g_max_peers        = peers;
  g_max_torrents     = torrents;
  g_max_peers_per_ip = per_ip;
  g_limited_peers = g_limited_torrents = 0;
  g_refused_peers = g_refused_torrents = g_refused_ips = 0;
  trackerlogic_init();
}

static void end(void) {
  trackerlogic_deinit();
  g_max_peers = g_max_torrents = g_max_peers_per_ip = 0;
}

static uint32_t reply_peers(int seeders) {
  uint32_t value;
  memcpy(&value, g_ws.outbuf + (seeders ? 8 : 4), sizeof(value));
  return ntohl(value);
}

static void case_nothing_is_limited_by_default(void) {
  unsigned int i;

  test_case("there is no limit unless asked for");
  begin(0, 0, 0);
  for (i = 0; i < 1000; ++i)
    announce4(i, 0x01020304, 6881);
  ot_bucket_totals totals;
  mutex_get_totals(&totals);
  CHECK_INT(totals.peers, 1000);
  CHECK_INT(g_limited_peers, 0);
  end();
}

static void case_full_of_peers(void) {
  test_case("a full tracker serves whom it knows, and tells newcomers about them");
  begin(3, 0, 0);
  announce4(1, 1, 6881);
  announce4(1, 2, 6881);
  announce4(2, 3, 6881);
  CHECK_INT(g_limited_peers, 3);

  CHECK_INT(announce4(1, 4, 6881), 12 + 2 * 6);
  CHECK_INT(reply_peers(0), 2);
  CHECK_INT(announce4(9, 4, 6881), 12); /* a torrent nobody knows */
  CHECK_INT(reply_peers(0), 0);
  CHECK_INT(g_refused_peers, 2);
  check_counters();

  /* No more than asked for, though it is not in the list itself */
  set_peer4(&g_ws, 4, 6881);
  CHECK_INT(go(&g_ws, 1, 1), 12 + 6);

  /* Who is known goes on, and may turn into a seeder */
  set_peer4(&g_ws, 1, 6881);
  OT_PEERFLAG(g_ws.peer) |= PEER_FLAG_SEEDING;
  CHECK_INT(go(&g_ws, 1, 50), 12 + 6);
  CHECK_INT(reply_peers(1), 1);
  CHECK_INT(g_refused_peers, 3);

  /* A place that becomes free is given away */
  stop4(&g_ws, 1, 2, 6881);
  announce4(1, 4, 6881);
  CHECK_INT(g_limited_peers, 3);
  CHECK_INT(g_refused_peers, 3);

  /* Also when it is time that frees it, which a newcomer notices */
  age(1, OT_PEER_TIMEOUT);
  CHECK_INT(announce4(1, 5, 6881), 12);
  CHECK_INT(g_limited_peers, 2);
  CHECK_INT(g_refused_peers, 3);
  check_counters();
  end();
}

static void case_full_of_torrents(void) {
  test_case("a tracker full of torrents takes peers of those it has");
  begin(0, 2, 0);
  announce4(1, 1, 6881);
  announce4(2, 1, 6881);
  CHECK_INT(announce4(3, 1, 6881), 12);
  CHECK_INT(g_refused_torrents, 1);
  announce4(2, 2, 6881);
  CHECK_INT(g_limited_peers, 3);
  check_counters();

  /* A download count is remembered for a day, but not if places are short */
  stop4(&g_ws, 1, 1, 6881);
  set_peer4(&g_ws, 1, 6881);
  OT_PEERFLAG(g_ws.peer) |= PEER_FLAG_SEEDING | PEER_FLAG_COMPLETED;
  go(&g_ws, 1, 50);
  age(1, OT_PEER_TIMEOUT);
  sweep(1);
  CHECK_INT(g_limited_torrents, 2);
  age(1, 2);
  sweep(1);
  CHECK_INT(g_limited_torrents, 1);
  announce4(3, 1, 6881);
  CHECK_INT(g_limited_torrents, 2);
  check_counters();
  end();
}

static void case_one_address(void) {
  unsigned int i;

  test_case("one address can not take all the places");
  begin(0, 0, 10);
  for (i = 0; i < 50; ++i)
    announce4(i, 0x01020304, (uint16_t)(1000 + i));
  CHECK_INT(g_limited_peers, 10);
  CHECK_INT(g_refused_ips, 40);
  announce4(3, 0x01020304, 1003); /* known */
  CHECK_INT(g_refused_ips, 40);
  announce4(3, 0x01020305, 1003); /* somebody else */
  CHECK_INT(g_limited_peers, 11);
  check_counters();

  stop4(&g_ws, 3, 0x01020304, 1003);
  announce4(70, 0x01020304, 1003);
  CHECK_INT(g_limited_peers, 11);
  announce4(71, 0x01020304, 1003);
  CHECK_INT(g_limited_peers, 11);

  /* Left behind when the torrent expires as a whole */
  age(70, OT_TORRENT_TIMEOUT + 1);
  sweep(70);
  announce4(71, 0x01020304, 1003);
  CHECK_INT(g_limited_peers, 11);
  check_counters();

  test_case("in IPv6 that is a network of 64 bits");
  for (i = 0; i < 20; ++i) {
    set_peer6(&g_ws, 1, (uint8_t)i);
    go(&g_ws, 5, 0);
  }
  CHECK_INT(g_limited_peers, 21);
  set_peer6(&g_ws, 2, 1);
  go(&g_ws, 5, 0);
  CHECK_INT(g_limited_peers, 22);
  check_counters();
  end();
}

static void *churn(void *arg) {
  struct ot_workstruct ws;
  uint32_t             state = (uint32_t)(uintptr_t)arg * 2654435761u + 1;
  int                  i;

  if (workstruct_init(&ws, G_INBUF_SIZE))
    return NULL;
  for (i = 0; i < 100000; ++i) {
    unsigned int which, ip;
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    which = state % 300;
    ip    = 1 + (state >> 10) % 40;
    if (state >> 30)
      set_peer4(&ws, ip, (uint16_t)(1 + (state >> 16) % 8)), go(&ws, which, 20);
    else
      stop4(&ws, which, ip, (uint16_t)(1 + (state >> 16) % 8));
    if (!(i % 64))
      age(which, OT_PEER_TIMEOUT / 3);
    if (!(i % 256))
      sweep(which);
  }
  workstruct_deinit(&ws);
  return NULL;
}

static void case_counts_hold_with_threads(void) {
  enum { THREADS = 4 };
  pthread_t thread[THREADS];
  uintptr_t i;

  test_case("counts are right after many threads changed them");
  begin(2000, 250, 200);
  for (i = 0; i < THREADS; ++i)
    CHECK_INT(pthread_create(thread + i, NULL, churn, (void *)(i + 1)), 0);
  for (i = 0; i < THREADS; ++i)
    pthread_join(thread[i], NULL);
  CHECK(g_refused_peers + g_refused_ips > 0);
  CHECK(g_refused_torrents > 0);
  CHECK(g_limited_peers > 0 && g_limited_peers <= 2000 + THREADS);
  CHECK(g_limited_torrents <= 250 + THREADS);
  check_counters();
  end();
}

void test_limit(void) {
  sigset_t hup;

  /* See test_clean */
  sigemptyset(&hup);
  sigaddset(&hup, SIGHUP);
  pthread_sigmask(SIG_BLOCK, &hup, NULL);

  CHECK_INT(workstruct_init(&g_ws, G_INBUF_SIZE), 0);
  case_nothing_is_limited_by_default();
  case_full_of_peers();
  case_full_of_torrents();
  case_one_address();
  case_counts_hold_with_threads();
  workstruct_deinit(&g_ws);
}
