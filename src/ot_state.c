/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

/* System */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Opentracker */
#include "ot_accesslist.h"
#include "ot_clean.h"
#include "ot_limit.h"
#include "ot_mutex.h"
#include "ot_state.h"
#include "ot_stats.h"
#include "ot_udp.h"
#include "ot_vector.h"
#include "trackerlogic.h"

/* The file is a head, the counters, and for every torrent an entry followed by
   its v4 and then its v6 peers as they are in memory. All of these are whole
   words, which the sum at the very end is made of. */
#define STATE_MAGIC 0x3145544154532d54ULL /* "T-STATE1", as long as bytes are ordered like ours */

typedef struct {
  uint64_t magic;
  int64_t  saved_at; /* wall clock, in seconds */
  int64_t  uptime;
  uint64_t connectionid_key[2];
  uint64_t counters; /* how many follow */
  uint64_t unused;
} state_head;

typedef struct {
  ot_hash  hash;
  uint32_t down_count;
  uint32_t age; /* minutes since the peers' ages were last brought up to date */
  uint32_t peers4;
  uint32_t peers6;
  uint32_t unused;
} state_torrent;

_Static_assert(sizeof(state_head) % 8 == 0 && sizeof(state_torrent) == 40 && OT_PEER_SIZE4 == 8, "entries have to be whole words");

const char *g_state_file;
static int  g_state_is_kept;

int         state_is_kept(void) { return g_state_is_kept; }

/* Finds files that were cut short or damaged, not ones made up on purpose */
static uint64_t state_sum(uint64_t sum, const void *data, size_t size) {
  const uint8_t *bytes = data;
  uint64_t       word;

  for (; size; size -= sizeof(word), bytes += sizeof(word)) {
    memcpy(&word, bytes, sizeof(word));
    sum  = (sum ^ word) * 0x9e3779b97f4a7c15ULL;
    sum ^= sum >> 29;
  }
  return sum;
}

/* What fills the last word of an odd number of v6 peers */
static size_t state_padding(size_t size) { return -size % 8; }

/* The new file is written next to the old one, which it replaces when done */
static FILE *state_create(char **temporary) {
  size_t length = strlen(g_state_file) + sizeof(".new");
  int    fd;
  FILE  *file = NULL;

  if (!(*temporary = malloc(length)))
    return NULL;
  snprintf(*temporary, length, "%s.new", g_state_file);
  unlink(*temporary);
  if ((fd = open(*temporary, O_WRONLY | O_CREAT | O_EXCL, 0600)) != -1 && !(file = fdopen(fd, "wb")))
    close(fd);
  if (!file) {
    free(*temporary);
    *temporary = NULL;
  }
  return file;
}

/* ------------------------------------------------------------------ saving */

typedef struct {
  FILE    *file;
  uint64_t sum;
} state_writer;

static void state_write(state_writer *writer, const void *data, size_t size) {
  if (size) {
    fwrite(data, 1, size, writer->file); /* errors stick to the file */
    writer->sum = state_sum(writer->sum, data, size);
  }
}

static void state_write_peers(state_writer *writer, const ot_vector *peers, size_t peer_size) {
  const ot_vector *bucket = peers;
  size_t           num_buckets = 1, size = vector_peer_count(peers) * peer_size, i;
  uint8_t         *whole;

  if (!size)
    return;
  if (OT_VECTOR_HASBUCKETS(peers)) {
    num_buckets = peers->size;
    bucket      = peers->data;
  }

  /* The words of the sum must not depend on where buckets end */
  if (!(whole = calloc(1, size + state_padding(size))))
    exerr("Out of memory while saving the state.");
  for (size = i = 0; i < num_buckets; ++i) {
    if (bucket[i].size)
      memcpy(whole + size, bucket[i].data, bucket[i].size * peer_size);
    size += bucket[i].size * peer_size;
  }
  state_write(writer, whole, size + state_padding(size));
  free(whole);
}

