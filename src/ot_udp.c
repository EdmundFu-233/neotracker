/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

/* System */
#include <arpa/inet.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Opentracker */
#include "ot_ip.h"
#include "ot_limit.h"
#include "ot_mutex.h"
#include "ot_random.h"
#include "ot_siphash.h"
#include "ot_socket.h"
#include "ot_worker.h"
#include "ot_stats.h"
#include "ot_udp.h"
#include "trackerlogic.h"

/* BEP 15: "Up to about 74 torrents can be scraped at once" */
#define OT_MAX_SCRAPE_UDP 74

/* Chosen once, before the first worker starts, and only read from then on */
static uint64_t g_connectionid_key[2];

/* The connection id for an ip address is SipHash-2-4 over the address and the
   current hour, or the previous one at age 1. Workers share nothing but the
   key, so there is no rotation for two of them to race for. */
static void udp_make_connectionid(uint32_t connid[2], const ot_ip6 remoteip, int age) {
  uint64_t message[3], id;

  memcpy(message, remoteip, sizeof(ot_ip6));
  message[2] = (uint64_t)(time_now_minutes() / 60 - age);
  id         = siphash(g_connectionid_key, message, 3);
  memcpy(connid, &id, sizeof(id));
}

/* BEP 15 packet layouts, as byte offsets into the datagram */
enum {
  /* Every request starts alike */
  UDP_REQUEST_CONNECTION_ID_OFFSET  = 0,
  UDP_REQUEST_ACTION_OFFSET         = 8,
  UDP_REQUEST_TRANSACTION_ID_OFFSET = 12,
  UDP_REQUEST_HEADER_SIZE           = 16,

  UDP_ANNOUNCE_INFO_HASH_OFFSET     = 16,
  UDP_ANNOUNCE_PEER_ID_OFFSET       = 36,
  UDP_ANNOUNCE_LEFT_OFFSET          = 64, /* 64 bit */
  UDP_ANNOUNCE_EVENT_OFFSET         = 80,
  UDP_ANNOUNCE_NUM_WANT_OFFSET      = 92,
  UDP_ANNOUNCE_PORT_OFFSET          = 96, /* 16 bit */
  UDP_ANNOUNCE_SIZE                 = 98,

  UDP_SCRAPE_INFO_HASH_OFFSET       = 16,

  /* And so does every reply */
  UDP_REPLY_ACTION_OFFSET           = 0,
  UDP_REPLY_TRANSACTION_ID_OFFSET   = 4,
  UDP_REPLY_HEADER_SIZE             = 8
};

enum { UDP_ACTION_CONNECT = 0, UDP_ACTION_ANNOUNCE = 1, UDP_ACTION_SCRAPE = 2, UDP_ACTION_ERROR = 3 };
enum { UDP_EVENT_COMPLETED = 1, UDP_EVENT_STOPPED = 3 };

/* What a client puts where the connection id goes, when it asks for one */
static const uint8_t g_udp_protocol_id[8] = {0x00, 0x00, 0x04, 0x17, 0x27, 0x10, 0x19, 0x80};

static uint32_t udp_read32(const char *packet, size_t offset) {
  uint32_t value;
  memcpy(&value, packet + offset, sizeof(value));
  return ntohl(value);
}

/* Returns where the rest of the reply goes */
static char *udp_reply_header(char *reply, uint32_t action, const char *request) {
  action = htonl(action);
  memcpy(reply + UDP_REPLY_ACTION_OFFSET, &action, sizeof(action));
  memcpy(reply + UDP_REPLY_TRANSACTION_ID_OFFSET, request + UDP_REQUEST_TRANSACTION_ID_OFFSET, sizeof(uint32_t));
  return reply + UDP_REPLY_HEADER_SIZE;
}

