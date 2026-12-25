/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever.

   $id$ */

/* System */
#include <pthread.h>
#include <stdatomic.h>
#include <errno.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/uio.h>

/* Libowfat */
#include "byte.h"
#include "io.h"
#include "uint32.h"

/* Opentracker */
#include "trackerlogic.h"
#include "ot_mutex.h"
#include "ot_stats.h"

/* The vector and its totals always change under the same bucket lock. */
static struct {
  pthread_mutex_t lock;
  ot_vector torrents;
  size_t peers, seeds;
} buckets[OT_BUCKET_COUNT];
static _Atomic size_t g_torrent_count;

extern int g_self_pipe[2];

static inline unsigned bucket_for( ot_hash hash ) {
  return uint32_read_big( (char*)hash ) >> OT_BUCKET_COUNT_SHIFT;
}

ot_vector *mutex_bucket_lock( int bucket ) {
  if( pthread_mutex_trylock( &buckets[bucket].lock ) ) {
    stats_issue_event( EVENT_BUCKET_LOCKED, 0, 0 );
    pthread_mutex_lock( &buckets[bucket].lock );
  }
  return &buckets[bucket].torrents;
}

ot_vector *mutex_bucket_lock_by_hash( ot_hash hash ) {
  return mutex_bucket_lock( bucket_for( hash ) );
}

void mutex_bucket_unlock( int bucket, int delta_torrentcount ) {
  if( delta_torrentcount )
    atomic_fetch_add_explicit( &g_torrent_count, delta_torrentcount, memory_order_relaxed );
  pthread_mutex_unlock( &buckets[bucket].lock );
}

void mutex_bucket_unlock_by_hash( ot_hash hash, int delta_torrentcount ) {
  mutex_bucket_unlock( bucket_for( hash ), delta_torrentcount );
}

size_t mutex_get_torrent_count( void ) {
  return atomic_load_explicit( &g_torrent_count, memory_order_relaxed );
}

void mutex_bucket_adjust( ot_hash hash, ptrdiff_t peers, ptrdiff_t seeds ) {
  unsigned bucket = bucket_for( hash );
  buckets[bucket].peers += peers;
  buckets[bucket].seeds += seeds;
}

/* One bucket at a time, as in the full iterator. Never lock the entire table. */
torrent_stats mutex_get_stats( void ) {
  torrent_stats stats = {0,0,0};
  for( int i=0; i<OT_BUCKET_COUNT; ++i ) {
    ot_vector *list = mutex_bucket_lock( i );
    stats.torrent_count += list->size;
    stats.peer_count += buckets[i].peers;
    stats.seed_count += buckets[i].seeds;
    mutex_bucket_unlock( i, 0 );
  }
  return stats;
}

/* Keep pending work separate from active jobs and completed responses.
   The worker count bounds searches by task ID. Only cancellation by socket
   needs to search pending or completed jobs. */
typedef struct ot_task {
  ot_taskid id;
  ot_tasktype type;
  int64 sock;
  int entries;
  struct iovec *iov;
  struct ot_task *next;
} ot_task;

typedef struct {
  ot_task *head, *tail;
} task_queue;

static task_queue pending_stats, pending_scrapes, running, completed;
static pthread_cond_t stats_ready, scrape_ready;
static pthread_mutex_t task_lock;
static ot_taskid next_id;

static void enqueue( task_queue *queue, ot_task *task ) {
  task->next = NULL;
  if( queue->tail )
    queue->tail->next = task;
  else
    queue->head = task;
  queue->tail = task;
}

static ot_task *detach( task_queue *queue, ot_task *prev ) {
  ot_task *task = prev ? prev->next : queue->head;
  if( !task ) return NULL;
  if( prev )
    prev->next = task->next;
  else
    queue->head = task->next;
  if( task == queue->tail ) queue->tail = prev;
  return task;
}

static ot_task *take_running( ot_taskid id ) {
  ot_task *prev = NULL;
  for( ot_task *task = running.head; task; task = task->next ) {
    if( task->id == id ) return detach( &running, prev );
    prev = task;
  }
  return NULL;
}

