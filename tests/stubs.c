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
