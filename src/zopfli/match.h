/*Modified by Felix Hanau*/

#ifndef ZOPFLI_MATCH_H_
#define ZOPFLI_MATCH_H_

/* What the match finders have in common. */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../unaligned.h"

#if defined(__SSE4_2__)
#include <nmmintrin.h>
#elif defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

/* Returns a hash of 3 or 4 bytes. The upper bits are the best ones. */
static inline uint32_t HashBytes(uint32_t value) {
#if defined(__SSE4_2__)
  return _mm_crc32_u32(0, value);
#elif defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
  return __crc32cw(0, value);
#else
  return value * 2654435761u;
#endif
}

/* The index of the first byte that is not zero, in the order of the memory. */
static inline unsigned ZopfliFirstByte(uint64_t x) {
#ifdef __GNUC__
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
  return (unsigned)__builtin_clzll(x) >> 3;
#else
  return (unsigned)__builtin_ctzll(x) >> 3;
#endif
#else
  unsigned char bytes[8];
  unsigned i = 0;
  memcpy(bytes, &x, 8);
  while (!bytes[i]) i++;
  return i;
#endif
}

/* Compares the bytes from scan to end with those at match, which is an earlier position.
Returns the position after scan of the first one that is different, or end. */
#ifdef __GNUC__
__attribute__((always_inline, hot))
#elif defined(_MSC_VER)
__forceinline
#endif
static inline const unsigned char* GetMatch(const unsigned char* scan, const unsigned char* match, const unsigned char* end) {
  while ((size_t)(end - scan) >= 8) {
    const uint64_t difference = ECTLoadU64(scan) ^ ECTLoadU64(match);
    if (difference) return scan + ZopfliFirstByte(difference);
    scan += 8;
    match += 8;
  }
  while (scan < end && *scan == *match) {
    scan++;
    match++;
  }
  return scan;
}

#endif  /* ZOPFLI_MATCH_H_ */
