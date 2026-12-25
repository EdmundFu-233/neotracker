/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever.

   $id$ */

/* System */
#ifdef __linux__
#define _GNU_SOURCE /* recvmmsg, sendmmsg */
#endif
#include <stdlib.h>
#include <pthread.h>
#include <string.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/socket.h>
#include <netinet/in.h>
#endif
#ifdef __has_include
#if __has_include( <sys/random.h> )
#include <sys/random.h>
#define OT_HAVE_GETENTROPY
#endif
#endif

/* Libowfat */
#include "socket.h"
#include "io.h"

/* Opentracker */
#include "trackerlogic.h"
#include "ot_udp.h"
#include "ot_stats.h"
#include "ot_rijndael.h"

#define OT_UDP_BURST 32

static uint32_t g_rijndael_round_key[44] = {0};

static void udp_generate_rijndael_round_key() {
  uint8_t key[16];
  size_t i;
#ifdef OT_HAVE_GETENTROPY
  if( getentropy( key, sizeof(key) ) )
#endif
    for( i=0; i<sizeof(key); ++i ) key[i] = random() >> 8;
  rijndaelKeySetupEnc128( g_rijndael_round_key, key );
}

/* Connection ids encrypt the remote address and the current hour (age 0) or the
   previous one (age 1). Workers share nothing but the constant key. */
static void udp_make_connectionid( uint32_t connid[2], const ot_ip6 remoteip, int age ) {
  uint32_t plain[4], crypt[4], hour = (uint32_t)( g_now_minutes / 60 ) - age;
  int i;

  memcpy( plain, remoteip, sizeof( plain ) );
  for( i=0; i<4; ++i ) plain[i] ^= hour;
  rijndaelEncrypt128( g_rijndael_round_key, (uint8_t*)plain, (uint8_t*)crypt );
  connid[0] = crypt[0] ^ crypt[1];
  connid[1] = crypt[2] ^ crypt[3];
}

/* UDP implementation according to http://xbtt.sourceforge.net/udp_tracker_protocol.html
   Handles the packet in ws->inbuf. Returns the size of the reply in ws->outbuf, or 0 for none. */
