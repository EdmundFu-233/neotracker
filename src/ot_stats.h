/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

#ifndef OT_STATS_H__
#define OT_STATS_H__

#include "trackerlogic.h"

typedef enum {
  EVENT_ACCEPT,
  EVENT_READ,
  EVENT_CONNECT, /* UDP only */
  EVENT_ANNOUNCE,
  EVENT_COMPLETED,
  EVENT_RENEW,
  EVENT_SYNC,
  EVENT_SCRAPE,
  EVENT_FULLSCRAPE_REQUEST,
  EVENT_FULLSCRAPE_REQUEST_GZIP,
  EVENT_FULLSCRAPE_REQUEST_ZSTD,
  EVENT_FULLSCRAPE, /* TCP only */
  EVENT_FAILED,
  EVENT_WOODPECKER,
  EVENT_CONNID_MISSMATCH
} ot_status_event;

void               stats_counters_register(struct ot_workstruct *ws);
void               stats_counters_retire(struct ot_workstruct *ws);

/* What was counted so far and for how many seconds, and to go on from there in
   another process. The latter is for before the first worker starts. */
int64_t            stats_get_totals(uint64_t totals[OT_COUNTER_COUNT]);
void               stats_set_totals(const uint64_t totals[OT_COUNTER_COUNT], int64_t uptime);

void               stats_issue_event(struct ot_workstruct *ws, ot_status_event event, PROTO_FLAG proto, uintptr_t event_data);
#ifdef WANT_RESTRICT_STATS
void               stats_note_source(struct ot_workstruct *ws, const char *peer_id);
/* For every announce that ws->peer sends. peer_id may be NULL */
static inline void stats_sample_source(struct ot_workstruct *ws, const char *peer_id) {
  if (!(++ws->announces & (OT_SOURCE_EVERY - 1)))
    stats_note_source(ws, peer_id);
}
#else
#define            stats_sample_source(ws, peer_id) ((void)(ws), (void)(peer_id))
#endif
/* One batch of datagrams, received and answered together */
void               stats_udp_batch(struct ot_workstruct *ws, int requests, int unsent, uint64_t handle_ns, uint64_t send_ns);
void               stats_deliver(int64_t sock, int tasktype);
void               stats_cleanup(void);
void               return_stats_for_tracker(char **reply, const char *reply_end, int mode, int format);
void               stats_return_tracker_version(char **reply, const char *reply_end);
void               stats_return_tracker_features(char **reply, const char *reply_end);
void               stats_init(void);
void               stats_deinit(void);

#endif
