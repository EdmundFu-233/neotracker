/* Exercise the real tracker data structures with a controlled clock. The only
   sockets are a loopback pair for the UDP protocol. */
#include <assert.h>
#define main opentracker_main
#include "../opentracker.c"
#undef main
#include "../ot_clean.h"

static int recount( ot_torrent *torrent, uintptr_t arg ) {
  torrent_stats *totals = (torrent_stats*)arg;
  ot_peerlist *list = torrent->peer_list;
  ot_vector *vec = &list->peers;
  size_t count = 1, peers = 0, seeds = 0;
  if( OT_PEERLIST_HASBUCKETS(list) ) {
    count = vec->size;
    vec = vec->data;
  }
  for( size_t i=0; i<count; ++i ) {
    ot_peer *items = vec[i].data;
    for( size_t j=0; j<vec[i].size; ++j ) {
      peers++;
      if( OT_PEERFLAG(items+j) & PEER_FLAG_SEEDING ) ++seeds;
    }
  }
  assert( list->peer_count == peers && list->seed_count == seeds );
  totals->torrent_count++;
  totals->peer_count += peers;
  totals->seed_count += seeds;
  return 0;
}

static void check( size_t torrents, size_t peers, size_t seeds ) {
  torrent_stats fast = mutex_get_stats(), actual = {0};
  iterate_all_torrents( recount, (uintptr_t)&actual );
  assert( actual.torrent_count == torrents && actual.peer_count == peers && actual.seed_count == seeds );
  assert( fast.torrent_count == torrents && fast.peer_count == peers && fast.seed_count == seeds );
  assert( mutex_get_torrent_count() == torrents );
}

static void update( struct ot_workstruct *ws, unsigned id, int flags ) {
  memcpy( &ws->peer, &id, sizeof(id) );
  OT_PEERFLAG(&ws->peer) = flags;
  if( flags & PEER_FLAG_STOPPED )
    remove_peer_from_torrent( FLAG_UDP, ws );
  else
    assert( add_peer_to_torrent_and_return_peers( FLAG_UDP, ws, 0 ) == 12 );
}

static void check_queue( void ) {
  int entries;
  struct iovec *iov;
  char bytes[4];
  ot_tasktype type = TASK_STATS;
  assert( pipe( g_self_pipe ) == 0 );
  assert( mutex_workqueue_pushtask( 1, TASK_STATS_PEERS ) == 0 );
  assert( mutex_workqueue_pushtask( 2, TASK_FULLSCRAPE ) == 0 );
  assert( mutex_workqueue_pushtask( 3, TASK_STATS_TOP10 ) == 0 );
  mutex_workqueue_canceltask( 3 );
  assert( mutex_workqueue_pushtask( 4, TASK_STATS_EVERYTHING ) == 0 );
  ot_taskid first = mutex_workqueue_poptask( &type );
  assert( type == TASK_STATS_PEERS );
  type = TASK_FULLSCRAPE;
  ot_taskid scrape = mutex_workqueue_poptask( &type );
  type = TASK_STATS;
  ot_taskid last = mutex_workqueue_poptask( &type );
  assert( type == TASK_STATS_EVERYTHING );
  mutex_workqueue_canceltask( 1 );
  assert( mutex_workqueue_pushresult( first, 0, NULL ) == -1 );
  assert( mutex_workqueue_pushresult( last, 0, NULL ) == 0 );
  assert( mutex_workqueue_pushresult( scrape, 0, NULL ) == 0 );
  assert( read( g_self_pipe[0], bytes, sizeof(bytes) ) == 1 );
  assert( mutex_workqueue_popresult( &entries, &iov ) == 4 );
  mutex_workqueue_canceltask( 2 );
  assert( mutex_workqueue_popresult( &entries, &iov ) == -1 );
  close( g_self_pipe[0] );
  close( g_self_pipe[1] );
}