int mutex_workqueue_pushtask( int64 sock, ot_tasktype type ) {
  int stats = ( type & TASK_CLASS_MASK ) == TASK_STATS;
  if( !stats && ( type & TASK_CLASS_MASK ) != TASK_FULLSCRAPE ) return -1;
  ot_task *task = calloc( 1, sizeof(*task) );
  if( !task ) return -1;
  task->type = type;
  task->sock = sock;
  pthread_mutex_lock( &task_lock );
  enqueue( stats ? &pending_stats : &pending_scrapes, task );
  pthread_cond_signal( stats ? &stats_ready : &scrape_ready );
  pthread_mutex_unlock( &task_lock );
  return 0;
}

void mutex_workqueue_canceltask( int64 sock ) {
  task_queue *queues[] = { &running, &pending_stats, &pending_scrapes, &completed };
  pthread_mutex_lock( &task_lock );
  for( size_t i=0; i<sizeof(queues)/sizeof(*queues); ++i ) {
    ot_task *prev = NULL;
    for( ot_task *task = queues[i]->head; task; task = task->next ) {
      if( task->sock == sock ) {
        detach( queues[i], prev );
        pthread_mutex_unlock( &task_lock );
        for( int j=0; j<task->entries; ++j )
          munmap( task->iov[j].iov_base, task->iov[j].iov_len );
        free( task->iov );
        free( task );
        return;
      }
      prev = task;
    }
  }
  pthread_mutex_unlock( &task_lock );
}

ot_taskid mutex_workqueue_poptask( ot_tasktype *type ) {
  int stats = *type == TASK_STATS;
  task_queue *queue = stats ? &pending_stats : &pending_scrapes;
  pthread_mutex_lock( &task_lock );
  while( !queue->head )
    pthread_cond_wait( stats ? &stats_ready : &scrape_ready, &task_lock );
  ot_task *task = detach( queue, NULL );
  ot_taskid id = ++next_id;
  if( !id ) id = ++next_id;
  task->id = id;
  *type = task->type;
  enqueue( &running, task );
  pthread_mutex_unlock( &task_lock );
  return id;
}

void mutex_workqueue_pushsuccess( ot_taskid id ) {
  pthread_mutex_lock( &task_lock );
  ot_task *task = take_running( id );
  pthread_mutex_unlock( &task_lock );
  free( task );
}

int mutex_workqueue_pushresult( ot_taskid id, int entries, struct iovec *iov ) {
  pthread_mutex_lock( &task_lock );
  ot_task *task = take_running( id );
  if( !task ) {
    pthread_mutex_unlock( &task_lock );
    return -1; /* Cancelled. The worker still owns the response. */
  }
  task->entries = entries;
  task->iov = iov;
  int wake = !completed.head;
  enqueue( &completed, task );
  pthread_mutex_unlock( &task_lock );

  /* The event loop drains all completions. One byte wakes it for the batch. */
  if( wake ) {
    const char byte = 'o';
    while( write( g_self_pipe[1], &byte, 1 ) < 0 && errno == EINTR ) {}
  }
  return 0;
}

int64 mutex_workqueue_popresult( int *entries, struct iovec **iov ) {
  pthread_mutex_lock( &task_lock );
  ot_task *task = detach( &completed, NULL );
  pthread_mutex_unlock( &task_lock );
  if( !task ) return -1;
  int64 sock = task->sock;
  *entries = task->entries;
  *iov = task->iov;
  free( task );
  return sock;
}

void mutex_init( ) {
  pthread_mutex_init( &task_lock, NULL );
  pthread_cond_init( &stats_ready, NULL );
  pthread_cond_init( &scrape_ready, NULL );
  byte_zero( buckets, sizeof( buckets ) );
  g_torrent_count = 0;
  for( int i=0; i<OT_BUCKET_COUNT; ++i )
    pthread_mutex_init( &buckets[i].lock, NULL );
}

void mutex_deinit( ) {
  for( int i=0; i<OT_BUCKET_COUNT; ++i )
    pthread_mutex_destroy( &buckets[i].lock );
  pthread_mutex_destroy( &task_lock );
  pthread_cond_destroy( &stats_ready );
  pthread_cond_destroy( &scrape_ready );
}

const char *g_version_mutex_c = "$Source$: $Revision$\n";
