//
//  match.h
//  Efficient Compression Tool
//
//  Created by Felix Hanau on 31.12.15.
//  Copyright © 2015 Felix Hanau.
//

/*
 Finds how long the match of scan and match is. Can be used to find how many
 bytes starting from scan, and from match, are equal. Returns the last byte
 after scan, which is still equal to the correspondinb byte after match.
 scan is the position to compare
 match is the earlier position to compare.
 end is the last possible byte, beyond which to stop looking.
 safe_end is a few (8) bytes before end, for comparing multiple bytes at once.
 */
#include <stdint.h>
#include "unaligned.h"

#if defined(__GNUC__) || defined(__clang__)
  #define _RESTRICT __restrict__
#elif defined(_MSC_VER)
  #define _RESTRICT __restrict
#else
  #define _RESTRICT
#endif

#ifdef __GNUC__
/* Index of the first differing byte, in memory order, of two 8-byte words loaded
   with ZopfliLoadU64. That is the lowest set byte of their XOR on a
   little-endian host and the highest on a big-endian one. */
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
                                            const unsigned char* _RESTRICT end
                                            , const unsigned char* safe_end) {
#undef _RESTRICT
#ifdef __GNUC__
  (void)safe_end;
  /* 16-byte compares while both loads stay inside [scan, end). The tail is
     scalar so a match that ends at EOF does not read past the buffer. */
  while (end - scan >= 16) {
    uint64_t sv = ZopfliLoadU64(scan);
    uint64_t mv = ZopfliLoadU64(match);
    uint64_t xor = sv ^ mv;
    if (xor) {
      scan += (ZopfliFirstDiffByte(xor));
      return scan > end ? end : scan;
    }
    scan += 8;
    match += 8;
    sv = ZopfliLoadU64(scan);
    mv = ZopfliLoadU64(match);
    xor = sv ^ mv;
    if (xor) {
      scan += (ZopfliFirstDiffByte(xor));
      return scan > end ? end : scan;
    }
    scan += 8;
    match += 8;
  }
  if (end - scan >= 8) {
    uint64_t diff = ZopfliLoadU64(scan) ^ ZopfliLoadU64(match);
    if (diff)
      return scan + (ZopfliFirstDiffByte(diff));
    scan += 8;
    match += 8;
  }
  while (scan < end && *scan == *match) {
    ++scan;
    ++match;
  }
  return scan;

#else

  if (sizeof(size_t) == 8) {
    /* 8 checks at once per array bounds check (size_t is 64-bit). */
    while (scan < safe_end && *((size_t*)scan) == *((size_t*)match)) {
      scan += 8;
      match += 8;
    }
  } else if (sizeof(unsigned) == 4) {
    /* 4 checks at once per array bounds check (unsigned is 32-bit). */
    while (scan < safe_end
           && *((unsigned*)scan) == *((unsigned*)match)) {
      scan += 4;
      match += 4;
    }
  } else {
    /* do 8 checks at once per array bounds check. */
    while (scan < safe_end && *scan == *match && *++scan == *++match
           && *++scan == *++match && *++scan == *++match
           && *++scan == *++match && *++scan == *++match
           && *++scan == *++match && *++scan == *++match) {
      scan++; match++;
    }
  }
  /* The remaining few bytes. */
  while (scan != end && *scan == *match) {
    scan++; match++;
  }
  return scan;
#endif
}