/* Compare against the generic search, for uniform and for maliciously clustered hashes. */
static void check_torrent_search( void ) {
  for( int mode=0; mode<3; ++mode ) {
    ot_vector vec = {0};
    ot_hash hash;
    int found, expected;
    for( int i=0; i<6000; ++i ) {
      for( size_t j=0; j<sizeof(hash); ++j ) hash[j] = random() >> 8;
      hash[0] = 0; hash[1] &= 0x3f;                      /* All in bucket 0 */
      if( mode == 1 ) memset( hash, 0, 12 );             /* Equal prefixes */
      if( mode == 2 && i%8 ) memset( hash+1, 0xff, 4 );  /* Far from the guess */
      if( mode == 2 ) hash[1] &= 0x3f;
      if( i%3 == 0 ) hash[19] = 0;
      void *want = binary_search( hash, vec.data, vec.size, sizeof(ot_torrent), sizeof(hash), &expected );
      assert( vector_find_torrent( &vec, hash, &found ) == want );
      assert( !found == !expected );
      if( i%2 ) continue;
      ot_torrent *torrent = vector_find_or_insert_torrent( &vec, hash, &found );
      assert( torrent && !found == !expected );
      memcpy( torrent->hash, hash, sizeof(hash) );
    }
    ot_torrent *items = vec.data;
    for( size_t i=0; i<vec.size; ++i ) {
      assert( vector_find_torrent( &vec, items[i].hash, &found ) == items+i && found );
      assert( !i || memcmp( items[i-1].hash, items[i].hash, sizeof(hash) ) < 0 );
    }
    free( vec.data );
  }
}

/* Replies must hold distinct known peers, leechers first. */
static void check_selection( struct ot_workstruct *ws, unsigned peers ) {
  char reply[12 + 200*OT_PEER_COMPARE_SIZE], *old_reply = ws->reply;
  char *seen = malloc( peers );
  assert( seen );
  for( unsigned i=0; i<peers; ++i ) update( ws, i, i%3 ? PEER_FLAG_SEEDING : 0 );
  ws->reply = reply;
  for( int round=0; round<200; ++round ) {
    size_t want = 1 + round, got, seeding = 0;
    memset( seen, 0, peers );
    memset( &ws->peer, 0, sizeof(ws->peer) );
    got = add_peer_to_torrent_and_return_peers( FLAG_UDP, ws, want );
    if( want > peers ) want = peers;
    assert( got == 12 + want*OT_PEER_COMPARE_SIZE );
    for( size_t i=0; i<want; ++i ) {
      unsigned id;
      memcpy( &id, reply + 12 + i*OT_PEER_COMPARE_SIZE, sizeof(id) );
      assert( id < peers && !seen[id] );
      seen[id] = 1;
      if( id%3 ) seeding = 1; else assert( !seeding );
    }
  }
  ws->reply = old_reply;
  for( unsigned i=0; i<peers; ++i ) update( ws, i, PEER_FLAG_STOPPED );
  free( seen );
}

#ifndef WANT_V6
/* Some systems deliver loopback datagrams asynchronously. */
static int serve( int sock, struct ot_workstruct *ws ) {
  usleep( 20000 );
  int more = handle_udp6( sock, ws );
  usleep( 20000 );
  return more;
}

static void check_udp( void ) {
  struct ot_workstruct ws = { .inbuf = malloc( G_INBUF_SIZE ), .outbuf = malloc( G_OUTBUF_SIZE ) };
  struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr.s_addr = htonl( INADDR_LOOPBACK ) };
  socklen_t len = sizeof(addr);
  uint32_t packet[25] = { htonl(0x417), htonl(0x27101980), 0, htonl(7) }, reply[64], id[2];
  int server = socket( AF_INET, SOCK_DGRAM, 0 ), client = socket( AF_INET, SOCK_DGRAM, 0 );
  assert( ws.inbuf && ws.outbuf );
  noipv6 = 1;
  assert( !bind( server, (struct sockaddr*)&addr, sizeof(addr) ) );
  assert( !getsockname( server, (struct sockaddr*)&addr, &len ) );
  assert( !connect( client, (struct sockaddr*)&addr, sizeof(addr) ) );
  io_nonblock( server );
  io_nonblock( client );
  udp_init( -1, 0 );
  assert( !serve( server, &ws ) );

  g_now_seconds = 3600 * 1000;
  assert( send( client, packet, 16, 0 ) == 16 );
  assert( !serve( server, &ws ) );
  assert( recv( client, reply, sizeof(reply), 0 ) == 16 && !reply[0] && reply[1] == htonl(7) );
  memcpy( id, reply+2, sizeof(id) );

  /* More than one burst. Every fifth packet is too short and gets no answer. */
  memcpy( packet, id, sizeof(id) );
  packet[2] = htonl(2);
  for( unsigned i=0; i<40; ++i ) {
    packet[3] = i;
    assert( send( client, packet, i%5 ? 36 : 10, 0 ) > 0 );
  }
  assert( serve( server, &ws ) );
  assert( !serve( server, &ws ) );
  for( unsigned i=0; i<40; ++i ) if( i%5 ) {
    assert( recv( client, reply, sizeof(reply), 0 ) == 20 );
    assert( reply[0] == htonl(2) && reply[1] == i );
  }
  assert( recv( client, reply, sizeof(reply), 0 ) < 0 );

  /* Ids survive the change of the hour, but not the one after that. */
  for( int hour=0; hour<3; ++hour ) {
    g_now_seconds = 3600 * ( 1000 + hour ) + 3599;
    assert( send( client, packet, 36, 0 ) == 36 );
    assert( !serve( server, &ws ) );
    assert( recv( client, reply, sizeof(reply), 0 ) > 0 );
    assert( reply[0] == htonl( hour < 2 ? 2 : 3 ) );
  }
  close( server );
  close( client );
  free( ws.inbuf );
  free( ws.outbuf );
}
#endif