void state_save(void) {
  uint64_t     started = time_now_ns(), counters[OT_COUNTER_COUNT];
  size_t       torrents_saved = 0, peers_saved = 0, i;
  state_writer writer = {0};
  state_head   head   = {0};
  char        *temporary;
  int          bucket, failed;

  if (!g_state_file)
    return;
  if (!(writer.file = state_create(&temporary))) {
    fprintf(stderr, "Could not save the state to %s: %s\n", g_state_file, strerror(errno));
    return;
  }

  head.magic    = STATE_MAGIC;
  head.saved_at = (int64_t)time(NULL);
  head.uptime   = stats_get_totals(counters);
  head.counters = OT_COUNTER_COUNT;
  memcpy(head.connectionid_key, udp_connectionid_key(), sizeof(head.connectionid_key));
  state_write(&writer, &head, sizeof(head));
  state_write(&writer, counters, sizeof(counters));

  /* The cleaner is still at work */
  for (bucket = 0; bucket < OT_BUCKET_COUNT; ++bucket) {
    ot_vector  *torrents_list = mutex_bucket_lock(bucket);
    ot_torrent *torrents      = torrents_list->data;

    for (i = 0; i < torrents_list->size; ++i) {
      ot_peerlist  *peer_list = torrents[i].peer_list;
      state_torrent entry     = {.down_count = torrents[i].down_count, .age = (uint32_t)time_since_minutes(torrents[i].base)};

      memcpy(entry.hash, torrents[i].hash, sizeof(ot_hash));
      if (peer_list) {
        entry.peers4 = (uint32_t)vector_peer_count(&peer_list->peers4);
        entry.peers6 = (uint32_t)vector_peer_count(&peer_list->peers6);
      }
      peers_saved += (size_t)entry.peers4 + entry.peers6;
      state_write(&writer, &entry, sizeof(entry));
      if (peer_list) {
        state_write_peers(&writer, &peer_list->peers4, OT_PEER_SIZE4);
        state_write_peers(&writer, &peer_list->peers6, OT_PEER_SIZE6);
      }
    }
    torrents_saved += torrents_list->size;
    mutex_bucket_unlock(bucket, 0);
  }

  /* Inverted, as a sum over itself is zero, and zeros could follow unnoticed */
  writer.sum = ~writer.sum;
  fwrite(&writer.sum, 1, sizeof(writer.sum), writer.file);

  failed  = ferror(writer.file);
  failed |= fclose(writer.file);
  if (failed || rename(temporary, g_state_file)) {
    fprintf(stderr, "Could not save the state to %s: %s\n", g_state_file, strerror(errno));
    unlink(temporary);
  } else
    fprintf(stderr, "Saved %zu torrents and %zu peers in %u ms.\n", torrents_saved, peers_saved, (unsigned)((time_now_ns() - started) / 1000000));
  free(temporary);
}

/* ----------------------------------------------------------------- loading */

/* Lets the peers grow older by age and moves those that are still wanted to
   the front. Returns how many. */
static size_t state_age_peers(ot_peer *peers, size_t count, size_t peer_size, uint64_t age, size_t *seeds) {
  ot_peer *from = peers, *to = peers;

  for (; count--; from += peer_size) {
    uint64_t minutes = OT_PEERTIME(from, peer_size) + age;

    if (minutes >= (uint64_t)g_peer_timeout)
      continue;
    OT_PEERTIME(from, peer_size)  = (uint8_t)minutes;
    *seeds                       += !!(OT_PEERFLAG_D(from, peer_size) & PEER_FLAG_SEEDING);
    memmove(to, from, peer_size);
    to += peer_size;
  }
  return (size_t)(to - peers) / peer_size;
}

/* Returns -1 if there is no memory left, otherwise the number of peers */
static ssize_t state_add_torrent(const state_torrent *entry, ot_peer *peers4, ot_peer *peers6, uint64_t age) {
  size_t       seeds = 0, count4, count6;
  int          exactmatch;
  ot_time      now = time_now_minutes();
  ot_vector   *torrents_list;
  ot_torrent  *torrent;
  ot_peerlist *peer_list = NULL;

  age    += entry->age;
  count4  = state_age_peers(peers4, entry->peers4, OT_PEER_SIZE4, age, &seeds);
  count6  = state_age_peers(peers6, entry->peers6, OT_PEER_SIZE6, age, &seeds);

  /* Without peers all there is to keep is the count, for as long as usual */
  if (!(count4 + count6) && (!entry->down_count || age > (uint64_t)g_empty_torrent_timeout || age > OT_TORRENT_TIMEOUT))
    return 0;

  torrents_list = mutex_bucket_lock_by_hash(entry->hash);
  if (!accesslist_hashisvalid(entry->hash)) {
    mutex_bucket_unlock_by_hash(entry->hash, 0);
    return 0;
  }

  if (count4 + count6) {
    if (!(peer_list = calloc(1, sizeof(*peer_list))) || vector_from_peers(&peer_list->peers4, peers4, count4, OT_PEER_SIZE4) ||
        vector_from_peers(&peer_list->peers6, peers6, count6, OT_PEER_SIZE6))
      goto fail;
    peer_list->seed_count = (uint32_t)seeds;
  }

  torrent = vector_find_or_insert_torrent(torrents_list, entry->hash, &exactmatch);
  if (!torrent)
    goto fail;
  if (exactmatch) { /* there already, from a file given with -l */
    mutex_bucket_count_peers(entry->hash, -(int)torrent_peer_count(torrent), -(int)torrent_seed_count(torrent));
    limit_count_ips(torrent->peer_list, -1);
    free_peerlist(torrent->peer_list);
  }
  memset(torrent, 0, sizeof(*torrent));
  memcpy(torrent->hash, entry->hash, sizeof(ot_hash));
  torrent->peer_list  = peer_list;
  torrent->down_count = entry->down_count;
  torrent->base       = peer_list ? (uint32_t)now : now > (ot_time)age ? (uint32_t)(now - (ot_time)age) : 0;

  /* These were there before, so they are taken back even if that is too many */
  mutex_bucket_count_peers(entry->hash, (int)(count4 + count6), (int)seeds);
  limit_count_ips(peer_list, 1);
  mutex_bucket_unlock_by_hash(entry->hash, !exactmatch);
  return (ssize_t)(count4 + count6);

fail:
  free_peerlist(peer_list);
  mutex_bucket_unlock_by_hash(entry->hash, 0);
  return -1;
}

