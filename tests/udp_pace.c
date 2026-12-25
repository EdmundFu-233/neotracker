/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

/* Announces at a given rate, whether or not the tracker keeps up.

   udp_load waits for replies before it sends more, so it finds out how much a
   tracker can do, but never overruns it. Clients on the internet do not wait
   for each other. This one sends on a schedule, one datagram at a time or in
   bursts, and reports how long the replies took and how many never came.

     cc -O2 -o udp_pace tests/udp_pace.c -lm
     ./udp_pace 127.0.0.1 6969 30000 5 1

   The arguments are the address, the port, announces per second, seconds and
   the size of a burst. The gaps between bursts are random, with the
   exponential distribution of independent clients. It spins, so give it a
   cpu of its own. */

#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define TORRENTS 100000

static double seconds(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return now.tv_sec + now.tv_nsec / 1e9;
}

static uint64_t mix(uint64_t *state) { /* SplitMix64 */
  uint64_t mixed = *state += 0x9e3779b97f4a7c15ULL;
  mixed          = (mixed ^ (mixed >> 30)) * 0xbf58476d1ce4e5b9ULL;
  mixed          = (mixed ^ (mixed >> 27)) * 0x94d049bb133111ebULL;
  return mixed ^ (mixed >> 31);
}

static int by_size(const void *a, const void *b) { return (*(const float *)a > *(const float *)b) - (*(const float *)a < *(const float *)b); }

int main(int argc, char **argv) {
  static const unsigned char hello[16] = {0, 0, 4, 0x17, 0x27, 0x10, 0x19, 0x80};
  struct sockaddr_in         tracker   = {0};
  unsigned char              request[98] = {0}, reply[2048];
  int                        sock = socket(AF_INET, SOCK_DGRAM, 0), buffer = 8 << 20;
  uint64_t                   state = 1;
  uint32_t                   sent = 0, got = 0, total, burst;
  double                     rate, next, started, last;
  double                    *when;
  float                     *took;

  if (argc != 6) {
    fprintf(stderr, "usage: %s address port rate seconds burst\n", argv[0]);
    return 1;
  }
  tracker.sin_family = AF_INET;
  tracker.sin_port   = htons((uint16_t)atoi(argv[2]));
  inet_pton(AF_INET, argv[1], &tracker.sin_addr);
  rate  = atof(argv[3]);
  total = (uint32_t)(rate * atof(argv[4]));
  burst = (uint32_t)atoi(argv[5]);
  when  = malloc(total * sizeof(*when));
  took  = malloc(total * sizeof(*took));
  if (!when || !took || !burst)
    return 1;

#ifdef SO_RCVBUFFORCE
  if (setsockopt(sock, SOL_SOCKET, SO_RCVBUFFORCE, &buffer, sizeof(buffer)))
#endif
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
  if (connect(sock, (struct sockaddr *)&tracker, sizeof(tracker)) || send(sock, hello, 16, 0) != 16 || recv(sock, reply, sizeof(reply), 0) < 16) {
    fprintf(stderr, "no answer to connect\n");
    return 1;
  }
  memcpy(request, reply + 8, 8);
  request[11] = 1;
  request[95] = 50;
  request[96] = 0x1a;

  next = started = last = seconds();
  while (sent < total || (got < sent && seconds() < last + 0.5)) {
    double   now = seconds();
    uint32_t id, i;

    if (sent < total && now >= next) {
      for (i = 0; i < burst && sent < total; ++i, ++sent) {
        uint64_t torrent = mix(&state) % TORRENTS, hash[3];

        hash[0] = mix(&torrent), hash[1] = mix(&torrent), hash[2] = mix(&torrent);
        memcpy(request + 12, &sent, 4);
        memcpy(request + 16, hash, 20);
        when[sent] = last = seconds();
        (void)!send(sock, request, sizeof(request), 0);
      }
      next += -log((double)((mix(&state) >> 11) + 1) / 9007199254740992.0) * burst / rate;
    }
    while (recv(sock, reply, sizeof(reply), MSG_DONTWAIT) >= 8) {
      memcpy(&id, reply + 4, 4);
      if (id < sent)
        took[got++] = (float)(seconds() - when[id]);
      if (sent < total && seconds() >= next)
        break;
    }
  }
  qsort(took, got, sizeof(*took), by_size);
  printf("%.0f sent/s, lost %u (%.3f%%), latency us p50 %.0f p99 %.0f max %.0f\n", sent / (last - started), sent - got, 100.0 * (sent - got) / sent,
         got ? took[got / 2] * 1e6 : 0, got ? took[(size_t)(got * 0.99)] * 1e6 : 0, got ? took[got - 1] * 1e6 : 0);
  return 0;
}
