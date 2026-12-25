/* Exercise the real tracker data structures with a controlled clock and no sockets. */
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
  check_queue();
  mutex_deinit();
  puts( "Bucket totals, expiry, resizing and task cancellation OK" );
  return 0;
}