static size_t udp_make_error(struct ot_workstruct *ws, const char *message) {
  size_t size  = strlen(message) + 1;
  char  *reply = udp_reply_header(ws->outbuf, UDP_ACTION_ERROR, ws->inbuf);

  memcpy(reply, message, size);
  return ws->reply_size = UDP_REPLY_HEADER_SIZE + size;
}

/* UDP implementation according to http://xbtt.sourceforge.net/udp_tracker_protocol.html
   Handles the packet in ws->inbuf. Returns the size of the reply in ws->outbuf,
   or 0 if there is nothing to say. */
static size_t udp_handle_packet(struct ot_workstruct *ws, const ot_ip6 remoteip, size_t byte_count) {
  const char *request = ws->inbuf;
  char       *reply;
  uint32_t    left, event, numwant;
  uint32_t    connid[2];
  uint32_t    action;
  uint16_t    port;
  size_t      scrape_count, max_peers, i;
  ot_hash    *hashes;

  stats_issue_event(ws, EVENT_ACCEPT, FLAG_UDP, (uintptr_t)remoteip);
  stats_issue_event(ws, EVENT_READ, FLAG_UDP, byte_count);

  /* Minimum udp tracker packet size, also catches error */
  if (byte_count < UDP_REQUEST_HEADER_SIZE)
    return 0;

  /* Get action to take. Ignore error messages and broken packets */
  action = udp_read32(request, UDP_REQUEST_ACTION_OFFSET);
  if (action > UDP_ACTION_SCRAPE)
    return 0;

  /* Generate the connection id we give out and expect to and from
     the requesting ip address, this prevents udp spoofing */
  udp_make_connectionid(connid, remoteip, 0);

  /* Initialise hash pointer */
  ws->hash    = NULL;
  ws->peer_id = NULL;

  /* If action is not connect, then we expect the derived
     connection id in first 64 bit */
  if (action != UDP_ACTION_CONNECT && memcmp(request + UDP_REQUEST_CONNECTION_ID_OFFSET, connid, sizeof(connid))) {
    /* If connection id does not match, try the one that was
       valid in the previous hour. Only if this also does not
       match, return an error packet */
    udp_make_connectionid(connid, remoteip, 1);
    if (memcmp(request + UDP_REQUEST_CONNECTION_ID_OFFSET, connid, sizeof(connid))) {
      static const char err_idmiss[] = "Connection ID missmatch.";

      /* Nobody has vouched for this address yet, so it is not sent more
         than was sent in its name */
      stats_issue_event(ws, EVENT_CONNID_MISSMATCH, FLAG_UDP, byte_count);
      if (byte_count < UDP_REPLY_HEADER_SIZE + sizeof(err_idmiss))
        return 0;
      return udp_make_error(ws, err_idmiss);
    }
  }

  switch (action) {
  case UDP_ACTION_CONNECT:
    if (memcmp(request + UDP_REQUEST_CONNECTION_ID_OFFSET, g_udp_protocol_id, sizeof(g_udp_protocol_id)))
      return 0;

    reply  = udp_reply_header(ws->outbuf, UDP_ACTION_CONNECT, request);
    memcpy(reply, connid, sizeof(connid));
    reply += sizeof(connid);

    stats_issue_event(ws, EVENT_CONNECT, FLAG_UDP, reply - ws->outbuf);
    return reply - ws->outbuf;

  case UDP_ACTION_ANNOUNCE:
    if (byte_count < UDP_ANNOUNCE_SIZE)
      return 0;

    /* We do only want to know, if it is zero */
    left     = udp_read32(request, UDP_ANNOUNCE_LEFT_OFFSET) | udp_read32(request, UDP_ANNOUNCE_LEFT_OFFSET + sizeof(uint32_t));
    event    = udp_read32(request, UDP_ANNOUNCE_EVENT_OFFSET);
    numwant  = udp_read32(request, UDP_ANNOUNCE_NUM_WANT_OFFSET);
    ws->hash = (ot_hash *)(ws->inbuf + UDP_ANNOUNCE_INFO_HASH_OFFSET);

    /* The peer keeps its port the way it came over the wire */
    memcpy(&port, request + UDP_ANNOUNCE_PORT_OFFSET, sizeof(port));

    OT_SETIP(ws->peer, remoteip);
    OT_SETPORT(ws->peer, &port);
    OT_PEERFLAG(ws->peer) = 0;

    if (event == UDP_EVENT_COMPLETED)
      OT_PEERFLAG(ws->peer) |= PEER_FLAG_COMPLETED;
    if (event == UDP_EVENT_STOPPED)
      OT_PEERFLAG(ws->peer) |= PEER_FLAG_STOPPED;
    if (!left)
      OT_PEERFLAG(ws->peer) |= PEER_FLAG_SEEDING;

    ws->reply = udp_reply_header(ws->outbuf, UDP_ACTION_ANNOUNCE, request);

    if (OT_PEERFLAG(ws->peer) & PEER_FLAG_STOPPED) { /* Peer is gone. */
      ws->reply_size = remove_peer_from_torrent(FLAG_UDP, ws);
    } else {
      /* List of peers should fit in a single UDP packet */
      max_peers = ip_is_v4mapped(remoteip) ? OT_MAX_PEERS_UDP4 : OT_MAX_PEERS_UDP6;
      if (numwant > max_peers)
        numwant = max_peers;

      stats_sample_source(ws, request + UDP_ANNOUNCE_PEER_ID_OFFSET);
      ws->reply_size = add_peer_to_torrent_and_return_peers(FLAG_UDP, ws, numwant);

      /* The announce path answers a refusal itself, so nothing is left here
         but a tracker that could not get the memory to track the torrent */
      if (!ws->reply_size)
        return udp_make_error(ws, "Tracker is out of resources, try again later.");
    }
    ws->reply_size += UDP_REPLY_HEADER_SIZE;

    stats_issue_event(ws, EVENT_ANNOUNCE, FLAG_UDP, ws->reply_size);
    return ws->reply_size;

  case UDP_ACTION_SCRAPE:
    scrape_count = (byte_count - UDP_SCRAPE_INFO_HASH_OFFSET) / sizeof(ot_hash);
    if (scrape_count > OT_MAX_SCRAPE_UDP)
      scrape_count = OT_MAX_SCRAPE_UDP;

    hashes = (ot_hash *)(ws->inbuf + UDP_SCRAPE_INFO_HASH_OFFSET);
    reply  = udp_reply_header(ws->outbuf, UDP_ACTION_SCRAPE, request);
    for (i = 0; i < scrape_count; ++i)
      reply += return_udp_scrape_for_torrent(hashes[i], reply);

    stats_issue_event(ws, EVENT_SCRAPE, FLAG_UDP, scrape_count);
    return reply - ws->outbuf;
  }
  return 0;
}

