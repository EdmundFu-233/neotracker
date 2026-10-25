/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever.

   $id$ */

/* Stubs for symbols the modules under test reference but never reach along
   the paths the tests exercise. If a test ever does reach one, the missing
   behaviour should be supplied here rather than the test weakened. */

/* Opentracker */
#include "trackerlogic.h"

/* ot_vector.c calls this from vector_clean_list, which no test drives yet. */
void free_peerlist(ot_peerlist *peer_list) { (void)peer_list; }

/* ot_accesslist.c is built with WANT_ACCESSLIST_BLACK so that the hash parser
   is reachable. These two belong to accesslist_readfile and the reload worker,
   neither of which any test drives. */
time_t       g_now_seconds;
volatile int g_opentracker_running;

/* ot_mutex.c wakes the main loop through the self pipe when a result is
   ready. The queue tests never get that far. */
int  g_self_pipe[2] = {-1, -1};
long io_trywrite(long d, const char *buf, long len) {
  (void)d;
  (void)buf;
  return len;
}
