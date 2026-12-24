//
//  match.h
//  Efficient Compression Tool
//
//  Created by Felix Hanau on 31.12.15.
//  Copyright © 2015 Felix Hanau.
//

/*
 Finds how long the match of scan and match is. Returns the first byte after
 scan that differs from the corresponding byte after match.
 scan is the position to compare.
 match is the earlier position to compare.
 end is the last possible byte, beyond which to stop looking.
 */
#include <stdint.h>
#include "../unaligned.h"

#if defined(__GNUC__) || defined(__clang__)
  #define _RESTRICT __restrict__
#elif defined(_MSC_VER)
  #define _RESTRICT __restrict
#else
  #define _RESTRICT
#endif

#ifdef __GNUC__
/* Index of the first differing byte, in memory order, of two 8-byte words loaded
   with ECTLoadU64, from their XOR. That is its lowest set byte on a
   little-endian host and its highest on a big-endian one. */
static inline unsigned ZopfliFirstDiffByte(uint64_t x) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
  return (unsigned)__builtin_clzll(x) >> 3;
#else
  return (unsigned)__builtin_ctzll(x) >> 3;
#endif
}
#endif

#ifdef __GNUC__
__attribute__ ((always_inline, hot))
#elif defined(_MSC_VER)
__forceinline
#endif
static inline const unsigned char* GetMatch(const unsigned char* _RESTRICT scan,
                                            const unsigned char* _RESTRICT match,
                                            const unsigned char* _RESTRICT end) {
#undef _RESTRICT
  if (scan >= end) {
    return end;
  }
#ifdef __GNUC__
  /* Process two words per bounds check without reading beyond end. */
  while ((size_t)(end - scan) >= 16) {
    uint64_t sv = ECTLoadU64(scan);
    uint64_t mv = ECTLoadU64(match);
    uint64_t xor = sv ^ mv;
    if (xor) {
      return scan + ZopfliFirstDiffByte(xor);
    }
    sv = ECTLoadU64(scan + 8);
    mv = ECTLoadU64(match + 8);
    xor = sv ^ mv;
    if (xor) {
      return scan + 8 + ZopfliFirstDiffByte(xor);
    }
    scan += 16;
    match += 16;
  }

  if ((size_t)(end - scan) >= 8) {
    uint64_t xor = ECTLoadU64(scan) ^ ECTLoadU64(match);
    if (xor) {
      return scan + ZopfliFirstDiffByte(xor);
    }
    scan += 8;
    match += 8;
  }

#else

  if (sizeof(size_t) == 8) {
    /* 8 checks at once per array bounds check (size_t is 64-bit). */
    while ((size_t)(end - scan) >= 8
           && ECTLoadU64(scan) == ECTLoadU64(match)) {
      scan += 8;
      match += 8;
    }
  } else if (sizeof(unsigned) == 4) {
    /* 4 checks at once per array bounds check (unsigned is 32-bit). */
    while ((size_t)(end - scan) >= 4
           && ECTLoadU32(scan) == ECTLoadU32(match)) {
      scan += 4;
      match += 4;
    }
  } else {
    /* Unusual word sizes use the scalar tail below. */
  }
#endif

  /* Compare the remaining bytes. */
  while (scan != end && *scan == *match) {
    scan++; match++;
  }
  return scan;
}
