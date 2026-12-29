/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

#ifndef OT_UDP_H__
#define OT_UDP_H__

#include <stdint.h>

#include "trackerlogic.h"

void udp_init(void);

/* Two words. Whoever knows them can make connection ids for any address. */
const uint64_t *udp_connectionid_key(void);
void            udp_set_connectionid_key(const uint64_t key[2]);

/* How long the connection ids given out now have been in use. They change with
   every hour and are accepted for another one. */
ot_time udp_connectionid_age_minutes(void);

/* One thread reading one socket. Called once per worker. */
void udp_worker_install(int64_t sock);

/* For how many microseconds a busy worker lets requests gather. 0, the default,
   has it answer whatever is there at once. */
#define OT_UDP_GATHER_MAX 1000
extern unsigned int g_udp_gather_us;

/* Receive what has arrived, up to one batch, and answer it. Returns how many
   requests there were. */
int  handle_udp6(int64_t serversocket, struct ot_workstruct *ws);

#endif
