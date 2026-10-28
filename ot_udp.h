/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever.

   $id$ */

#ifndef OT_UDP_H__
#define OT_UDP_H__

#include <stdint.h>

#include "trackerlogic.h"

void udp_init(void);
/* One thread reading one socket. Called once per worker. */
void udp_worker_install(int64_t sock);

/* Stop every worker installed above and wait for it to be gone */
void udp_workers_deinit(void);
int  handle_udp6(int64_t serversocket, struct ot_workstruct *ws);

#endif