int main( void ) {
  ot_hash hash = {0};
  uint32_t reply[32];
  struct ot_workstruct ws = { .hash = &hash, .reply = (char*)reply };
  g_now_seconds = 1000000;
  mutex_init();
  for( unsigned i=0; i<9000; ++i )
    update( &ws, i, i%2 ? PEER_FLAG_SEEDING : 0 );
  check( 1, 9000, 4500 );
  update( &ws, 0, PEER_FLAG_SEEDING );
  update( &ws, 0, PEER_FLAG_SEEDING );
  check( 1, 9000, 4501 );
  update( &ws, 0, 0 );
  update( &ws, 1, PEER_FLAG_STOPPED );
  update( &ws, 1, PEER_FLAG_STOPPED );
  check( 1, 8999, 4499 );
  g_now_seconds += 60;
  update( &ws, 42, 0 );
  g_now_seconds += (OT_PEER_TIMEOUT-1)*60;
  clean_bucket( 0 );
  check( 1, 1, 0 );
  g_now_seconds += 60;
  clean_bucket( 0 );
  check( 1, 0, 0 );
  g_now_seconds += (OT_TORRENT_TIMEOUT+1)*60;
  for( unsigned i=1; i<100; i+=2 ) {
    hash[19] = i;
    update( &ws, i, PEER_FLAG_SEEDING );
  }
  clean_bucket( 0 );
  check( 50, 50, 50 );
  for( unsigned i=1; i<100; i+=2 ) {
    hash[19] = i;
    update( &ws, i, 0 );
  }
  check( 50, 50, 0 );
  g_now_seconds += (OT_TORRENT_TIMEOUT+1)*60;
  clean_bucket( 0 );
  check( 0, 0, 0 );

  /* Repeated same-minute churn must release even the split vector. */
  for( int round=0; round<10; ++round ) {
    for( unsigned i=0; i<9000; ++i ) update( &ws, i, PEER_FLAG_SEEDING );
    check( 1, 9000, 9000 );
    for( unsigned i=0; i<9000; ++i ) update( &ws, i, PEER_FLAG_STOPPED );
    check( 1, 0, 0 );
    ot_vector *bucket = mutex_bucket_lock( 0 );
    assert( !((ot_torrent*)bucket->data)->peer_list->peers.data );
    mutex_bucket_unlock( 0, 0 );
  }
  g_now_seconds += (OT_TORRENT_TIMEOUT+1)*60;
  clean_bucket( 0 );
  check( 0, 0, 0 );
  check_torrent_search();
  check_selection( &ws, 1 );
  check_selection( &ws, 150 );
  check_selection( &ws, 700 );
  check_selection( &ws, 9000 );
  check( 1, 0, 0 );
  check_queue();
#ifndef WANT_V6
  check_udp();
#endif
  mutex_deinit();
  puts( "Bucket totals, expiry, resizing, searches, peer selection, UDP and task cancellation OK" );
  return 0;
}
