/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

#ifndef OT_SIPHASH_H__
#define OT_SIPHASH_H__

#include <stddef.h>
#include <stdint.h>

/* SipHash-2-4 of a message made of whole words, each standing for eight bytes
   in little endian order. Without the key the result can not be told from
   random, nor be made up for another message. */
uint64_t siphash(const uint64_t key[2], const uint64_t *words, size_t count);

#endif
