/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

#ifndef OT_UDP_H__
#define OT_UDP_H__

#include <stdint.h>

#include "trackerlogic.h"

void udp_init(void);

/* How long the connection ids given out now have been in use. They change with
   every hour and are accepted for another one. */
ot_time udp_connectionid_age_minutes(void);

/* One thread reading one socket. Called once per worker. */
void udp_worker_install(int64_t sock);

/* Receive what has arrived, up to one batch, and answer it */
int  handle_udp6(int64_t serversocket, struct ot_workstruct *ws);

#endif