/* On a large tracker most of an announce is spent waiting for memory that is
   in no cache: the bucket, the torrent, its peerlist and the peers, each found
   through the one before. Taking these steps for the whole batch at a time
   lets the waits overlap. */
static void udp_prefetch(ot_socket_batch *batch, int received) {
  const uint8_t *hashes[OT_SOCKET_BATCH];
  int            i, step, count = 0;

  for (i = 0; i < received; ++i) {
    ot_ip6      remoteip;
    size_t      byte_count;
    const char *request = socket_batch_request(batch, i, &byte_count, remoteip);

    /* Announces and scrapes have their first hash in the same place */
    if (byte_count >= UDP_SCRAPE_INFO_HASH_OFFSET + sizeof(ot_hash) && udp_read32(request, UDP_REQUEST_ACTION_OFFSET) != UDP_ACTION_CONNECT) {
      hashes[count++] = (const uint8_t *)request + UDP_SCRAPE_INFO_HASH_OFFSET;
      limit_prefetch_ip(remoteip);
    }
  }

  for (step = 0; step < OT_PREFETCH_STEPS; ++step)
    for (i = 0; i < count; ++i)
      mutex_prefetch(hashes[i], (ot_prefetch_step)step);
}

int handle_udp6(int64_t serversocket, struct ot_workstruct *ws) {
  char    *inbuf = ws->inbuf, *outbuf = ws->outbuf;
  uint64_t received_at, handled_at;
  int      i, received, unsent;

  if (!ws->udp_batch && !(ws->udp_batch = socket_batch_new()))
    exerr("Could not allocate udp buffers.");

  if ((received = socket_batch_recv((int)serversocket, ws->udp_batch)) <= 0)
    return 0;
  received_at = time_now_ns();
  if (received > 1)
    udp_prefetch(ws->udp_batch, received);

  for (i = 0; i < received; ++i) {
    ot_ip6 remoteip;
    size_t byte_count, reply_size;

    ws->inbuf  = socket_batch_request(ws->udp_batch, i, &byte_count, remoteip);
    ws->outbuf = socket_batch_reply(ws->udp_batch);
    if ((reply_size = udp_handle_packet(ws, remoteip, byte_count)))
      socket_batch_queue(ws->udp_batch, i, reply_size);
  }
  ws->inbuf  = inbuf;
  ws->outbuf = outbuf;

  handled_at = time_now_ns();
  unsent     = socket_batch_send((int)serversocket, ws->udp_batch);
  stats_udp_batch(ws, received, unsent, handled_at - received_at, time_now_ns() - handled_at);
  return received;
}