static size_t udp_handle_packet( struct ot_workstruct *ws, const ot_ip6 remoteip, ssize_t byte_count ) {
  uint32_t   *inpacket = (uint32_t*)ws->inbuf;
  uint32_t   *outpacket = (uint32_t*)ws->outbuf;
  uint32_t    numwant, left, event;
  uint32_t    connid[2];
  uint16_t    port;
  size_t      scrape_count;

  stats_issue_event( EVENT_ACCEPT, FLAG_UDP, (uintptr_t)remoteip );
  stats_issue_event( EVENT_READ, FLAG_UDP, byte_count );

  /* Minimum udp tracker packet size, also catches error */
  if( byte_count < 16 )
    return 0;

  /* Generate the connection id we give out and expect to and from
     the requesting ip address, this prevents udp spoofing */
  udp_make_connectionid( connid, remoteip, 0 );

  /* Initialise hash pointer */
  ws->hash = NULL;
  ws->peer_id = NULL;

  /* If action is not a ntohl(a) == a == 0, then we
     expect the derived connection id in first 64 bit */
  if( inpacket[2] && ( inpacket[0] != connid[0] || inpacket[1] != connid[1] ) ) {
    /* If connection id does not match, try the one that was
       valid in the previous hour. Only if this also does not
       match, return an error packet */
    udp_make_connectionid( connid, remoteip, 1 );
    if( inpacket[0] != connid[0] || inpacket[1] != connid[1] ) {
      const size_t s = sizeof( "Connection ID missmatch." );
      outpacket[0] = htonl( 3 ); outpacket[1] = inpacket[3];
      memcpy( &outpacket[2], "Connection ID missmatch.", s );
      stats_issue_event( EVENT_CONNID_MISSMATCH, FLAG_UDP, 8 + s );
      return 8 + s;
    }
  }

  switch( ntohl( inpacket[2] ) ) {
    case 0: /* This is a connect action */
      /* look for udp bittorrent magic id */
      if( (ntohl(inpacket[0]) != 0x00000417) || (ntohl(inpacket[1]) != 0x27101980) )
        return 0;

      outpacket[0] = 0;
      outpacket[1] = inpacket[3];
      outpacket[2] = connid[0];
      outpacket[3] = connid[1];

      stats_issue_event( EVENT_CONNECT, FLAG_UDP, 16 );
      return 16;
    case 1: /* This is an announce action */
      /* Minimum udp announce packet size */
      if( byte_count < 98 )
        return 0;

      /* We do only want to know, if it is zero */
      left  = inpacket[64/4] | inpacket[68/4];

      numwant = ntohl( inpacket[92/4] );
      if (numwant > 200) numwant = 200;

      event    = ntohl( inpacket[80/4] );
      port     = *(uint16_t*)( ((char*)inpacket) + 96 );
      ws->hash = (ot_hash*)( ((char*)inpacket) + 16 );

      OT_SETIP( &ws->peer, remoteip );
      OT_SETPORT( &ws->peer, &port );
      OT_PEERFLAG( &ws->peer ) = 0;

      switch( event ) {
        case 1: OT_PEERFLAG( &ws->peer ) |= PEER_FLAG_COMPLETED; break;
        case 3: OT_PEERFLAG( &ws->peer ) |= PEER_FLAG_STOPPED; break;
        default: break;
      }

      if( !left )
        OT_PEERFLAG( &ws->peer )         |= PEER_FLAG_SEEDING;

      outpacket[0] = htonl( 1 );    /* announce action */
      outpacket[1] = inpacket[12/4];

      if( OT_PEERFLAG( &ws->peer ) & PEER_FLAG_STOPPED ) { /* Peer is gone. */
        ws->reply      = ws->outbuf;
        ws->reply_size = remove_peer_from_torrent( FLAG_UDP, ws );
      } else {
        ws->reply      = ws->outbuf + 8;
        ws->reply_size = 8 + add_peer_to_torrent_and_return_peers( FLAG_UDP, ws, numwant );
      }

      stats_issue_event( EVENT_ANNOUNCE, FLAG_UDP, ws->reply_size );
      return ws->reply_size;

    case 2: /* This is a scrape action */
      outpacket[0] = htonl( 2 );    /* scrape action */
      outpacket[1] = inpacket[12/4];

      for( scrape_count = 0; ( scrape_count < (size_t)(byte_count - 16) / 20 ) && ( scrape_count <= 74 ); scrape_count++ )
        return_udp_scrape_for_torrent( *(ot_hash*)( ((char*)inpacket) + 16 + 20 * scrape_count ), ((char*)outpacket) + 8 + 12 * scrape_count );

      stats_issue_event( EVENT_SCRAPE, FLAG_UDP, scrape_count );
      return 8 + 12 * scrape_count;
  }
  return 0;
}

#ifdef __linux__
/* Receive and answer a whole burst with one system call each. Requests never use
   more than 1516 bytes and replies at most 20 bytes plus 200 peers. */
#define OT_UDP_PACKET_SIZE 4096
struct udp_burst {
  struct mmsghdr          in[OT_UDP_BURST], out[OT_UDP_BURST];
  struct iovec            in_vec[OT_UDP_BURST], out_vec[OT_UDP_BURST];
  struct sockaddr_storage remote[OT_UDP_BURST];
  uint32_t                in_data[OT_UDP_BURST][OT_UDP_PACKET_SIZE/4];
  uint32_t                out_data[OT_UDP_BURST][OT_UDP_PACKET_SIZE/4];
};