/* Adds what is in the file. Returns why it can not be used, or NULL. Nothing
   is added in the first case. */
static const char *state_read(uint8_t *data, size_t size, size_t *torrents, size_t *peers) {
  state_head head;
  uint8_t   *at = data + sizeof(head), *end = data + size - sizeof(uint64_t);
  uint64_t   sum, age;
  time_t     now = time(NULL);

  if (size < sizeof(head) + sizeof(sum) || size % 8)
    return "it is incomplete";
  memcpy(&head, data, sizeof(head));
  if (head.magic != STATE_MAGIC)
    return "it was not written by this kind of tracker";
  memcpy(&sum, end, sizeof(sum));
  if (sum != ~state_sum(0, data, size - sizeof(sum)))
    return "it is damaged";
  if (head.counters > (size_t)(end - at) / sizeof(uint64_t))
    return "it makes no sense";

  /* The clock may have been set back meanwhile */
  age = (int64_t)now > head.saved_at ? (uint64_t)((int64_t)now - head.saved_at) / 60 : 0;

  udp_set_connectionid_key(head.connectionid_key);
  if (head.counters == OT_COUNTER_COUNT) {
    uint64_t counters[OT_COUNTER_COUNT];
    memcpy(counters, at, sizeof(counters));
    stats_set_totals(counters, head.uptime + ((int64_t)now > head.saved_at ? (int64_t)now - head.saved_at : 0));
  } else
    fprintf(stderr, "Warning: this version counts other things than the last one, statistics start from zero.\n");
  at += head.counters * sizeof(uint64_t);

  while ((size_t)(end - at) >= sizeof(state_torrent)) {
    state_torrent entry;
    uint64_t      size4, size6;
    ssize_t       added;

    memcpy(&entry, at, sizeof(entry));
    at    += sizeof(entry);
    size4  = (uint64_t)entry.peers4 * OT_PEER_SIZE4;
    size6  = (uint64_t)entry.peers6 * OT_PEER_SIZE6;
    if (size4 + size6 + state_padding(size6) > (uint64_t)(end - at))
      break;

    if ((added = state_add_torrent(&entry, at, at + size4, age)) < 0) {
      fprintf(stderr, "Warning: out of memory, not all torrents were restored.\n");
      break;
    }
    *peers    += (size_t)added;
    *torrents += 1;
    at        += size4 + size6 + state_padding(size6);
  }
  return NULL;
}

void state_load(void) {
  uint64_t    started = time_now_ns();
  size_t      torrents = 0, peers = 0;
  struct stat info;
  const char *problem;
  uint8_t    *data;
  char       *temporary;
  FILE       *probe;
  int         fd;

  if (!g_state_file)
    return;

  /* Better to hear of it now than when it is too late */
  if ((probe = state_create(&temporary))) {
    fclose(probe);
    unlink(temporary);
    free(temporary);
    g_state_is_kept = 1;
  } else
    fprintf(stderr, "Warning: can not write to %s, the state is not going to be saved: %s\n", g_state_file, strerror(errno));

  if ((fd = open(g_state_file, O_RDONLY)) == -1) {
    if (errno != ENOENT)
      fprintf(stderr, "Warning: can not read the state from %s: %s\n", g_state_file, strerror(errno));
    return;
  }
  /* Private, as the ages of peers are changed in place */
  if (fstat(fd, &info) || !info.st_size || (data = mmap(NULL, (size_t)info.st_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0)) == MAP_FAILED) {
    fprintf(stderr, "Warning: can not read the state from %s.\n", g_state_file);
    close(fd);
    return;
  }
  close(fd);

  problem = state_read(data, (size_t)info.st_size, &torrents, &peers);
  munmap(data, (size_t)info.st_size);
  if (problem) {
    fprintf(stderr, "Warning: the state in %s was not used, %s.\n", g_state_file, problem);
    return;
  }
  if (unlink(g_state_file))
    fprintf(stderr, "Warning: can not remove %s, which has the addresses of all peers: %s\n", g_state_file, strerror(errno));
  fprintf(stderr, "Restored %zu peers of %zu torrents in %u ms.\n", peers, torrents, (unsigned)((time_now_ns() - started) / 1000000));
}