/* Being woken costs more than answering a request, and while requests trickle
   in one by one there is a wake for each. If enough of them can be expected
   within the time we may take, sleep for that long and have one wake for all.

   Not worth it if the last batch was large: there is no need to wait then. Not
   done if few are to be expected, so that a quiet tracker answers at once. */
unsigned int g_udp_gather_us = 0;

#define GATHER_WORTHWHILE 4 /* requests */
#define GATHER_SCALE      16

typedef struct {
  uint64_t last;     /* when we were here before */
  int      expected; /* requests while gathering, times GATHER_SCALE, on average */
} udp_gather_state;

static void udp_gather(udp_gather_state *state, int received) {
  uint64_t now = time_now_ns(), gap = now - state->last, window = (uint64_t)g_udp_gather_us * 1000, expected;

  expected         = (uint64_t)received * window * GATHER_SCALE / (gap ? gap : 1);
  if (expected > OT_SOCKET_BATCH * GATHER_SCALE)
    expected = OT_SOCKET_BATCH * GATHER_SCALE;
  state->last      = now;
  state->expected += ((int)expected - state->expected) / 8;

  if (received < OT_SOCKET_BATCH / 2 && state->expected >= GATHER_WORTHWHILE * GATHER_SCALE) {
    struct timespec pause = {0, (long)window};
    nanosleep(&pause, NULL);
  }
}

static void udp_run(struct ot_worker *me) {
  udp_gather_state gather = {time_now_ns(), 0};

  while (g_opentracker_running) {
    int received = handle_udp6(me->sock, &me->ws);

    if (g_udp_gather_us && received > 0)
      udp_gather(&gather, received);
  }
}

ot_time udp_connectionid_age_minutes(void) { return time_now_minutes() % 60; }

const uint64_t *udp_connectionid_key(void) { return g_connectionid_key; }

void udp_set_connectionid_key(const uint64_t key[2]) { memcpy(g_connectionid_key, key, sizeof(g_connectionid_key)); }

void udp_init(void) {
  random_bytes(g_connectionid_key, sizeof(g_connectionid_key));
}

void udp_worker_install(int64_t sock) {
#ifdef _DEBUG
  fprintf(stderr, "Installing a worker on udp socket %ld\n", (unsigned long)sock);
#endif
  socket_set_blocking((int)sock, 1);

  if (worker_start(udp_run, sock) == -1)
    fprintf(stderr, "Warning: could not install a udp worker, this socket stays with the workers already running.\n");
}