int handle_udp6( int64 serversocket, struct ot_workstruct *ws ) {
  static _Thread_local struct udp_burst *burst;
  char *inbuf = ws->inbuf, *outbuf = ws->outbuf;
  int   i, received, sent = 0, replies = 0;

  if( !burst && !( burst = calloc( 1, sizeof(*burst) ) ) )
    exerr( "UDP buffer allocation failed." );

  for( i=0; i<OT_UDP_BURST; ++i ) {
    burst->in_vec[i] = (struct iovec){ burst->in_data[i], OT_UDP_PACKET_SIZE };
    burst->in[i].msg_hdr = (struct msghdr){ .msg_name = burst->remote + i, .msg_namelen = sizeof(*burst->remote),
                                            .msg_iov = burst->in_vec + i, .msg_iovlen = 1 };
  }

  /* Workers block for the first packet only */
  received = recvmmsg( serversocket, burst->in, OT_UDP_BURST, MSG_WAITFORONE, NULL );
  if( received <= 0 ) return 0;

  for( i=0; i<received; ++i ) {
    struct msghdr *from = &burst->in[i].msg_hdr;
    ot_ip6         remoteip = { 0,0,0,0,0,0,0,0,0,0,-1,-1 };
    size_t         reply_size;

    if( burst->remote[i].ss_family == AF_INET6 )
      memcpy( remoteip, &((struct sockaddr_in6*)from->msg_name)->sin6_addr, 16 );
    else
      memcpy( remoteip + 12, &((struct sockaddr_in*)from->msg_name)->sin_addr, 4 );

    ws->inbuf  = (char*)burst->in_data[i];
    ws->outbuf = (char*)burst->out_data[replies];
    if( !( reply_size = udp_handle_packet( ws, remoteip, burst->in[i].msg_len ) ) ) continue;

    burst->out_vec[replies] = (struct iovec){ ws->outbuf, reply_size };
    burst->out[replies].msg_hdr = (struct msghdr){ .msg_name = from->msg_name, .msg_namelen = from->msg_namelen,
                                                   .msg_iov = burst->out_vec + replies, .msg_iovlen = 1 };
    ++replies;
  }
  ws->inbuf  = inbuf;
  ws->outbuf = outbuf;

  while( sent < replies ) {
    int result = sendmmsg( serversocket, burst->out + sent, replies - sent, 0 );
    if( result > 0 )
      sent += result;
    else if( errno != EINTR )
      ++sent; /* Drop the reply that failed, not the ones after it */
  }

  return received == OT_UDP_BURST;
}
#else
int handle_udp6( int64 serversocket, struct ot_workstruct *ws ) {
  int i;
  for( i=0; i<OT_UDP_BURST; ++i ) {
    ot_ip6   remoteip;
    uint16_t remoteport;
    uint32_t scopeid;
    size_t   reply_size;
    ssize_t  byte_count = socket_recv6( serversocket, ws->inbuf, G_INBUF_SIZE, remoteip, &remoteport, &scopeid );

    if( byte_count < 0 ) return 0;
    if( ( reply_size = udp_handle_packet( ws, remoteip, byte_count ) ) )
      socket_send6( serversocket, ws->outbuf, reply_size, remoteip, remoteport, 0 );
  }
  return 1;
}
#endif

static void* udp_worker( void * args ) {
  int64 sock = (int64)args;
  struct ot_workstruct ws;
  memset( &ws, 0, sizeof(ws) );

  ws.inbuf=malloc(G_INBUF_SIZE);
  ws.outbuf=malloc(G_OUTBUF_SIZE);
#ifdef    _DEBUG_HTTPERROR
  ws.debugbuf=malloc(G_DEBUGBUF_SIZE);
#endif

  if( !ws.inbuf || !ws.outbuf ) exerr( "UDP buffer allocation failed." );
  while( g_opentracker_running )
    handle_udp6( sock, &ws );

  free( ws.inbuf );
  free( ws.outbuf );
#ifdef    _DEBUG_HTTPERROR
  free( ws.debugbuf );
#endif
  return NULL;
}

void udp_init( int64 sock, unsigned int worker_count ) {
  pthread_t thread_id;
  if( !g_rijndael_round_key[0] )
    udp_generate_rijndael_round_key();
#ifdef _DEBUG
  fprintf( stderr, " installing %d workers on udp socket %ld", worker_count, (unsigned long)sock );
#endif
  while( worker_count-- )
    if( pthread_create( &thread_id, NULL, udp_worker, (void *)sock ) )
      exerr( "Could not start UDP worker." );
}

const char *g_version_udp_c = "$Source$: $Revision$\n";
