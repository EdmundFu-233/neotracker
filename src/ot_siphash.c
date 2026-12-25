/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

/* After the reference by Jean-Philippe Aumasson and Daniel J. Bernstein,
   https://www.aumasson.jp/siphash/siphash.pdf */

/* System */
#include <stddef.h>
#include <stdint.h>

/* Opentracker */
#include "ot_siphash.h"

static inline uint64_t rotate_left(uint64_t value, int bits) { return value << bits | value >> (64 - bits); }

static inline void     sip_rounds(uint64_t v[4], int rounds) {
  while (rounds--) {
    v[0] += v[1];
    v[1]  = rotate_left(v[1], 13) ^ v[0];
    v[0]  = rotate_left(v[0], 32);
    v[2] += v[3];
    v[3]  = rotate_left(v[3], 16) ^ v[2];
    v[0] += v[3];
    v[3]  = rotate_left(v[3], 21) ^ v[0];
    v[2] += v[1];
    v[1]  = rotate_left(v[1], 17) ^ v[2];
    v[2]  = rotate_left(v[2], 32);
  }
}

uint64_t siphash(const uint64_t key[2], const uint64_t *words, size_t count) {
  uint64_t v[4] = {key[0] ^ 0x736f6d6570736575ULL, key[1] ^ 0x646f72616e646f6dULL, key[0] ^ 0x6c7967656e657261ULL, key[1] ^ 0x7465646279746573ULL};
  uint64_t last = (uint64_t)(count * 8) << 56; /* the length ends the message */
  size_t   i;

  for (i = 0; i <= count; ++i) {
    uint64_t word = i < count ? words[i] : last;

    v[3] ^= word;
    sip_rounds(v, 2);
    v[0] ^= word;
  }

  v[2] ^= 0xff;
  sip_rounds(v, 4);
  return v[0] ^ v[1] ^ v[2] ^ v[3];
}
