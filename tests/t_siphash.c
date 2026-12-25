/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

/* System */
#include <stdint.h>

/* Opentracker */
#include "ot_siphash.h"
#include "test.h"

/* The key 00 01 .. 0f and messages 00 01 02 .., as in the paper's appendix.
   The expected values are what openssl mac makes of them. */
static const uint64_t g_key[2]     = {0x0706050403020100ULL, 0x0f0e0d0c0b0a0908ULL};
static const uint64_t g_message[3] = {0x0706050403020100ULL, 0x0f0e0d0c0b0a0908ULL, 0x1716151413121110ULL};

void test_siphash(void) {
  test_case("the reference vectors come out");
  CHECK(siphash(g_key, g_message, 0) == 0x726fdb47dd0e0e31ULL);
  CHECK(siphash(g_key, g_message, 1) == 0x93f5f5799a932462ULL);
  CHECK(siphash(g_key, g_message, 3) == 0xb8ad50c6f649af94ULL);
}
