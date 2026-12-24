/*
Copyright 2011 Google Inc. All Rights Reserved.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.

Author: lode.vandevenne@gmail.com (Lode Vandevenne)
Author: jyrki.alakuijala@gmail.com (Jyrki Alakuijala)
*/

/*Modified by Felix Hanau*/

#ifndef ZOPFLI_UTIL_H_
#define ZOPFLI_UTIL_H_

/* Values and symbols of the deflate format. This header can also be used from C. */

#include <stddef.h>

/* Minimum and maximum length of a match. */
#define ZOPFLI_MIN_MATCH 3
#define ZOPFLI_MAX_MATCH 258

/* The size of the window, a power of two. */
#define ZOPFLI_WINDOW_SIZE 32768
#define ZOPFLI_WINDOW_MASK (ZOPFLI_WINDOW_SIZE - 1)

/* Large inputs are divided into parts of this size, which are compressed one after the
other to limit the memory use. This makes the result only a little larger. */
#define ZOPFLI_MASTER_BLOCK_SIZE 5000000

#ifdef __GNUC__
#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#else
#define likely(x) x
#define unlikely(x) x
#endif

#ifdef __cplusplus

/* The numbers of codes. The last two literal/length and distance codes are not used. */
enum { kNumLitLens = 288, kNumDists = 32 };

struct LengthCode {
  unsigned short symbol;  /* 257 to 285 */
  unsigned char extrabits;
  unsigned char extravalue;
};

/* The codes for all lengths. */
extern const LengthCode* const kLengthCodes;

inline unsigned GetLengthSymbol(unsigned length) { return kLengthCodes[length].symbol; }
inline unsigned GetLengthExtraBits(unsigned length) { return kLengthCodes[length].extrabits; }
inline unsigned GetLengthExtraBitsValue(unsigned length) { return kLengthCodes[length].extravalue; }

inline unsigned Log2Floor(unsigned value) {
#ifdef __GNUC__
  return 31 ^ __builtin_clz(value);
#else
  unsigned result = 0;
  while (value >>= 1) result++;
  return result;
#endif
}

/* The symbol for a distance, or -1 for 0. */
inline int GetDistSymbol(unsigned dist) {
  if (dist < 5) return (int)dist - 1;
  unsigned log = Log2Floor(dist - 1);
  return (int)(log * 2 + ((dist - 1) >> (log - 1) & 1));
}

inline unsigned GetDistSymbolExtraBits(unsigned symbol) { return symbol < 4 ? 0 : symbol / 2 - 1; }
inline unsigned GetDistExtraBits(unsigned dist) { return dist < 5 ? 0 : Log2Floor(dist - 1) - 1; }
inline unsigned GetDistExtraBitsValue(unsigned dist) { return (dist - 1) & ((1u << GetDistExtraBits(dist)) - 1); }

/* The first distance after those of the symbol. */
inline unsigned GetDistSymbolEnd(unsigned symbol) {
  return symbol < 4 ? symbol + 2 : (3 + (symbol & 1)) * (1u << GetDistSymbolExtraBits(symbol)) + 1;
}

#endif  /* __cplusplus */

#endif  /* ZOPFLI_UTIL_H_ */
