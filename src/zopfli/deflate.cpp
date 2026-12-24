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

#include "deflate.h"
#include "util.h"
#include "blocksplitter.h"
#include "lz77.h"
#include "squeeze.h"
#include "../unaligned.h"
#include "katajainen.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <math.h>

#include <vector>  /* the block repartitioning uses it, threaded or not */

#ifndef NOMULTI
#include <functional>
#include <thread>
#include <atomic>
#include <mutex>
#endif

/*
The fast bit writer (AddBits/AddBits2 and the code reversal in AddLZ77Data) ORs
whole little-endian 32-bit words into the output, so it needs a little-endian
target with cheap unaligned access. x86 always qualifies; AArch64 only when it
is little-endian (aarch64_be also defines __aarch64__). MSVC's ARM64 is
little-endian.
*/
#if defined(__i386__) || defined(_M_IX86) || defined(__x86_64__) || defined(_M_X64) || defined(_M_ARM64) \
    || (defined(__aarch64__) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#define ZOPFLI_FAST_BITWRITER 1
#else
#define ZOPFLI_FAST_BITWRITER 0
#endif

/*
bp = bitpointer, always in range [0, 7].
The outsize is number of necessary bytes to encode the bits.
Given the value of bp and the amount of bytes, the amount of bits represented
is not simply bytesize * 8 + bp because even representing one bit requires a
whole byte. It is: (bp == 0) ? (bytesize * 8) : ((bytesize - 1) * 8 + bp)
*/
static void AddBit(int bit,
                   unsigned char* bp, unsigned char** out, size_t* outsize) {
  if (*bp == 0) {(*outsize)++;}
  (*out)[*outsize - 1] |= bit << *bp;
  *bp = (*bp + 1) & 7;
}

static void AddBits(unsigned symbol, unsigned length,
                    unsigned char* bp, unsigned char* out, size_t* outsize) {
#if ZOPFLI_FAST_BITWRITER
  //Length must be nonzero.
    unsigned char* dst = &out[*outsize - (!!(*bp))];
    ECTStoreU32(dst, ECTLoadU32(dst) | (symbol << (*bp)));
    (*outsize) += ((*bp) + length - 1) / 8 + (!(*bp));
    *bp = (((*bp) + length) & 7);
}

//Like AddBits, but uses "bits" for posititon
static void AddBits2(unsigned symbol, unsigned length,
                     unsigned char* out, size_t* bits) {
  //Length may be zero.
  unsigned pos = (*bits) >> 3;
  unsigned char bitties = ((*bits) & 7);
  ECTStoreU32(&out[pos], ECTLoadU32(&out[pos]) | (symbol << bitties));
  (*bits) += length;

#else
  for (unsigned i = 0; i < length; i++) {
    unsigned bit = (symbol >> i) & 1;
    if (*bp == 0) {(*outsize)++;}
    out[*outsize - 1] |= bit << *bp;
    *bp = (*bp + 1) & 7;
  }
#endif
}

/*
Adds bits, like AddBits, but the order is inverted. The deflate specification
uses both orders in one standard.
*/
static void AddHuffmanBits(unsigned symbol, unsigned length,
                           unsigned char* bp, unsigned char* out,
                           size_t* outsize) {
  for (unsigned i = 0; i < length; i++) {
    unsigned bit = (symbol >> (length - i - 1)) & 1;
    if (*bp == 0) {(*outsize)++;}
    out[*outsize - 1] |= bit << *bp;
    *bp = (*bp + 1) & 7;
  }
}

/*
Ensures there are at least 2 distance codes to support buggy decoders.
Zlib 1.2.1 and below have a bug where it fails if there isn't at least 1
distance code (with length > 0), even though it's valid according to the
deflate spec to have 0 distance codes. On top of that, some mobile phones
require at least two distance codes. To support these decoders too (but
potentially at the cost of a few bytes), add dummy code lengths of 1.
References to this bug can be found in the changelog of
Zlib 1.2.2 and here: http://www.jonof.id.au/forum/index.php?topic=515.0.
Note that this change has a minimal detrimental effect on the compression
ratio, amounting to 6 bytes across a 6MB PNG test set of 600 files.

d_lengths: the 32 lengths of the distance codes.
*/
static void PatchDistanceCodesForBuggyDecoders(unsigned* d_lengths) {
  int num_dist_codes = 0; /* Amount of non-zero distance codes */
  for (int i = 0; i < 30 /* Ignore the two unused codes from the spec */; i++) {
    if (d_lengths[i]) num_dist_codes++;
    if (num_dist_codes >= 2) return; /* Two or more codes is fine. */
  }

  if (num_dist_codes == 0) {
    d_lengths[0] = d_lengths[1] = 1;
  } else if (num_dist_codes == 1) {
    d_lengths[d_lengths[0] ? 1 : 0] = 1;
  }
}

/*
 Converts a series of Huffman tree bitlengths to the bit values of the symbols.
 */
static void ZopfliLengthsToSymbols(const unsigned* lengths, size_t n, unsigned maxbits,
                            unsigned* symbols) {
  unsigned* bl_count = (unsigned*)calloc(maxbits + 1, sizeof(unsigned));
  unsigned* next_code = (unsigned*)malloc(sizeof(unsigned) * (maxbits + 1));
  if (!bl_count || !next_code){
    exit(1);
  }
  unsigned i;

  /* 1) Count the number of codes for each code length. Let bl_count[N] be the
   number of codes of length N, N >= 1. */
  for (i = 0; i < n; i++) {
    assert(lengths[i] <= maxbits);
    bl_count[lengths[i]]++;
  }
  /* 2) Find the numerical value of the smallest code for each code length. */
  unsigned code = 0;
  bl_count[0] = 0;
  for (unsigned bits = 1; bits <= maxbits; bits++) {
    code = (code + bl_count[bits-1]) << 1;
    next_code[bits] = code;
  }
  /* 3) Assign numerical values to all codes, using consecutive values for all
   codes of the same length with the base values determined at step 2. */
  for (i = 0;  i < n; i++) {
    unsigned len = lengths[i];
    if (len) {
      symbols[i] = next_code[len];
      next_code[len]++;
    }
  }

  free(bl_count);
  free(next_code);
}

/*
Encodes the Huffman tree and returns how many bits its encoding takes. If out
is a null pointer, only returns the size and runs faster.
*/
static size_t EncodeTree(const unsigned* ll_lengths,
                         const unsigned* d_lengths,
                         int use_16, int use_17, int use_18, int fuse_8, int fuse_7,
                         unsigned char* bp,
                         unsigned char* out, size_t* outsize,
                         size_t* out_clcounts = 0) {
  /* Runlength encoded version of lengths of litlen and dist trees. */
  unsigned* rle = 0;
  unsigned* rle_bits = 0;  /* Extra bits for rle values 16, 17 and 18. */
  size_t rle_size = 0;  /* Size of rle array. */
  size_t rle_bits_size = 0;  /* Should have same value as rle_size. */
  unsigned hlit = 29;  /* 286 - 257 */
  unsigned hdist = 29;  /* 32 - 1, but gzip does not like hdist > 29.*/
  size_t i, j;
  size_t clcounts[19] = {0};
  unsigned clcl[19];  /* Code length code lengths. */
  /* The order in which code length code lengths are encoded as per deflate. */
  static const unsigned order[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
  };
  int size_only = !out;

  /* Trim zeros. */
  while (hlit && ll_lengths[257 + hlit - 1] == 0) hlit--;
  while (hdist && d_lengths[hdist] == 0) hdist--;
  unsigned hlit2 = hlit + 257;

  unsigned lld_total = hlit2 + hdist + 1; /* Total amount of literal, length, distance codes. */

  for (i = 0; i < lld_total; i++) {
    /* This is an encoding of a huffman tree, so now the length is a symbol */
    unsigned char symbol = i < hlit2 ? ll_lengths[i] : d_lengths[i - hlit2];
    unsigned count = 1;
    if(use_16 || (symbol == 0 && (use_17 || use_18))) {
      for (j = i + 1; j < lld_total && symbol ==
          (j < hlit2 ? ll_lengths[j] : d_lengths[j - hlit2]); j++) {
        count++;
      }
      i += count - 1;
    }

    /* Repetitions of zeroes */
    if (symbol == 0 && count >= 3) {
      if (use_18) {
        while (count >= 11) {
          unsigned count2 = count > 138 ? 138 : count;
          if (!size_only) {
            ZOPFLI_APPEND_DATA(18, &rle, &rle_size);
            ZOPFLI_APPEND_DATA(count2 - 11, &rle_bits, &rle_bits_size);
          }
          clcounts[18]++;
          count -= count2;
        }
      }
      if (use_17) {
        while (count >= 3) {
          unsigned count2 = count > 10 ? 10 : count;
          if (!size_only) {
            ZOPFLI_APPEND_DATA(17, &rle, &rle_size);
            ZOPFLI_APPEND_DATA(count2 - 3, &rle_bits, &rle_bits_size);
          }
          clcounts[17]++;
          count -= count2;
        }
      }
    }

    /* Repetitions of any symbol */
    if (use_16 && count >= 4) {
      count--;  /* Since the first one is hardcoded. */
      clcounts[symbol]++;
      if (!size_only) {
        ZOPFLI_APPEND_DATA(symbol, &rle, &rle_size);
        ZOPFLI_APPEND_DATA(0, &rle_bits, &rle_bits_size);
      }
      while (count >= 3) {
				if (fuse_8 && count == 8) { /* record 8 as 4+4 not as 6+single+single */
					if (!size_only) {
						ZOPFLI_APPEND_DATA(16, &rle, &rle_size);
						ZOPFLI_APPEND_DATA(1, &rle_bits, &rle_bits_size);
						ZOPFLI_APPEND_DATA(16, &rle, &rle_size);
						ZOPFLI_APPEND_DATA(1, &rle_bits, &rle_bits_size);
					}
					clcounts[16] += 2;
					count = 0;
				} else if (fuse_7 && count == 7) { /* record 7 as 4+3 not as 6+single */
					if (!size_only) {
						ZOPFLI_APPEND_DATA(16, &rle, &rle_size);
						ZOPFLI_APPEND_DATA(1, &rle_bits, &rle_bits_size);
						ZOPFLI_APPEND_DATA(16, &rle, &rle_size);
						ZOPFLI_APPEND_DATA(0, &rle_bits, &rle_bits_size);
					}
					clcounts[16] += 2;
					count = 0;
				} else {
					unsigned count2 = count > 6 ? 6 : count;
					if (!size_only) {
						ZOPFLI_APPEND_DATA(16, &rle, &rle_size);
						ZOPFLI_APPEND_DATA(count2 - 3, &rle_bits, &rle_bits_size);
					}
					clcounts[16]++;
					count -= count2;
				}
      }
    }

    /* No or insufficient repetition */
    clcounts[symbol] += count;
    if (!size_only) {
      while (count) {
        ZOPFLI_APPEND_DATA(symbol, &rle, &rle_size);
        ZOPFLI_APPEND_DATA(0, &rle_bits, &rle_bits_size);
        count--;
      }
    }
  }
  ZopfliLengthLimitedCodeLengths(clcounts, 19, 7, clcl);

  unsigned hclen = 15;
  /* Trim zeros. */
  while (hclen && clcounts[order[hclen + 4 - 1]] == 0) hclen--;

  //It would be possible to check if the rle code use is actually profitable, but the current implementation is good enough that this approach would only yield a single saved byte on enwik8.
  if (!size_only) {
    unsigned clsymbols[19];
    ZopfliLengthsToSymbols(clcl, 19, 7, clsymbols);

    AddBits(hlit, 5, bp, out, outsize);
    AddBits(hdist, 5, bp, out, outsize);
    AddBits(hclen, 4, bp, out, outsize);

    for (i = 0; i < hclen + 4; i++) {
      AddBits(clcl[order[i]], 3, bp, out, outsize);
    }

    for (i = 0; i < rle_size; i++) {
      unsigned symbol = clsymbols[rle[i]];
      AddHuffmanBits(symbol, clcl[rle[i]], bp, out, outsize);
      /* Extra bits. */
      if (rle[i] == 16) AddBits(rle_bits[i], 2, bp, out, outsize);
      else if (rle[i] == 17) AddBits(rle_bits[i], 3, bp, out, outsize);
      else if (rle[i] == 18) AddBits(rle_bits[i], 7, bp, out, outsize);
    }

    free(rle);
    free(rle_bits);
  }

  if (out_clcounts) memcpy(out_clcounts, clcounts, sizeof(clcounts));

  size_t result_size = 14;  /* hlit, hdist, hclen bits */
  result_size += (hclen + 4) * 3;  /* clcl bits */
  for(i = 0; i < 19; i++) {
    result_size += clcl[i] * clcounts[i];
  }
  /* Extra bits. */
  result_size += clcounts[16] * 2;
  result_size += clcounts[17] * 3;
  result_size += clcounts[18] * 7;

  return result_size;
}

/*
Size-only twin of EncodeTree that consumes a precomputed run-length view of
the concatenated ll/dist code length sequence, so the (hq) combo search scans
the lengths once instead of once per combo. Must replicate EncodeTree's
size-only accounting exactly.
*/
typedef struct { unsigned short sym; unsigned short cnt; } TreeRun;

static size_t EncodeTreeSizeFromRuns(const TreeRun* runs, unsigned nruns,
                                     int use_16, int use_17, int use_18,
                                     int fuse_8, int fuse_7) {
  size_t clcounts[19] = {0};
  unsigned clcl[19];
  static const unsigned order[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
  };
  for (unsigned r = 0; r < nruns; r++) {
    unsigned symbol = runs[r].sym;
    unsigned count = runs[r].cnt;
    if (!(use_16 || (symbol == 0 && (use_17 || use_18)))) {
      /* Original processes such elements one at a time with count 1; the
         rep branches can never trigger there, so it degenerates to this. */
      clcounts[symbol] += count;
      continue;
    }
    /* Repetitions of zeroes */
    if (symbol == 0 && count >= 3) {
      if (use_18) {
        while (count >= 11) {
          unsigned count2 = count > 138 ? 138 : count;
          clcounts[18]++;
          count -= count2;
        }
      }
      if (use_17) {
        while (count >= 3) {
          unsigned count2 = count > 10 ? 10 : count;
          clcounts[17]++;
          count -= count2;
        }
      }
    }
    /* Repetitions of any symbol */
    if (use_16 && count >= 4) {
      count--;  /* Since the first one is hardcoded. */
      clcounts[symbol]++;
      while (count >= 3) {
        if (fuse_8 && count == 8) {
          clcounts[16] += 2;
          count = 0;
        } else if (fuse_7 && count == 7) {
          clcounts[16] += 2;
          count = 0;
        } else {
          unsigned count2 = count > 6 ? 6 : count;
          clcounts[16]++;
          count -= count2;
        }
      }
    }
    /* No or insufficient repetition */
    clcounts[symbol] += count;
  }
  ZopfliLengthLimitedCodeLengths(clcounts, 19, 7, clcl);

  unsigned hclen = 15;
  while (hclen && clcounts[order[hclen + 4 - 1]] == 0) hclen--;

  size_t result_size = 14;  /* hlit, hdist, hclen bits */
  result_size += (hclen + 4) * 3;  /* clcl bits */
  for (unsigned i = 0; i < 19; i++) {
    result_size += clcl[i] * clcounts[i];
  }
  /* Extra bits. */
  result_size += clcounts[16] * 2;
  result_size += clcounts[17] * 3;
  result_size += clcounts[18] * 7;
  return result_size;
}

/* ---------------------------------------------------------------------------
Optimal run-length description of a FIXED pair of code length arrays.

EncodeTree lays the ll/dist code lengths out with a greedy parse: zero runs are
eaten by 18 while >= 11 and then by 17, and other runs by one literal followed
by 16s of six. Five boolean knobs (use_16/17/18, fuse_7/8) and the combo search
in CalculateTreeSize give it some room, but the parse itself is fixed, and
greedy is not optimal here -- whether 17 or 18 is the better way to describe a
given zero run depends on the code length code, which in turn depends on the
choices made everywhere else in the array.

So search the parse instead of guessing it. For FIXED per-symbol costs the
cheapest parse is a shortest path over the array: at each position either emit
that position's own length or open a 16/17/18 run. Symbol 16 repeats "the
previous code length", which after any valid encoding of the prefix is just
lld[i-1], so position alone is a sufficient DP state. Costs and parse are then
alternated to a fixed point -- parse, rebuild the code length code from the
resulting histogram, re-parse -- keeping the best total actually seen, since
only the parse step is monotone.

This changes how a tree is DESCRIBED, never the tree itself, the tokens, or the
decoded bytes, and the result is used only when it beats the greedy encoding.

RFC 1951 allows a 16 right after a 17 or 18, where it repeats a zero length.
Apple's libcompression and the macOS kernel's decmpfs decoder repeat the last
length coded by a symbol 0..15 instead. If that is not zero, the code comes out
oversubscribed and they reject the stream. zlib, libdeflate and ImageIO follow
the RFC. ZOPFLI_NO_REPEAT_AFTER_ZERO_RUN keeps the sequence out of the parse,
for streams that those two have to read. The greedy encoder never emits it.
--------------------------------------------------------------------------- */

#define TREEPLAN_MAX 320

typedef struct {
  unsigned char sym[TREEPLAN_MAX];    /* code length symbols 0..18 */
  unsigned char extra[TREEPLAN_MAX];  /* extra bits value for 16/17/18 */
  unsigned nsym;
  unsigned clcl[19];
  unsigned hlit, hdist, hclen;
  size_t size;                        /* exact header cost in bits */
} TreePlan;

/* One shortest-path parse of lld[0..n) under the given per-symbol costs.
   Fills plan->sym/extra/nsym and returns the histogram in clcounts. */
static void TreePlanParse(const unsigned char* lld, unsigned n,
                          const unsigned* cost, TreePlan* plan, size_t* clcounts) {
  /* dp[i]: cheapest way to describe lld[i..n), by (bsym[i], brun[i]). */
  unsigned dp[TREEPLAN_MAX + 1];
  unsigned char bsym[TREEPLAN_MAX];
  unsigned char brun[TREEPLAN_MAX];
  unsigned i;
#ifdef ZOPFLI_NO_REPEAT_AFTER_ZERO_RUN
  /* The same without a 16 at i, for a position that follows a 17 or 18. */
  unsigned zdp[TREEPLAN_MAX + 1];
  unsigned char zsym[TREEPLAN_MAX];
  unsigned char zrun[TREEPLAN_MAX];
  unsigned after_zero_run = 0;
  zdp[n] = 0;
#else
  const unsigned* const zdp = dp;
#endif

  dp[n] = 0;
  for (i = n; i-- > 0; ) {
    unsigned best = cost[lld[i]] + dp[i + 1];
    unsigned bs = lld[i], br = 1;
    unsigned run, r, c;

    if (!lld[i]) {
      run = 0;
      while (run < 138 && i + run < n && !lld[i + run]) run++;
      for (r = 3; r <= run && r <= 10; r++) {
        c = cost[17] + 3 + zdp[i + r];
        if (c < best) { best = c; bs = 17; br = r; }
      }
      for (r = 11; r <= run; r++) {
        c = cost[18] + 7 + zdp[i + r];
        if (c < best) { best = c; bs = 18; br = r; }
      }
    }
#ifdef ZOPFLI_NO_REPEAT_AFTER_ZERO_RUN
    zdp[i] = best;
    zsym[i] = bs;
    zrun[i] = br;
#endif
    if (i) {
      /* 16 repeats lld[i-1] 3..6 times. It wins a tie with 17 and 18. */
      unsigned prev = lld[i - 1];
      run = 0;
      while (run < 6 && i + run < n && lld[i + run] == prev) run++;
      for (r = 3; r <= run; r++) {
        c = cost[16] + 2 + dp[i + r];
        if (c < best || (c == best && bs > 16)) { best = c; bs = 16; br = r; }
      }
    }
    dp[i] = best;
    bsym[i] = bs;
    brun[i] = br;
  }

  for (i = 0; i < 19; i++) clcounts[i] = 0;
  plan->nsym = 0;
  for (i = 0; i < n; ) {
    unsigned s = bsym[i], r = brun[i];
#ifdef ZOPFLI_NO_REPEAT_AFTER_ZERO_RUN
    if (after_zero_run) { s = zsym[i]; r = zrun[i]; }
    after_zero_run = s > 16;
#endif
    plan->sym[plan->nsym] = s;
    plan->extra[plan->nsym] = s == 16 ? r - 3 : s == 17 ? r - 3 : s == 18 ? r - 11 : 0;
    plan->nsym++;
    clcounts[s]++;
    i += r;
  }
}

/* Best description of these code lengths, or 0 if the plan could not be built.
   d_lengths must already be patched; the caller compares against the greedy
   size for the same arrays. */
static size_t OptimalTreeEncoding(const unsigned* ll_lengths, const unsigned* d_lengths,
                                  const size_t* seed_clcounts, TreePlan* plan) {
  static const unsigned order[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
  };
  unsigned hlit = 29, hdist = 29;
  while (hlit && ll_lengths[257 + hlit - 1] == 0) hlit--;
  while (hdist && d_lengths[hdist] == 0) hdist--;
  unsigned hlit2 = hlit + 257;
  unsigned n = hlit2 + hdist + 1;
  if (n > TREEPLAN_MAX) return 0;

  unsigned char lld[TREEPLAN_MAX];
  for (unsigned i = 0; i < n; i++) {
    lld[i] = (unsigned char)(i < hlit2 ? ll_lengths[i] : d_lengths[i - hlit2]);
  }

  /* The parse and the code-length code determine each other, so alternating
     them lands on a fixed point that depends on where it started -- which is
     how columbo, searching more widely, could describe an identical length
     array one bit cheaper. So restart from several different descriptions of
     the same array (the greedy variants, which each use a different subset of
     16/17/18, plus a flat cost that prefers none of them) and keep the best
     fixed point any of them reaches. Each restart is a handful of passes over
     ~320 entries, so this is nearly free. */
  static const unsigned char combos[] = {1, 2, 4, 3, 5, 6, 7, 0};
  const unsigned nseeds = 2 + (unsigned)sizeof(combos);

  TreePlan cur;
  size_t bestsize = 0;
  for (unsigned seed = 0; seed < nseeds; seed++) {
  size_t seedcounts[19];
  if (seed == 0) {
    memcpy(seedcounts, seed_clcounts, sizeof(seedcounts));
  } else if (seed <= sizeof(combos)) {
    unsigned char c = combos[seed - 1];
    EncodeTree(ll_lengths, d_lengths, c & 1, c & 2, c & 4, 0, 0, 0, 0, 0, seedcounts);
  } else {
    for (unsigned i = 0; i < 19; i++) seedcounts[i] = 1;
  }
  unsigned clcl[19];
  ZopfliLengthLimitedCodeLengths(seedcounts, 19, 7, clcl);

  size_t localprev = 0;
  for (unsigned iter = 0; iter < 8; iter++) {
    unsigned cost[19];
    for (unsigned i = 0; i < 19; i++) {
      /* A symbol the current code does not carry is not forbidden, just
         expensive; if the parse wants it anyway the rebuild prices it. */
      cost[i] = clcl[i] ? clcl[i] : 15;
    }
    size_t clcounts[19];
    TreePlanParse(lld, n, cost, &cur, clcounts);
    ZopfliLengthLimitedCodeLengths(clcounts, 19, 7, clcl);

    unsigned hclen = 15;
    while (hclen && clcounts[order[hclen + 4 - 1]] == 0) hclen--;

    size_t size = 14 + (hclen + 4) * 3;
    for (unsigned i = 0; i < 19; i++) size += clcl[i] * clcounts[i];
    size += clcounts[16] * 2 + clcounts[17] * 3 + clcounts[18] * 7;

    if (!bestsize || size < bestsize) {
      bestsize = size;
      *plan = cur;
      memcpy(plan->clcl, clcl, sizeof(clcl));
      plan->hlit = hlit;
      plan->hdist = hdist;
      plan->hclen = hclen;
      plan->size = size;
    }
    /* Convergence is a property of THIS restart, not of the best seen so far:
       a restart that begins worse than another still has to be allowed to run
       down to its own fixed point. */
    if (localprev && size >= localprev) break;
    localprev = size;
  }
  }
  return bestsize;
}

static void EncodeTreePlan(const TreePlan* plan, unsigned char* bp,
                           unsigned char* out, size_t* outsize) {
  static const unsigned order[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
  };
  unsigned clsymbols[19];
  ZopfliLengthsToSymbols(plan->clcl, 19, 7, clsymbols);

  AddBits(plan->hlit, 5, bp, out, outsize);
  AddBits(plan->hdist, 5, bp, out, outsize);
  AddBits(plan->hclen, 4, bp, out, outsize);
  for (unsigned i = 0; i < plan->hclen + 4u; i++) {
    AddBits(plan->clcl[order[i]], 3, bp, out, outsize);
  }
  for (unsigned i = 0; i < plan->nsym; i++) {
    unsigned s = plan->sym[i];
    AddHuffmanBits(clsymbols[s], plan->clcl[s], bp, out, outsize);
    if (s == 16) AddBits(plan->extra[i], 2, bp, out, outsize);
    else if (s == 17) AddBits(plan->extra[i], 3, bp, out, outsize);
    else if (s == 18) AddBits(plan->extra[i], 7, bp, out, outsize);
  }
}

/*
Gives the exact size of the tree, in bits, as it will be encoded in DEFLATE.
*/
size_t CalculateTreeSize(const unsigned* ll_lengths,
                                unsigned* d_lengths, unsigned char hq, unsigned* best) {
  PatchDistanceCodesForBuggyDecoders(d_lengths);
  size_t result = 0;
  if (hq){
    /* One scan of the code length sequence shared by all combos. */
    unsigned hlit = 29;
    unsigned hdist = 29;
    while (hlit && ll_lengths[257 + hlit - 1] == 0) hlit--;
    while (hdist && d_lengths[hdist] == 0) hdist--;
    unsigned hlit2 = hlit + 257;
    unsigned lld_total = hlit2 + hdist + 1;
    TreeRun runs[318];
    unsigned nruns = 0;
    for (unsigned i = 0; i < lld_total; ) {
      unsigned symbol = i < hlit2 ? ll_lengths[i] : d_lengths[i - hlit2];
      unsigned j = i + 1;
      while (j < lld_total && symbol == (j < hlit2 ? ll_lengths[j] : d_lengths[j - hlit2])) j++;
      runs[nruns].sym = symbol;
      runs[nruns].cnt = j - i;
      nruns++;
      i = j;
    }

    for(unsigned i = 0; i < (hq == 2 ? 32 : 10); i++) {
      if (!(i & 1) && (i & 8 || i & 16)){
        continue;
      }
      size_t size = EncodeTreeSizeFromRuns(runs, nruns,
                               i & 1, i & 2, i & 4, i & 8, i & 16 || (hq == 1 && i == 9));
#ifdef ECT_TREESIZE_VERIFY
      size_t ref = EncodeTree(ll_lengths, d_lengths,
                              i & 1, i & 2, i & 4, i & 8, i & 16 || (hq == 1 && i == 9),
                              0, 0, 0);
      if (size != ref) {
        fprintf(stderr, "TreeSize mismatch combo %u: %zu != %zu\n", i, size, ref);
        abort();
      }
#endif
      if (result == 0 || size < result){
        result = size;
        *best = i;
      }
    }

    return result;
  }
  *best = 7;
  return EncodeTree(ll_lengths, d_lengths, 1, 1, 1, 0, 0, 0, 0, 0);
}

/*
Adds all lit/len and dist codes from the lists as huffman symbols. Does not add
end code 256. expected_data_size is the uncompressed block size, used for
assert, but you can set it to 0 to not do the assertion.
*/
static void AddLZ77Data(const unsigned short* litlens,
                        const unsigned short* dists,
                        size_t lstart, size_t lend,
                        size_t expected_data_size,
                        unsigned* ll_symbols, const unsigned* ll_lengths,
                        unsigned* d_symbols, const unsigned* d_lengths,
                        unsigned char* bp,
                        unsigned char* out, size_t* outsize) {
  size_t i;
  //Revert some codes so we can choose the fast AddBits() function
/* arm64 keeps the fast bit-writer (ours); testlength is scoped to this branch
   because that is exactly where FAST_BITWRITER, and so its only use, lives
   (upstream's warning fix). */
#if ZOPFLI_FAST_BITWRITER
  size_t testlength = 0;

  for (i = 0; i < 30; i++){
    for (unsigned j = 0; j < d_lengths[i] / 2; j++){
      unsigned bit = d_symbols[i] & (1 << j);
      unsigned bit2 = d_symbols[i] & (1 << (d_lengths[i] - j - 1));
      d_symbols[i] &= UINT_MAX - (1 << j) - (1 << (d_lengths[i] - j - 1));
      d_symbols[i] |= (!!bit) << (d_lengths[i] - j - 1);
      d_symbols[i] |= (!!bit2) << j;
    }
  }
  for (i = 0; i < 286; i++){
    for (unsigned j = 0; j < ll_lengths[i] / 2; j++){
      unsigned bit = ll_symbols[i] & (1 << j);
      unsigned bit2 = ll_symbols[i] & (1 << (ll_lengths[i] - j - 1));
      ll_symbols[i] &= UINT_MAX - (1 << j) - (1 << (ll_lengths[i] - j - 1));
      ll_symbols[i] |= (!!bit) << (ll_lengths[i] - j - 1);
      ll_symbols[i] |= (!!bit2) << j;
    }
  }
  unsigned len_symbols[259];
  unsigned len_lengths[259];
  for (i = 3; i < 259; i++){
    unsigned lls = ZopfliGetLengthSymbol(i);
    if(ll_lengths[lls]){
      unsigned bitlen = ll_lengths[lls];
      len_lengths[i] = bitlen + ZopfliGetLengthExtraBits(i);
      assert(len_lengths[i] <= 25);
      len_symbols[i] = ll_symbols[lls] + (ZopfliGetLengthExtraBitsValue(i) << bitlen);
    }
  }

  size_t bits = (*outsize) * 8 + *bp - ((*bp) != 0) * 8;

#define setbits AddBits
#define FAST_BITWRITER
#else
#define setbits AddHuffmanBits
#endif

  for (i = lstart; i < lend; i++) {
    unsigned dist = dists[i];
    unsigned litlen = litlens[i];
    if (dist == 0) {
      assert(litlen < 256);
      assert(ll_lengths[litlen] > 0);
#ifdef FAST_BITWRITER
      AddBits2(ll_symbols[litlen], ll_lengths[litlen], out, &bits);
      testlength++;
#else
      AddHuffmanBits(ll_symbols[litlen], ll_lengths[litlen], bp, out, outsize);
#endif
    } else {
      assert(litlen >= 3 && litlen <= ZOPFLI_MAX_MATCH);
      unsigned ds = ZopfliGetDistSymbol(dist);
      assert(d_lengths[ds]);


#ifdef FAST_BITWRITER
      AddBits2(len_symbols[litlen],
               len_lengths[litlen],
               out, &bits);

      AddBits2(d_symbols[ds], d_lengths[ds], out, &bits);

      AddBits2(ZopfliGetDistExtraBitsValue(dist),
               ZopfliGetDistExtraBits(dist),
               out, &bits);
      testlength += litlen;
#else
      unsigned lls = ZopfliGetLengthSymbol(litlen);
      assert(ll_lengths[lls]);

      AddHuffmanBits(ll_symbols[lls], ll_lengths[lls], bp, out, outsize);
      AddBits(ZopfliGetLengthExtraBitsValue(litlen),
              ZopfliGetLengthExtraBits(litlen),
              bp, out, outsize);

      AddHuffmanBits(d_symbols[ds], d_lengths[ds], bp, out, outsize);
      AddBits(ZopfliGetDistExtraBitsValue(dist),
              ZopfliGetDistExtraBits(dist),
              bp, out, outsize);
#endif
    }
  }

#ifdef FAST_BITWRITER
  *bp = bits & 7;
  (*outsize) = (bits / 8) + ((bits & 7) != 0);
  assert(testlength == expected_data_size);
#endif
}

static size_t AbsDiff(size_t x, size_t y) {
  if (x > y)
    return x - y;
  return y - x;
}
/*
 Change the population counts in a way that the consequent Hufmann tree
 compression, especially its rle-part will be more likely to compress this data
 more efficiently. length contains the size of the histogram.
 */
static void OptimizeHuffmanCountsForRlezop(int length, size_t* counts) {
  int i, k, stride;
  size_t symbol, sum, limit;


  /* 1) We don't want to touch the trailing zeros. We may break the
   rules of the format by adding more data in the distance codes. */
  for (; length >= 0; --length) {
    if (length == 0) {
      return;
    }
    if (counts[length - 1] != 0) {
      /* Now counts[0..length - 1] does not have trailing zeros. */
      break;
    }
  }

  /* 2) Let's mark all population counts that already can be encoded
   with an rle code.*/
  unsigned char* good_for_rle = (unsigned char*)calloc(length, 1);

  /* Let's not spoil any of the existing good rle codes.
   Mark any seq of 0's that is longer than 5 as a good_for_rle.
   Mark any seq of non-0's that is longer than 7 as a good_for_rle.*/
  symbol = counts[0];
  stride = 0;
  for (i = 0; i < length + 1; ++i) {
    if (i == length || counts[i] != symbol) {
      if ((symbol == 0 && stride >= 5) || stride >= 7) {
        for (k = 0; k < stride; ++k) {
          good_for_rle[i - k - 1] = 1;
        }
      }
      stride = 1;
      if (i != length) {
        symbol = counts[i];
      }
    } else {
      ++stride;
    }
  }

  /* 3) Let's replace those population counts that lead to more rle codes. */
  stride = 0;
  limit = counts[0];
  sum = 0;
  for (i = 0; i < length + 1; ++i) {
    if (i == length || good_for_rle[i]
        /* Heuristic for selecting the stride ranges to collapse. */
        || AbsDiff(counts[i], limit) >= 4) {
      if (stride >= 4) {
        /* The stride must end, collapse what we have, if we have enough (4). */
        int count = (sum + stride / 2) / stride;
        if (count < 1 && sum) count = 1;
        for (k = 0; k < stride; ++k) {
          /* We don't want to change value at counts[i],
           that is already belonging to the next stride. Thus - 1. */
          counts[i - k - 1] = count;
        }
      }
      stride = 0;
      sum = 0;
      if (i < length - 3) {
        /* All interesting strides have a count of at least 4,
         at least when non-zeros. */
        limit = (counts[i] + counts[i + 1] +
                 counts[i + 2] + counts[i + 3] + 2) / 4;
      } else if (i < length) {
        limit = counts[i];
      } else {
        limit = 0;
      }
    }
    ++stride;
    if (i != length) {
      sum += counts[i];
    }
  }

  free(good_for_rle);
}

//From brotli.
void OptimizeHuffmanCountsForRle(int length, size_t* counts) {
  // Let's make the Huffman code more compatible with rle encoding.
  for (;; --length) {
    if (!length) {
      return;  // All zeros.
    }
    if (counts[length - 1]) {
      // Now counts[0..length - 1] does not have trailing zeros.
      break;
    }
  }
  int i;

  // 2) Let's mark all population counts that already can be encoded
  // with an rle code.
  unsigned char* good_for_rle = (unsigned char*)calloc(length, 1);
  if (!good_for_rle) {
    exit(1);
  }

  // Let's not spoil any of the existing good rle codes.
  // Mark any seq of 0's that is longer as 5 as a good_for_rle.
  // Mark any seq of non-0's that is longer as 7 as a good_for_rle.
  size_t symbol = counts[0];
  int stride = 0;
  for (i = 0; i < length + 1; ++i) {
    if (i == length || counts[i] != symbol) {
      if ((!symbol && stride >= 5) || stride >= 7) {
        for (int k = 0; k < stride; ++k) {
          good_for_rle[i - k - 1] = 1;
        }
      }
      stride = 1;
      symbol = counts[i];
    } else {
      ++stride;
    }
  }

  // 3) Let's replace those population counts that lead to more rle codes.
  // Math here is in 24.8 fixed point representation.
  const int streak_limit = 1240;
  stride = 0;
  long limit = 256 * (counts[0] + counts[1] + counts[2]) / 3 + 420;
  int sum = 0;
  for (i = 0; i < length + 1; ++i) {
    if (i == length || good_for_rle[i] ||
        (i && good_for_rle[i - 1]) ||
        labs(((long)(256 * counts[i])) - limit) >= streak_limit) {
      if (stride >= 4) {
        // The stride must end, collapse what we have, if we have enough (4).
        int count = (sum + stride / 2) / stride;
        if (count < 1 && sum) {
          count = 1;
        }
        for (int k = 0; k < stride; ++k) {
          // We don't want to change value at counts[i],
          // that is already belonging to the next stride. Thus - 1.
          counts[i - k - 1] = count;
        }
      }
      stride = 0;
      sum = 0;
      if (i < length - 2) {
        // All interesting strides have a count of at least 4,
        // at least when non-zeros.
        limit = 256 * (counts[i] + counts[i + 1] + counts[i + 2]) / 3 + 420;
      } else {
        limit = 256 * counts[i];
      }
    }
    ++stride;
    if (i != length) {
      sum += counts[i];
      if (stride >= 4) {
        limit = (256 * sum + stride / 2) / stride;
      }
      if (stride == 4) {
        limit += 120;
      }
    }
  }
  free(good_for_rle);
}

static size_t CalculateBlockSymbolSize(const size_t* ll_counts, const size_t* d_counts, const unsigned* ll_lengths, const unsigned* d_lengths){
  size_t result = 0;
  size_t i = 0;
  for (i = 0; i < 286; i++){
    result += ll_lengths[i] * ll_counts[i];
  }
  for (i = 265; i < 269; i++){
    result += ll_counts[i];
  }
  for (i = 269; i < 273; i++){
    result += ll_counts[i] * 2;
  }
  for (i = 273; i < 277; i++){
    result += ll_counts[i] * 3;
  }
  for (i = 277; i < 281; i++){
    result += ll_counts[i] * 4;
  }
  for (i = 281; i < 285; i++){
    result += ll_counts[i] * 5;
  }
  for (i = 0; i < 30; i++){
    result += d_lengths[i] * d_counts[i];
  }
  for (i = 4; i < 30; i++){
    result += ((i - 2) / 2) * d_counts[i];
  }
  return result;
}
/*
Calculates the bit lengths for the symbols for dynamic blocks. Chooses bit
lengths that give the smallest size of tree encoding + encoding of all the
symbols to have smallest output size. This are not necessarily the ideal Huffman
bit lengths.
*/
static size_t GetAdvancedLengths(const unsigned short* litlens,
                                 const unsigned short* dists,
                                 size_t lstart, size_t lend,
                                 unsigned* ll_lengths, unsigned* d_lengths, unsigned char symbols){
  size_t ll_counts[288];
  size_t d_counts[32];
  size_t ll_counts2[288];
  size_t d_counts2[32];
  size_t ll_counts3[288];
  size_t d_counts3[32];
  unsigned dummy;

  ZopfliLZ77Counts(litlens, dists, lstart, lend, ll_counts, d_counts, symbols);
  memcpy(ll_counts2, ll_counts, 288 * sizeof(size_t));
  memcpy(d_counts2, d_counts, 32 * sizeof(size_t));
  memcpy(ll_counts3, ll_counts, 288 * sizeof(size_t));
  memcpy(d_counts3, d_counts, 32 * sizeof(size_t));

  OptimizeHuffmanCountsForRle(32, d_counts);
  OptimizeHuffmanCountsForRle(288, ll_counts);
  ZopfliLengthLimitedCodeLengths(ll_counts, 288, 15, ll_lengths);
  ZopfliLengthLimitedCodeLengths(d_counts, 32, 15, d_lengths);
  size_t best = CalculateBlockSymbolSize(ll_counts2, d_counts2, ll_lengths, d_lengths);
  unsigned nix = CalculateTreeSize(ll_lengths, d_lengths, 2, &dummy);
  best += nix;

  size_t* lcounts = ll_counts;
  size_t* dcounts = d_counts;


  unsigned ll_lengths2[288];
  unsigned d_lengths2[32];
  OptimizeHuffmanCountsForRlezop(32, d_counts3);
  OptimizeHuffmanCountsForRlezop(288, ll_counts3);
  ZopfliLengthLimitedCodeLengths(ll_counts3, 288, 15, ll_lengths2);
  ZopfliLengthLimitedCodeLengths(d_counts3, 32, 15, d_lengths2);
  size_t next = CalculateBlockSymbolSize(ll_counts2, d_counts2, ll_lengths2, d_lengths2);
  unsigned nextnix = CalculateTreeSize(ll_lengths2, d_lengths2, 2, &dummy);
  next += nextnix;

  if(next < best){
    best = next;
    lcounts = ll_counts3;
    dcounts = d_counts3;
    memcpy(ll_lengths, ll_lengths2, sizeof(unsigned) * 286);
    memcpy(d_lengths, d_lengths2, sizeof(unsigned) * 30);
    nix = nextnix;
  }

  ZopfliLengthLimitedCodeLengths(ll_counts2, 288, 15, ll_lengths2);
  ZopfliLengthLimitedCodeLengths(d_counts2, 32, 15, d_lengths2);
  next = CalculateBlockSymbolSize(ll_counts2, d_counts2, ll_lengths2, d_lengths2);
  nextnix = CalculateTreeSize(ll_lengths2, d_lengths2, 2, &dummy);
  next += nextnix;

  if(next < best){
    best = next;
    lcounts = ll_counts2;
    dcounts = d_counts2;
    memcpy(ll_lengths, ll_lengths2, sizeof(unsigned) * 286);
    memcpy(d_lengths, d_lengths2, sizeof(unsigned) * 30);
    nix = nextnix;
  }

  unsigned maxbits = 15;
  while(--maxbits > 8){
    ZopfliLengthLimitedCodeLengths(lcounts, 288, maxbits, ll_lengths2);
    ZopfliLengthLimitedCodeLengths(dcounts, 32, maxbits, d_lengths2);
    next = CalculateBlockSymbolSize(ll_counts2, d_counts2, ll_lengths2, d_lengths2);
    nextnix = CalculateTreeSize(ll_lengths2, d_lengths2, 2, &dummy);
    next += nextnix;

    if(next < best){
      best = next;
      memcpy(ll_lengths, ll_lengths2, sizeof(unsigned) * 286);
      memcpy(d_lengths, d_lengths2, sizeof(unsigned) * 30);
      nix = nextnix;
    }
    else if (best < next){
      break;
    }
  }

  best -= nix;
  return best;
}

size_t GetDynamicLengthsuse(unsigned* ll_lengths, unsigned* d_lengths, const size_t* ll_counts, const size_t* d_counts) {
  size_t ll_counts2[288];
  size_t d_counts2[32];

  memcpy(ll_counts2, ll_counts, 288 * sizeof(size_t));
  memcpy(d_counts2, d_counts, 32 * sizeof(size_t));
  OptimizeHuffmanCountsForRle(32, d_counts2);
  OptimizeHuffmanCountsForRle(288, ll_counts2);

  ZopfliLengthLimitedCodeLengths(ll_counts2, 288, 15, ll_lengths);
  ZopfliLengthLimitedCodeLengths(d_counts2, 32, 15, d_lengths);
  return CalculateBlockSymbolSize(ll_counts, d_counts, ll_lengths, d_lengths);
}

static size_t GetDynamicLengths(const unsigned short* litlens,
                                const unsigned short* dists,
                                size_t lstart, size_t lend,
                                unsigned* ll_lengths, unsigned* d_lengths, unsigned char symbols) {
  size_t ll_counts[288];
  size_t d_counts[32];

  ZopfliLZ77Counts(litlens, dists, lstart, lend, ll_counts, d_counts, symbols);
  return GetDynamicLengthsuse(ll_lengths, d_lengths, ll_counts, d_counts);
}

static double ZopfliCalculateEntropy2(const size_t* count, size_t n, unsigned* lengths) {
  unsigned sum = 0;
  unsigned i;
  for (i = 0; i < n; ++i) {
    sum += count[i];
  }
  if (!sum){
    memset(lengths, 0, n * sizeof(unsigned));
    return 0;
  }
  float log2sum = log2f(sum);
  double result = 0;

  for (i = 0; i < n; ++i) {
    /* When the count of the symbol is 0, but its cost is requested anyway, it
     means the symbol will appear at least once anyway, so give it the cost as if
     its count is 1.*/
    float val;
    if (!count[i]) val = log2sum;
    else {
      val = log2sum - log2f(count[i]);
    }
    if (val > 15){
      val = 15;
    }
    lengths[i] = val;
    result += val * count[i];
  }
  return result;
}

size_t GetDynamicLengths2(unsigned* ll_lengths, unsigned* d_lengths, const size_t* ll_counts, const size_t* d_counts) {
  unsigned i;
  size_t result = 0;

  result += ZopfliCalculateEntropy2(ll_counts, 288, ll_lengths);
  result += ZopfliCalculateEntropy2(d_counts, 32, d_lengths);
  for (i = 265; i < 269; i++){
    result += ll_counts[i];
  }
  for (i = 269; i < 273; i++){
    result += ll_counts[i] * 2;
  }
  for (i = 273; i < 277; i++){
    result += ll_counts[i] * 3;
  }
  for (i = 277; i < 281; i++){
    result += ll_counts[i] * 4;
  }
  for (i = 281; i < 285; i++){
    result += ll_counts[i] * 5;
  }
  for (i = 4; i < 30; i++){
    result += ((i - 2) / 2) * d_counts[i];
  }
  return result;
}

double ZopfliCalculateBlockSize(const unsigned short* litlens,
                                const unsigned short* dists,
                                size_t lstart, size_t lend, int btype, unsigned char hq, unsigned char symbols) {
  double result = 3; /* bfinal and btype bits */

  if(btype == 1) {
    size_t i;
    result += 7;
    result += 8 * (lend - lstart);
    for (i = lstart; i < lend; i++) {
      if (dists[i] == 0) {
        result += litlens[i] >= 144;
      }
      else {
        result += 5 - (litlens[i] < 115);
        result += ZopfliGetLengthExtraBits(litlens[i]);
        result += ZopfliGetDistExtraBits(dists[i]);
      }
    }
    return result;
  }
  unsigned ll_lengths[288];
  unsigned d_lengths[32];
  unsigned dummy;
  result += GetDynamicLengths(litlens, dists, lstart, lend, ll_lengths, d_lengths, symbols);
  result += CalculateTreeSize(ll_lengths, d_lengths, hq, &dummy);
  return result;
}

static unsigned char ReplaceBadCodes(unsigned short** litlens,
                            unsigned short** dists,
                            size_t* lend, const unsigned char* in, size_t instart, unsigned* ll_lengths, unsigned* d_lengths){
  size_t end = *lend;

  /* Each replaced match of length L (up to 12) expands to L entries, so the
     worst case is 12x the input; start at 3x and grow on demand. */
  size_t capacity = end * 3 + 16;
  unsigned short* litlens2 = (unsigned short*)malloc(capacity * sizeof(unsigned short));
  unsigned short* dists2 = (unsigned short*)malloc(capacity * sizeof(unsigned short));
  if (!(litlens2 && dists2)){
    exit(1);
  }

  size_t pos = instart;
  size_t k = 0;
  for (size_t i = 0; i < end; i++){
    if (i + k + 12 >= capacity){
      capacity *= 2;
      litlens2 = (unsigned short*)realloc(litlens2, capacity * sizeof(unsigned short));
      dists2 = (unsigned short*)realloc(dists2, capacity * sizeof(unsigned short));
      if (!(litlens2 && dists2)){
        exit(1);
      }
    }
    unsigned char change = 0;
    size_t length = (*dists)[i] == 0 ? 1 : (*litlens)[i];
    if (length >= 3 && length <= 12){
      /*Check if the match is cheaper than several literals*/
      const unsigned char* litplace = &in[pos - (*dists)[i]];
      unsigned litprice = 0;
      unsigned char cont = 1;
      for(unsigned j = 0; j < length; j++){
        if (!ll_lengths[*litplace]){
          //Bail out.
          cont = 0;
          break;
        }
        litprice += ll_lengths[*litplace++];
      }
      if (cont){
        unsigned char distprice = ll_lengths[ZopfliGetLengthSymbol(length)] + ZopfliGetLengthExtraBits(length) + ZopfliGetDistExtraBits((*dists)[i])
          + d_lengths[ZopfliGetDistSymbol((*dists)[i])];
        if (litprice < distprice){
          litplace = &in[pos - (*dists)[i]];
          change = 1;
          for(unsigned j = 0; j < length; j++){
            litlens2[i + k] = *litplace;
            dists2[i + k] = 0;
            k++;
            litplace++;
          }
          k--;
          (*lend) += length - 1;
        }
      }
    }
    if (!change){
      litlens2[i + k] = (*litlens)[i];
      dists2[i + k] = (*dists)[i];
    }
    pos += length;
  }

  (*litlens) = litlens2;
  (*dists) = dists2;
  return end != *lend;
}

/*
Adds a deflate block with the given LZ77 data to the output.
options: global program options
btype: the block type, must be 1 or 2
final: whether to set the "final" bit on this block, must be the last block
litlens: literal/length array of the LZ77 data, in the same format as in
    ZopfliLZ77Store.
dists: distance array of the LZ77 data, in the same format as in
    ZopfliLZ77Store.
lstart: where to start in the LZ77 data
lend: where to end in the LZ77 data (not inclusive)
expected_data_size: the uncompressed block size, used for assert, but you can
  set it to 0 to not do the assertion.
bp: output bit pointer
out: dynamic output array to append to
outsize: dynamic output array size
*/
static void AddLZ77Block(int btype, int final,
                         unsigned short* litlens,
                         unsigned short* dists,
                         size_t lend,
                         size_t expected_data_size,
                         unsigned char* bp,
                         unsigned char** out, size_t* outsize, unsigned hq, const unsigned char* in,
                         size_t instart, unsigned replaceCodes, unsigned char advanced) {
  unsigned ll_lengths[288];
  unsigned d_lengths[32];
  unsigned ll_symbols[288];
  unsigned d_symbols[32];
  unsigned best = 0;

  //Calculate final outsize, symbols and huffman tree
  size_t outpred;
  if (btype == 1) {
    /* Fixed block. */
    size_t i;
    for (i = 0; i < 144; i++) ll_lengths[i] = 8;
    for (i = 144; i < 256; i++) ll_lengths[i] = 9;
    for (i = 256; i < 280; i++) ll_lengths[i] = 7;
    for (i = 280; i < 288; i++) ll_lengths[i] = 8;
    for (i = 0; i < 32; i++) d_lengths[i] = 5;
    outpred = ZopfliCalculateBlockSize(litlens, dists, 0, lend, 1, 0, 0);
  } else{
    /* Dynamic block. */
    outpred = 3;
    outpred += GetDynamicLengths(litlens, dists, 0, lend, ll_lengths, d_lengths, 0);
    outpred += CalculateTreeSize(ll_lengths, d_lengths, hq, &best);

    unsigned char change = 1;
    for (unsigned i = 0; i < replaceCodes; i++){
      if (!(i & 1)){
        unsigned short * free1 = litlens;
        unsigned short * free2 = dists;
        change = ReplaceBadCodes(&litlens, &dists, &lend, in, instart, ll_lengths, d_lengths);
        if (!change && i + 1 != replaceCodes && i){
          outpred += CalculateTreeSize(ll_lengths, d_lengths, hq, &best);
        }
        free(free1);
        free(free2);
        if (!change){
          break;
        }
      }
      else{
        /* Recompute lengths because replacements can enlarge the Huffman header. */
        outpred = 3;
        outpred += GetDynamicLengths(litlens, dists, 0, lend, ll_lengths, d_lengths, 0);
        if (replaceCodes - i < 3 || advanced){
          outpred += CalculateTreeSize(ll_lengths, d_lengths, hq, &best);
        }
      }
    }
  }
  outpred += *outsize * 8 + *bp -((*bp != 0) * 8);
  (*out) = (unsigned char*)realloc(*out, outpred / 8 + 1 + 8);
  if (!(*out)){
    exit(1);
  }
  memset(&((*out)[*outsize]), 0, outpred / 8 + (!!(outpred & 7)) - (*outsize) + 8);

  AddBit(final, bp, out, outsize);
  AddBit(btype & 1, bp, out, outsize);
  AddBit((btype & 2) >> 1, bp, out, outsize);

  if (btype == 2){
    if(advanced){
      outpred = *outsize * 8 + *bp -((*bp != 0) * 8) + GetAdvancedLengths(litlens, dists, 0, lend, ll_lengths, d_lengths, 0);
      outpred += CalculateTreeSize(ll_lengths, d_lengths, 2, &best);
    }
    PatchDistanceCodesForBuggyDecoders(d_lengths);
    /* Describe the tree as cheaply as it can be described. The greedy
       run-length parse is measured first (size only, one pass), then the
       shortest-path parse of the same array; whichever is smaller is emitted.
       Both encode identical code lengths, so this cannot change the tokens or
       the decoded bytes -- outpred was sized for the greedy encoding, so a
       smaller one always fits. */
    int use_16 = best & 1, use_17 = best & 2, use_18 = best & 4;
    int fuse_8 = best & 8, fuse_7 = best & 16 || (hq == 1 && best == 9 && !advanced);
    size_t greedy_clcounts[19];
    size_t greedy = EncodeTree(ll_lengths, d_lengths, use_16, use_17, use_18,
                               fuse_8, fuse_7, 0, 0, 0, greedy_clcounts);
    TreePlan plan;
    size_t searched = OptimalTreeEncoding(ll_lengths, d_lengths, greedy_clcounts, &plan);
    if (searched && searched < greedy){
      outpred -= greedy - searched;
      EncodeTreePlan(&plan, bp, *out, outsize);
    }
    else{
      EncodeTree(ll_lengths, d_lengths, use_16, use_17, use_18, fuse_8, fuse_7,
                 bp, *out, outsize);
    }
  }
  ZopfliLengthsToSymbols(ll_lengths, 288, 15, ll_symbols);
  ZopfliLengthsToSymbols(d_lengths, 32, 15, d_symbols);
  AddLZ77Data(litlens, dists, 0, lend
              , expected_data_size
              , ll_symbols, ll_lengths, d_symbols, d_lengths,
              bp, *out, outsize);
  setbits(ll_symbols[256], ll_lengths[256], bp, *out, outsize);
#undef setbits

  if (!(replaceCodes & 1)){
    assert(outpred == *outsize * 8 + *bp - (*bp != 0) * 8);
  }
  if (replaceCodes){
    free(litlens);
    free(dists);
  }
}

/*
Cost in bits of emitting this range as stored (btype 0) blocks: 8 bits per
byte plus, per 65535-byte chunk, 3 header bits, up to 5 bits of byte
alignment and 32 bits of LEN/NLEN.
*/
static double CalculateStoredBlockSize(size_t blocksize) {
  size_t nchunks = blocksize ? (blocksize + 65534) / 65535 : 1;
  return blocksize * 8.0 + nchunks * 40.0;
}

/*
Emits the range [instart, inend) as stored (btype 0) blocks, chunking at the
65535-byte LEN limit. Only the last chunk carries the final bit.
*/
static void AddNonCompressedBlock(int final, const unsigned char* in,
                                  size_t instart, size_t inend,
                                  unsigned char* bp,
                                  unsigned char** out, size_t* outsize) {
  size_t blocksize = inend - instart;
  size_t nchunks = blocksize ? (blocksize + 65534) / 65535 : 1;
  size_t needed = *outsize + blocksize + nchunks * 6 + 8;
  (*out) = (unsigned char*)realloc(*out, needed);
  if (!(*out)){
    exit(1);
  }
  memset(&((*out)[*outsize]), 0, needed - *outsize);

  size_t pos = instart;
  do {
    size_t rem = inend - pos;
    unsigned blocklen = rem > 65535 ? 65535 : (unsigned)rem;
    int currfinal = final && (pos + blocklen == inend);
    AddBit(currfinal, bp, out, outsize);
    AddBit(0, bp, out, outsize);
    AddBit(0, bp, out, outsize);
    /* Byte-align: the rest of the current byte is zero padding. */
    *bp = 0;
    (*out)[(*outsize)++] = blocklen & 0xFF;
    (*out)[(*outsize)++] = (blocklen >> 8) & 0xFF;
    (*out)[(*outsize)++] = (~blocklen) & 0xFF;
    (*out)[(*outsize)++] = ((~blocklen) >> 8) & 0xFF;
    memcpy(&((*out)[*outsize]), &in[pos], blocklen);
    (*outsize) += blocklen;
    pos += blocklen;
  } while (pos < inend);
}

static void DeflateDynamicBlock(const ZopfliOptions* options, int final,
                                const unsigned char* in,
                                size_t instart, size_t inend,
                                unsigned char* bp,
                                unsigned char** out, size_t* outsize, unsigned char* costmodelnotinited, SymbolStats* statsp, unsigned char twiceMode, ZopfliLZ77Store* twiceStore, unsigned mfinexport) {
  size_t blocksize = inend - instart;
  ZopfliLZ77Store store;
  int btype = 2;

  ZopfliInitLZ77Store(&store);

  if (blocksize <= options->skipdynamic){
    btype = 1;
    ZopfliLZ77OptimalFixed(options, in, instart, inend, &store, mfinexport);
  }
  else{
    ZopfliLZ77Optimal2(options, in, instart, inend, &store, *costmodelnotinited, statsp, mfinexport);
    *costmodelnotinited = 0;
  }

  /* For small block, encoding with fixed tree can be smaller. For large block,
  don't bother doing this expensive test, dynamic tree will be better.*/
  if (blocksize > options->skipdynamic && store.size < options->trystatic){
    ZopfliLZ77Store fixedstore;
    ZopfliInitLZ77Store(&fixedstore);
    ZopfliLZ77OptimalFixed(options, in, instart, inend, &fixedstore, 0);
    double dyncost = ZopfliCalculateBlockSize(store.litlens, store.dists, 0, store.size, 2, options->searchext, store.symbols);
    /* Must describe fixedstore, not store (the MT twin below gets this right).
       Inert today because both are 0 on the optimal-parse path, but a wrong
       symbols flag here would misprice the fixed block and pick the wrong
       btype. */
    double fixedcost = ZopfliCalculateBlockSize(fixedstore.litlens, fixedstore.dists, 0, fixedstore.size, 1, options->searchext, fixedstore.symbols);
    if (fixedcost <= dyncost) {
      btype = 1;
      ZopfliCleanLZ77Store(&store);
      store = fixedstore;
    } else {
      ZopfliCleanLZ77Store(&fixedstore);
    }
  }

  if (twiceMode & 1){
    ZopfliInitLZ77Store(twiceStore);
    twiceStore->dists = store.dists;
    twiceStore->litlens = store.litlens;
    twiceStore->size = store.size;
    twiceStore->symbols = store.symbols;
  }
  else{
    /* On incompressible data even the best Huffman block expands; a stored
       block is then cheaper and restores the non-expansion guarantee. */
    double chosencost = ZopfliCalculateBlockSize(store.litlens, store.dists, 0, store.size, btype, options->searchext, store.symbols);
    if (CalculateStoredBlockSize(blocksize) < chosencost) {
      AddNonCompressedBlock(final, in, instart, inend, bp, out, outsize);
      ZopfliCleanLZ77Store(&store);
      return;
    }
    AddLZ77Block(btype, final,
                 store.litlens, store.dists, store.size,
                 blocksize, bp, out, outsize, options->searchext, in, instart, options->replaceCodes, options->advanced);

    if (!options->replaceCodes){
      ZopfliCleanLZ77Store(&store);
    }
  }
}

#ifndef NOMULTI
struct BlockData {
  int btype;
  ZopfliLZ77Store store;
  size_t start;
  size_t end;
  SymbolStats* statsp;
};

static void DeflateDynamicBlock2(const ZopfliOptions* options, const unsigned char* in,
                                 BlockData** instore, BlockData* blockend, std::mutex& mtx) {
  for(;;) {
    mtx.lock();
    BlockData* store = *instore;
    if(store == blockend){
      mtx.unlock();
      return;
    }
    (*instore)++;
    mtx.unlock();
    size_t instart = store->start;
    size_t inend = store->end;
    size_t blocksize = inend - instart;
    store->btype = 2;

    ZopfliInitLZ77Store(&store->store);

    if (blocksize <= options->skipdynamic){
      store->btype = 1;
      ZopfliLZ77OptimalFixed(options, in, instart, inend, &store->store, 0);
    }
    else{
      ZopfliLZ77Optimal2(options, in, instart, inend, &store->store, 1, store->statsp, 0);
    }

    /* For small block, encoding with fixed tree can be smaller. For large block,
     don't bother doing this expensive test, dynamic tree will be better.*/
    if (blocksize > options->skipdynamic && store->store.size < options->trystatic){
      double dyncost, fixedcost;
      ZopfliLZ77Store fixedstore;
      ZopfliInitLZ77Store(&fixedstore);
      ZopfliLZ77OptimalFixed(options, in, instart, inend, &fixedstore, 0);
      dyncost = ZopfliCalculateBlockSize(store->store.litlens, store->store.dists, 0, store->store.size, 2, options->searchext, store->store.symbols);
      fixedcost = ZopfliCalculateBlockSize(fixedstore.litlens, fixedstore.dists, 0, fixedstore.size, 1, options->searchext, fixedstore.symbols);
      if (fixedcost <= dyncost) {
        store->btype = 1;
        ZopfliCleanLZ77Store(&store->store);
        store->store = fixedstore;
      } else {
        ZopfliCleanLZ77Store(&fixedstore);
      }
    }
  }
}


/* ---------------------------------------------------------------------------
Re-partitioning runs of adjacent matches.

Two matches that follow each other cover one contiguous stretch of output. Where
that stretch is split between them is not forced by the data -- it is whatever
the parser happened to pick -- and moving it changes which length symbols get
used, which can be cheaper even though the bytes produced are identical. A pair
covering 260 bytes as 258+2 has to pay for a 2-byte "match" that is not even
legal; as 130+130 it pays two mid-range length symbols instead.

Only distances already present in the pair are reused, so this is not a
matchfinder: the search is over where to cut, not over what to point at. A cut
at offset L is legal when the first distance still copies correctly that far
forward and the second still copies correctly that far back, both of which are
pointwise conditions on the input, hence checkable directly and monotone in L.

Everything here preserves the decoded bytes exactly.
--------------------------------------------------------------------------- */

#endif  /* NOMULTI -- the block repartitioning below is not threaded, and
           the single threaded emitter calls into it too */

/* Bits to code one token under the given code, with unused symbols priced high
   rather than banned so a fresh choice can still be made and re-costed after. */
static double TokenCost(unsigned litlen, unsigned dist,
                        const unsigned* ll_lengths, const unsigned* d_lengths) {
  if (!dist) return ll_lengths[litlen] ? ll_lengths[litlen] : 15;
  unsigned ls = ZopfliGetLengthSymbol(litlen);
  unsigned ds = ZopfliGetDistSymbol(dist);
  return (ll_lengths[ls] ? ll_lengths[ls] : 15) + ZopfliGetLengthExtraBits(litlen)
       + (d_lengths[ds] ? d_lengths[ds] : 15) + ZopfliGetDistExtraBits(dist);
}

/* Longest L <= maxlen for which `dist` copies correctly starting at `pos`. */
static size_t MatchExtent(const unsigned char* in, size_t pos, size_t dist, size_t maxlen) {
  size_t l = 0;
  while (l < maxlen && in[pos + l] == in[pos + l - dist]) l++;
  return l;
}

/* ---------------------------------------------------------------------------
Optimal re-partition of a WHOLE run of adjacent matches.

Re-cutting one pair at a time reaches a local optimum but cannot see that a run
of three or four matches might be better expressed as a different number of
pieces altogether. For a maximal run this does the exact thing instead: a
shortest path over the run's output bytes, where at each offset the choice is a
literal or a match at any distance the run already uses.

Still not a matchfinder -- the distance set is exactly the distances already in
the run, so nothing new is ever pointed at, and the bytes produced are unchanged
by construction. Two things keep it cheap. For a fixed distance the longest
legal match at every offset follows from one backward recurrence,
E[p] = in[p]==in[p-d] ? E[p+1]+1 : 0, so after that the search does no byte
comparisons at all. And every length inside one length symbol codes to the same
number of bits, so only the top of each symbol's range is worth trying.
--------------------------------------------------------------------------- */

#define REPART_MAX_DISTS 4
#define REPART_MAX_SPAN 65536

/* The longest length in each length symbol's range. Only these are worth
   trying: every length inside one symbol codes to the same number of bits, so
   the longest covers the most output for that price. 29 entries, tabulated
   once. */
static const std::vector<unsigned short>& LengthGroups(void) {
  static const std::vector<unsigned short> t = [](){
    std::vector<unsigned short> v;
    for (unsigned len = ZOPFLI_MIN_MATCH; len <= ZOPFLI_MAX_MATCH; ) {
      unsigned sym = ZopfliGetLengthSymbol(len);
      unsigned top = len;
      while (top < ZOPFLI_MAX_MATCH && ZopfliGetLengthSymbol(top + 1) == sym) top++;
      v.push_back((unsigned short)top);
      len = top + 1;
    }
    return v;
  }();
  return t;
}

/* Index into LengthGroups() of the group holding `len`, so the search can jump
   straight to the longest legal candidate instead of scanning for it. */
static const unsigned char* LengthGroupIndex(void) {
  static const std::vector<unsigned char> t = [](){
    const std::vector<unsigned short>& g = LengthGroups();
    std::vector<unsigned char> v(ZOPFLI_MAX_MATCH + 1, 0);
    unsigned gi = 0;
    for (unsigned len = ZOPFLI_MIN_MATCH; len <= ZOPFLI_MAX_MATCH; len++) {
      while (g[gi] < len) gi++;
      v[len] = (unsigned char)gi;
    }
    return v;
  }();
  return &t[0];
}

/* Shortest path over one run. `lcost[len]` is the length half of a token's
   price and `dcost[d]` the distance half, both precomputed by the caller: a
   candidate then costs one add instead of four table lookups, which is what
   makes this affordable at every effort level rather than only the top ones. */
static float RepartitionRun(const unsigned char* in, size_t pos, size_t span,
                            const unsigned short* dset, unsigned ndist,
                            const float* lcost, const float* dcost, const float* litcost,
                            std::vector<unsigned short>& outll,
                            std::vector<unsigned short>& outdd) {
  /* Reused across runs: these are the only allocations in the search. */
  static thread_local std::vector<float> cost;
  static thread_local std::vector<unsigned short> pieceLen, pieceDist, E;
  cost.assign(span + 1, 0.0f);
  pieceLen.assign(span + 1, 0);
  pieceDist.assign(span + 1, 0);
  /* E[d][p]: longest copy at offset p using dset[d], capped inside the run. */
  E.assign((size_t)ndist * (span + 1), 0);
  const std::vector<unsigned short>& groups = LengthGroups();
  const unsigned short* gp = &groups[0];
  const unsigned ngroups = (unsigned)groups.size();
  const unsigned char* gidx = LengthGroupIndex();
  (void)ngroups;

  for (unsigned d = 0; d < ndist; d++) {
    unsigned short* e = &E[(size_t)d * (span + 1)];
    size_t dist = dset[d];
    e[span] = 0;
    for (size_t p = span; p-- > 0; ) {
      size_t abs = pos + p;
      if (abs >= dist && in[abs] == in[abs - dist]) {
        unsigned v = e[p + 1] + 1;
        if (v > ZOPFLI_MAX_MATCH) v = ZOPFLI_MAX_MATCH;
        if (v > span - p) v = (unsigned)(span - p);
        e[p] = (unsigned short)v;
      } else {
        e[p] = 0;
      }
    }
  }

  cost[span] = 0;
  const float* costp = &cost[0];
  /* Only the five longest legal lengths are tried. Beyond that the search
     stops paying: the full 29 costs twice the CPU for four bytes over the
     corpus. */
  const unsigned gtopk = 5;
  for (size_t p = span; p-- > 0; ) {
    float best = litcost[in[pos + p]] + costp[p + 1];
    unsigned bl = 0, bd = 0;
    for (unsigned d = 0; d < ndist; d++) {
      unsigned maxlen = E[(size_t)d * (span + 1) + p];
      if (maxlen < ZOPFLI_MIN_MATCH) continue;
      float dc = dcost[d];
      /* Walk the length groups down from the longest legal one. */
      unsigned hi = gidx[maxlen];
      unsigned lo = gtopk && hi >= gtopk ? hi - gtopk + 1 : 0;
      for (unsigned g = hi + 1; g-- > lo; ) {
        unsigned use = gp[g] < maxlen ? gp[g] : maxlen;
        float c = lcost[use] + dc + costp[p + use];
        if (c < best) { best = c; bl = use; bd = dset[d]; }
      }
    }
    cost[p] = best;
    pieceLen[p] = (unsigned short)bl;
    pieceDist[p] = (unsigned short)bd;
  }

  for (size_t p = 0; p < span; ) {
    if (pieceLen[p]) {
      outll.push_back(pieceLen[p]);
      outdd.push_back(pieceDist[p]);
      p += pieceLen[p];
    } else {
      outll.push_back(in[pos + p]);
      outdd.push_back(0);
      p++;
    }
  }
  return cost[0];
}

/* Re-partition every maximal run of >= 3 adjacent matches in the store under a
   fixed code. Returns 1 if any token changed; the caller re-prices the block
   exactly and reverts if it did not pay. */
static unsigned char RepartitionRuns(const unsigned char* in, size_t instart,
                                     ZopfliLZ77Store* store,
                                     const unsigned* ll_lengths, const unsigned* d_lengths,
                                     unsigned forbid_ls = 0, unsigned forbid_ls2 = 0,
                                     unsigned char relax_all = 0) {
  std::vector<unsigned short> outll, outdd;
  outll.reserve(store->size);
  outdd.reserve(store->size);
  unsigned char changed = 0;
  size_t pos = instart;

  /* Split a token's price into its length half and its distance half, both of
     which are loop invariants of the search below. */
  float lcost[ZOPFLI_MAX_MATCH + 1];
  for (unsigned len = ZOPFLI_MIN_MATCH; len <= ZOPFLI_MAX_MATCH; len++) {
    unsigned ls = ZopfliGetLengthSymbol(len);
    lcost[len] = (float)((ll_lengths[ls] ? ll_lengths[ls] : 15) + ZopfliGetLengthExtraBits(len));
    /* Price a targeted symbol out of the search. The DP sees only per-token
       costs under a fixed tree, so it cannot notice that dropping a symbol's
       last use shrinks the header; forbidding it puts that option in front. */
    if ((forbid_ls && ls == forbid_ls) || (forbid_ls2 && ls == forbid_ls2)) lcost[len] = 1e9f;
  }
  float litcost[256];
  for (unsigned c = 0; c < 256; c++) litcost[c] = (float)(ll_lengths[c] ? ll_lengths[c] : 15);
  const std::vector<unsigned short>& groups = LengthGroups();

  for (size_t k = 0; k < store->size; ) {
    if (!store->dists[k]) {
      outll.push_back(store->litlens[k]);
      outdd.push_back(0);
      pos += 1; k++;
      continue;
    }
    size_t run = k, span = 0;
    while (run < store->size && store->dists[run]) { span += store->litlens[run]; run++; }

    unsigned short dset[REPART_MAX_DISTS];
    unsigned ndist = 0;
    for (size_t j = k; j < run && ndist < REPART_MAX_DISTS; j++) {
      unsigned char seen = 0;
      for (unsigned t = 0; t < ndist; t++) if (dset[t] == store->dists[j]) seen = 1;
      if (!seen) dset[ndist++] = store->dists[j];
    }

    /* Which runs are worth searching, from the win rates measured over the
       192-file corpus. Runs of 3-6 matches yield 98% of all improvements while
       runs of 7+ are a quarter of the work for under 2% of them, and a run
       whose matches all share one distance essentially never improves
       (6 wins in 6190). */
    unsigned char skip = run - k < 3 || run - k > 6 || ndist < 2 || span > REPART_MAX_SPAN;
    /* Those bounds are win rates for the ordinary objective. Matches using a
       rare length are usually isolated, and even a single-distance run can
       shed one by splitting a match or spelling a tail as literals, so a
       targeted run is looked at whatever its shape. */
    /* Look at every run, not just the shapes that pay under a fixed-tree
       cost model. The gate above encodes win rates measured with that model;
       a caller that prices the result by emitting it can afford to ask about
       runs the model would never have proposed -- a lone match re-spelled as
       two, or a tail as literals. */
    if (relax_all && span <= REPART_MAX_SPAN) skip = 0;
    if (forbid_ls && span <= REPART_MAX_SPAN){
      for (size_t j = k; j < run; j++){
        unsigned js = ZopfliGetLengthSymbol(store->litlens[j]);
        if (js == forbid_ls || (forbid_ls2 && js == forbid_ls2)){ skip = 0; break; }
      }
    }
    float dcost[REPART_MAX_DISTS];
    float now = 0;
    if (!skip) {
      for (unsigned t = 0; t < ndist; t++) {
        unsigned ds = ZopfliGetDistSymbol(dset[t]);
        dcost[t] = (float)((d_lengths[ds] ? d_lengths[ds] : 15) + ZopfliGetDistExtraBits(dset[t]));
      }
      for (size_t j = k; j < run; j++) {
        now += lcost[store->litlens[j]]
             + dcost[0];  /* replaced below when the distance is not dset[0] */
        if (store->dists[j] != dset[0]) {
          now -= dcost[0];
          unsigned ds = ZopfliGetDistSymbol(store->dists[j]);
          now += (float)((d_lengths[ds] ? d_lengths[ds] : 15) + ZopfliGetDistExtraBits(store->dists[j]));
        }
      }
    }

    if (skip) {
      for (size_t j = k; j < run; j++) {
        outll.push_back(store->litlens[j]);
        outdd.push_back(store->dists[j]);
      }
    } else {
      size_t mark = outll.size();
      float got = RepartitionRun(in, pos, span, dset, ndist, lcost, dcost, litcost, outll, outdd);
      if (got + 1e-4f < now) {
        changed = 1;
      } else {
        outll.resize(mark); outdd.resize(mark);
        for (size_t j = k; j < run; j++) {
          outll.push_back(store->litlens[j]);
          outdd.push_back(store->dists[j]);
        }
      }
    }
    pos += span;
    k = run;
  }

  if (changed) {
    store->litlens = (unsigned short*)realloc(store->litlens, outll.size() * sizeof(unsigned short));
    store->dists = (unsigned short*)realloc(store->dists, outdd.size() * sizeof(unsigned short));
    if (!store->litlens || !store->dists){
      exit(1);
    }
    memcpy(store->litlens, &outll[0], outll.size() * sizeof(unsigned short));
    memcpy(store->dists, &outdd[0], outdd.size() * sizeof(unsigned short));
    store->size = outll.size();
  }
  return changed;
}

/* Re-cut every adjacent match pair in the store under a fixed code. Returns 1
   if any token changed. Caller re-prices the block exactly and reverts if the
   change did not actually pay. */
static unsigned char RepartitionMatches(const unsigned char* in, size_t instart,
                                        ZopfliLZ77Store* store,
                                        const unsigned* ll_lengths, const unsigned* d_lengths) {
  unsigned char changed = 0;
  size_t pos = instart;
  for (size_t k = 0; k + 1 < store->size; ) {
    unsigned l1 = store->litlens[k], dA = store->dists[k];
    if (!dA) { pos += 1; k++; continue; }
    unsigned l2 = store->litlens[k + 1], dB = store->dists[k + 1];
    if (!dB) { pos += l1; k++; continue; }

    size_t total = (size_t)l1 + l2;
    size_t end = pos + total;
    double base = TokenCost(l1, dA, ll_lengths, d_lengths)
                + TokenCost(l2, dB, ll_lengths, d_lengths);

    /* How far the first distance reaches forward, and how early the second can
       start. Both sets are contiguous because the copy condition is pointwise. */
    size_t maxA = l1 + MatchExtent(in, pos + l1, dA, (total < ZOPFLI_MAX_MATCH ? total : ZOPFLI_MAX_MATCH) - l1);
    size_t minB = pos + l1;
    while (minB > pos && minB - 1 >= dB && end - (minB - 1) <= ZOPFLI_MAX_MATCH
           && in[minB - 1] == in[minB - 1 - dB]) minB--;

    double bestcost = base;
    size_t bestl1 = l1;
    unsigned char merge = 0, mergeuseB = 0;

    size_t lo = minB > pos + ZOPFLI_MIN_MATCH ? minB - pos : (size_t)ZOPFLI_MIN_MATCH;
    size_t hi = maxA < total - ZOPFLI_MIN_MATCH ? maxA : total - ZOPFLI_MIN_MATCH;
    for (size_t c = lo; c <= hi; c++) {
      if (total - c > ZOPFLI_MAX_MATCH) continue;
      double cost = TokenCost(c, dA, ll_lengths, d_lengths)
                  + TokenCost(total - c, dB, ll_lengths, d_lengths);
      if (cost + 1e-9 < bestcost) { bestcost = cost; bestl1 = c; merge = 0; }
    }
    /* One match instead of two, when either distance spans the whole stretch. */
    if (total <= ZOPFLI_MAX_MATCH) {
      if (maxA >= total) {
        double cost = TokenCost(total, dA, ll_lengths, d_lengths);
        if (cost + 1e-9 < bestcost) { bestcost = cost; merge = 1; mergeuseB = 0; }
      }
      if (minB <= pos) {
        double cost = TokenCost(total, dB, ll_lengths, d_lengths);
        if (cost + 1e-9 < bestcost) { bestcost = cost; merge = 1; mergeuseB = 1; }
      }
    }

    if (merge) {
      store->litlens[k] = (unsigned short)total;
      store->dists[k] = (unsigned short)(mergeuseB ? dB : dA);
      memmove(store->litlens + k + 1, store->litlens + k + 2,
              (store->size - k - 2) * sizeof(unsigned short));
      memmove(store->dists + k + 1, store->dists + k + 2,
              (store->size - k - 2) * sizeof(unsigned short));
      store->size--;
      changed = 1;
      /* The merged token may now pair usefully with the next one. */
      continue;
    }
    if (bestl1 != l1) {
      store->litlens[k] = (unsigned short)bestl1;
      store->litlens[k + 1] = (unsigned short)(total - bestl1);
      changed = 1;
    }
    pos += store->litlens[k];
    k++;
  }
  return changed;
}

/*
Re-evaluates block boundaries after the optimal parse and emits the result.

ZopfliBlockSplit chooses split points from a cheap LAZY parse, before the
optimal parser runs. The tokens that actually get encoded are therefore not the
ones the boundaries were chosen for, so a split that paid for itself on the
lazy stream can be a net loss on the optimal one -- each block costs a full
Huffman header, and two adjacent blocks whose statistics turned out similar are
cheaper as one.

Merging is always lossless: the token sequence is unchanged, only the Huffman
coding of it differs, so this cannot alter the decoded bytes.

Greedy to a fixed point, using the same exact cost function used to pick the
block type (tree included). Blocks are merged only on a strict improvement.
*/
static void MergeAndEmitBlocks(const ZopfliOptions* options, int final,
                               const unsigned char* in, size_t inend,
                               size_t* bstart, ZopfliLZ77Store* stores,
                               size_t nblocks, int* btypes,
                               unsigned char* bp, unsigned char** out, size_t* outsize) {
  double* cost = (double*)malloc(nblocks * sizeof(double));
  if (!cost){
    exit(1);
  }
  for (size_t i = 0; i < nblocks; i++){
    double dyn = ZopfliCalculateBlockSize(stores[i].litlens, stores[i].dists, 0, stores[i].size,
                                          2, options->searchext, stores[i].symbols);
    double fix = ZopfliCalculateBlockSize(stores[i].litlens, stores[i].dists, 0, stores[i].size,
                                          1, options->searchext, stores[i].symbols);
    btypes[i] = fix <= dyn ? 1 : 2;
    cost[i] = fix <= dyn ? fix : dyn;
  }

  unsigned char merged = 1;
  while (merged && nblocks > 1){
    merged = 0;
    for (size_t i = 0; i + 1 < nblocks; ){
      /* Concatenating the two token runs is what the merged block would encode. */
      size_t n = stores[i].size + stores[i + 1].size;
      unsigned short* ll = (unsigned short*)malloc(n * sizeof(unsigned short));
      unsigned short* dd = (unsigned short*)malloc(n * sizeof(unsigned short));
      if (!ll || !dd){
        exit(1);
      }
      memcpy(ll, stores[i].litlens, stores[i].size * sizeof(unsigned short));
      memcpy(dd, stores[i].dists, stores[i].size * sizeof(unsigned short));
      memcpy(ll + stores[i].size, stores[i + 1].litlens, stores[i + 1].size * sizeof(unsigned short));
      memcpy(dd + stores[i].size, stores[i + 1].dists, stores[i + 1].size * sizeof(unsigned short));

      double dyn = ZopfliCalculateBlockSize(ll, dd, 0, n, 2, options->searchext, stores[i].symbols);
      double fix = ZopfliCalculateBlockSize(ll, dd, 0, n, 1, options->searchext, stores[i].symbols);
      int mtype = fix <= dyn ? 1 : 2;
      double mcost = fix <= dyn ? fix : dyn;

      if (mcost + 1e-9 < cost[i] + cost[i + 1] && stores[i].symbols == stores[i + 1].symbols){
        free(stores[i].litlens);
        free(stores[i].dists);
        free(stores[i + 1].litlens);
        free(stores[i + 1].dists);
        stores[i].litlens = ll;
        stores[i].dists = dd;
        stores[i].size = n;
        btypes[i] = mtype;
        cost[i] = mcost;
        for (size_t j = i + 1; j + 1 < nblocks; j++){
          stores[j] = stores[j + 1];
          btypes[j] = btypes[j + 1];
          cost[j] = cost[j + 1];
          bstart[j] = bstart[j + 1];
        }
        nblocks--;
        merged = 1;
      }
      else{
        free(ll);
        free(dd);
        i++;
      }
    }
  }

  /* Merging deletes boundaries that stopped paying for themselves. The ones
     that survive are still standing where a LAZY-parse estimate put them, which
     is rarely where the optimal parse would have wanted them, so slide each one
     to its best position. Only the split point between two neighbours moves --
     the token sequence is untouched -- so like merging this cannot change the
     decoded bytes.

     Hill-climb on a geometric ladder of offsets: big steps find the basin,
     small ones land in it, and the ladder keeps this to a few dozen exact cost
     evaluations per boundary instead of one per token.

     A few dozen exact block costings per boundary is a Huffman build each:
     1.1s at -3 to find 686 bytes, hence the `postparse` gate. */
  /* The slide and every pass after it run at -8/-9 only (searchext >= 2).
     Measured at -3 they cost 12-13%% of the runtime for ~0.03%% of size -- there
     is no long zopfli search to hide behind at the low modes. At -8/-9 they are
     what puts those modes ahead of origin on both axes. Merging above is exempt:
     0.02s, effectively free.
     gzip/zip streams keep the passes at every mode: there the whole file is
     deflated exactly once, so the per-trial cost argument never applied, and
     gating them off was a plain ratio loss. */
  const unsigned char postparse = options->searchext >= 2 || !options->isPNG;

  for (size_t pass = 0; pass < 2 && postparse; pass++){
    unsigned char moved = 0;
    for (size_t i = 0; i + 1 < nblocks; i++){
      /* Moving a boundary means recomputing where it falls in the INPUT, which
         reads litlens as match lengths. In a symbols-form store those are
         length symbols instead, so the byte arithmetic below would be wrong;
         such a store never reaches here today, but skip it rather than rely on
         that. */
      if (stores[i].symbols || stores[i + 1].symbols) continue;
      size_t n = stores[i].size + stores[i + 1].size;
      if (n < 2) continue;

      unsigned short* ll = (unsigned short*)malloc(n * sizeof(unsigned short));
      unsigned short* dd = (unsigned short*)malloc(n * sizeof(unsigned short));
      if (!ll || !dd){
        exit(1);
      }
      memcpy(ll, stores[i].litlens, stores[i].size * sizeof(unsigned short));
      memcpy(dd, stores[i].dists, stores[i].size * sizeof(unsigned short));
      memcpy(ll + stores[i].size, stores[i + 1].litlens, stores[i + 1].size * sizeof(unsigned short));
      memcpy(dd + stores[i].size, stores[i + 1].dists, stores[i + 1].size * sizeof(unsigned short));

      size_t split = stores[i].size;
      double bestcost = cost[i] + cost[i + 1];
      int bt0 = btypes[i], bt1 = btypes[i + 1];
      double c0 = cost[i], c1 = cost[i + 1];

      /* Exact cost of one side, picking its block type the same way the
         emitter will. A fixed-tree block only ever wins when it is small
         enough that its header dominates, which is the test DeflateDynamicBlock
         already applies, so skip that half of the work on big ranges. */
      auto sidecost = [&](size_t lo, size_t hi, int* btype) {
        double dyn = ZopfliCalculateBlockSize(ll, dd, lo, hi, 2, options->searchext, stores[i].symbols);
        if (hi - lo < options->trystatic){
          double fix = ZopfliCalculateBlockSize(ll, dd, lo, hi, 1, options->searchext, stores[i].symbols);
          if (fix <= dyn){ *btype = 1; return fix; }
        }
        *btype = 2;
        return dyn;
      };

      /* Pattern search: keep taking the largest step that still improves and
         halve it when neither direction does. That walks to the same place a
         full ladder rescan would, for a fraction of the exact cost evaluations. */
      size_t step = 1;
      while (step * 2 < n) step *= 2;
      while (step){
        unsigned char improved = 0;
        for (int dir = -1; dir <= 1; dir += 2){
          size_t cand = dir < 0 ? (split > step ? split - step : 0)
                                : (split + step < n ? split + step : n);
          if (cand == 0 || cand == n || cand == split) continue;
          int q0, q1;
          double t0 = sidecost(0, cand, &q0);
          double t1 = sidecost(cand, n, &q1);
          if (t0 + t1 + 1e-9 < bestcost){
            bestcost = t0 + t1;
            split = cand;
            c0 = t0; c1 = t1;
            bt0 = q0; bt1 = q1;
            improved = 1;
            break;
          }
        }
        if (!improved) step /= 2;
      }

      if (split != stores[i].size){
        /* Re-partitioning shifts the byte boundary by however much the tokens
           that changed sides decode to. */
        size_t bytes = 0;
        for (size_t k = 0; k < split; k++) bytes += dd[k] ? ll[k] : 1;
        free(stores[i].litlens);
        free(stores[i].dists);
        free(stores[i + 1].litlens);
        free(stores[i + 1].dists);
        stores[i].litlens = (unsigned short*)malloc(split * sizeof(unsigned short));
        stores[i].dists = (unsigned short*)malloc(split * sizeof(unsigned short));
        stores[i + 1].litlens = (unsigned short*)malloc((n - split) * sizeof(unsigned short));
        stores[i + 1].dists = (unsigned short*)malloc((n - split) * sizeof(unsigned short));
        if (!stores[i].litlens || !stores[i].dists || !stores[i + 1].litlens || !stores[i + 1].dists){
          exit(1);
        }
        memcpy(stores[i].litlens, ll, split * sizeof(unsigned short));
        memcpy(stores[i].dists, dd, split * sizeof(unsigned short));
        memcpy(stores[i + 1].litlens, ll + split, (n - split) * sizeof(unsigned short));
        memcpy(stores[i + 1].dists, dd + split, (n - split) * sizeof(unsigned short));
        stores[i].size = split;
        stores[i + 1].size = n - split;
        bstart[i + 1] = bstart[i] + bytes;
        btypes[i] = bt0; btypes[i + 1] = bt1;
        cost[i] = c0; cost[i + 1] = c1;
        moved = 1;
      }
      free(ll);
      free(dd);
    }
    if (!moved) break;
  }

  /* Re-cut match runs. The search runs under the block's current code, but
     changing tokens changes that code, so the result is priced exactly and
     rolled back unless it really is smaller.

     Gated by `postparse` above, like every pass from the slide down. */
  for (size_t i = 0; i < nblocks && postparse; i++){
    if (stores[i].symbols || stores[i].size < 2) continue;
    for (unsigned round = 0; round < 3; round++){
      unsigned ll_lengths[288], d_lengths[32];
      GetDynamicLengths(stores[i].litlens, stores[i].dists, 0, stores[i].size,
                        ll_lengths, d_lengths, 0);

      size_t oldsize = stores[i].size;
      /* RepartitionRuns may reallocate and resize the store, so the snapshot is
         restored into a fresh allocation rather than over the old one. */
      unsigned short* keepll = (unsigned short*)malloc(oldsize * sizeof(unsigned short));
      unsigned short* keepdd = (unsigned short*)malloc(oldsize * sizeof(unsigned short));
      if (!keepll || !keepdd){
        exit(1);
      }
      memcpy(keepll, stores[i].litlens, oldsize * sizeof(unsigned short));
      memcpy(keepdd, stores[i].dists, oldsize * sizeof(unsigned short));

      unsigned char touched = RepartitionMatches(in, bstart[i], &stores[i], ll_lengths, d_lengths);
      /* The whole-run search visits every output byte of every run, which is
         cheap next to a 40-iteration parse and decidedly not next to a 2-
         iteration one: at -3 it costs 25% more CPU for 0.006%, where at -9 it
         is 3% for a result of the same order. So it is reserved for the modes
         that have already bought that kind of effort. */
      touched |= RepartitionRuns(in, bstart[i], &stores[i], ll_lengths, d_lengths);
      if (!touched){
        free(keepll); free(keepdd);
        break;
      }

      int q;
      double dyn = ZopfliCalculateBlockSize(stores[i].litlens, stores[i].dists, 0, stores[i].size,
                                            2, options->searchext, 0);
      q = 2;
      double now = dyn;
      if (stores[i].size < options->trystatic){
        double fix = ZopfliCalculateBlockSize(stores[i].litlens, stores[i].dists, 0, stores[i].size,
                                              1, options->searchext, 0);
        if (fix <= dyn){ now = fix; q = 1; }
      }
      if (now + 1e-9 < cost[i]){
        cost[i] = now;
        btypes[i] = q;
        free(keepll); free(keepdd);
      }
      else{
        free(stores[i].litlens);
        free(stores[i].dists);
        stores[i].litlens = keepll;
        stores[i].dists = keepdd;
        stores[i].size = oldsize;
        break;
      }
    }
  }

  /* Re-SPLIT (gated by `postparse`).
     Everything above only ever removes a boundary (merging) or moves
     one (sliding); nothing can add one. The split points came from a cheap lazy
     parse, so where the optimal parse would have wanted a boundary that the
     lazy parse did not put one, no later pass could create it -- columbo, which
     re-splits the finished stream, found exactly that: one 4293-token block of
     ours priced 18020 bits, and cut in two it prices 6700 + 11262 = 17962.

     Run the split search on the tokens that are actually being encoded, price
     each candidate exactly, and take it only on a strict improvement. Repeat
     until a pass changes nothing, since a new half can itself be splittable. */
  std::vector<ZopfliLZ77Store> fstores(stores, stores + nblocks);
  std::vector<size_t> fstart(bstart, bstart + nblocks);
  std::vector<int> fbtypes(btypes, btypes + nblocks);
  std::vector<double> fcost(cost, cost + nblocks);

  for (unsigned pass = 0; pass < 3 && postparse; pass++){
    unsigned char split_any = 0;
    for (size_t i = 0; i < fstores.size(); i++){
      size_t n = fstores[i].size;
      if (n < options->noblocksplitlz * 2) continue;

      size_t* sp = 0;
      size_t nsp = 0;
      ZopfliBlockSplitLZ77(fstores[i].litlens, fstores[i].dists, n, &sp, &nsp, options,
                           fstores[i].symbols);
      if (!nsp){ free(sp); continue; }

      double best = fcost[i];
      size_t bestk = 0;
      int bq0 = 2, bq1 = 2;
      double bc0 = 0, bc1 = 0;
      for (size_t t = 0; t < nsp; t++){
        size_t k = sp[t];
        if (k == 0 || k >= n) continue;
        int q0 = 2, q1 = 2;
        double t0 = ZopfliCalculateBlockSize(fstores[i].litlens, fstores[i].dists, 0, k, 2,
                                             options->searchext, fstores[i].symbols);
        if (k < options->trystatic){
          double f0 = ZopfliCalculateBlockSize(fstores[i].litlens, fstores[i].dists, 0, k, 1,
                                               options->searchext, fstores[i].symbols);
          if (f0 <= t0){ t0 = f0; q0 = 1; }
        }
        double t1 = ZopfliCalculateBlockSize(fstores[i].litlens, fstores[i].dists, k, n, 2,
                                             options->searchext, fstores[i].symbols);
        if (n - k < options->trystatic){
          double f1 = ZopfliCalculateBlockSize(fstores[i].litlens, fstores[i].dists, k, n, 1,
                                               options->searchext, fstores[i].symbols);
          if (f1 <= t1){ t1 = f1; q1 = 1; }
        }
        if (t0 + t1 + 1e-9 < best){
          best = t0 + t1; bestk = k; bq0 = q0; bq1 = q1; bc0 = t0; bc1 = t1;
        }
      }
      free(sp);
      if (!bestk) continue;

      /* Materialize the two halves. The byte boundary is wherever the first
         half's tokens decode to. */
      size_t bytes = 0;
      for (size_t k = 0; k < bestk; k++) bytes += fstores[i].dists[k] ? fstores[i].litlens[k] : 1;

      ZopfliLZ77Store lo = fstores[i], hi = fstores[i];
      lo.size = bestk;
      hi.size = n - bestk;
      lo.litlens = (unsigned short*)malloc(lo.size * sizeof(unsigned short));
      lo.dists = (unsigned short*)malloc(lo.size * sizeof(unsigned short));
      hi.litlens = (unsigned short*)malloc(hi.size * sizeof(unsigned short));
      hi.dists = (unsigned short*)malloc(hi.size * sizeof(unsigned short));
      if (!lo.litlens || !lo.dists || !hi.litlens || !hi.dists) exit(1);
      memcpy(lo.litlens, fstores[i].litlens, lo.size * sizeof(unsigned short));
      memcpy(lo.dists, fstores[i].dists, lo.size * sizeof(unsigned short));
      memcpy(hi.litlens, fstores[i].litlens + bestk, hi.size * sizeof(unsigned short));
      memcpy(hi.dists, fstores[i].dists + bestk, hi.size * sizeof(unsigned short));
      free(fstores[i].litlens);
      free(fstores[i].dists);

      fstores[i] = lo;
      fbtypes[i] = bq0;
      fcost[i] = bc0;
      fstores.insert(fstores.begin() + i + 1, hi);
      fstart.insert(fstart.begin() + i + 1, fstart[i] + bytes);
      fbtypes.insert(fbtypes.begin() + i + 1, bq1);
      fcost.insert(fcost.begin() + i + 1, bc1);
      split_any = 1;
      i++;  /* the new right half is examined by the next pass */
    }
    if (!split_any) break;
  }
  nblocks = fstores.size();
  stores = &fstores[0];
  bstart = &fstart[0];
  btypes = &fbtypes[0];
  { double* oldcost = cost; cost = &fcost[0]; free(oldcost); }

  /* Joint refinement of the split blocks.
     Two things make this different from the passes above, and both were needed
     before it stopped costing more than it found:

     1. It runs AFTER the boundaries are settled. Doing it earlier changes the
        tokens the re-split then sees, and the two searches -- each accepting
        under its own model -- came out net worse.
     2. It accepts on what the emitter WRITES, not on ZopfliCalculateBlockSize.
        AddLZ77Block runs its own tree search (replaceCodes/advanced) that the
        cost model does not describe, and at the one-or-two-byte margin this
        search works at, the model's ranking inverts against the emitted bytes
        often enough to grow files that it had scored as improvements.

     The lever is a length symbol used once or twice: dropping its last use
     pays in the header, which no per-token cost can express, so the search is
     re-run with that symbol priced out and the result kept only if the block
     really does come out shorter. */
  for (size_t i = 0; i < fstores.size() && postparse; i++){
    if (fstores[i].symbols || fstores[i].size < 2) continue;
    size_t bspan = (i + 1 < fstart.size() ? fstart[i + 1] : inend) - fstart[i];

    /* AddLZ77Block takes ownership of the token arrays when replaceCodes is
       set (it frees them, which is why the emit loop below only cleans the
       store when it is not), so measuring costs a throwaway copy. */
    auto emitbits = [&](const ZopfliLZ77Store* st, int bt) {
      unsigned short* cl = (unsigned short*)malloc(st->size * sizeof(unsigned short));
      unsigned short* cd = (unsigned short*)malloc(st->size * sizeof(unsigned short));
      if (!cl || !cd) exit(1);
      memcpy(cl, st->litlens, st->size * sizeof(unsigned short));
      memcpy(cd, st->dists, st->size * sizeof(unsigned short));
      unsigned char tbp = 0;
      unsigned char* tout = 0;
      size_t tsize = 0;
      AddLZ77Block(bt, 0, cl, cd, st->size, bspan, &tbp, &tout, &tsize,
                   options->searchext, in, fstart[i], options->replaceCodes,
                   options->advanced);
      double bits = (double)tsize * 8 - (tbp ? 8 - tbp : 0);
      free(tout);
      if (!options->replaceCodes){ free(cl); free(cd); }
      return bits;
    };
    auto emitcost = [&](const ZopfliLZ77Store* st, int* bt) {
      double d = emitbits(st, 2);
      *bt = 2;
      if (st->size < options->trystatic){
        double f = emitbits(st, 1);
        if (f < d){ d = f; *bt = 1; }
      }
      return d;
    };

    for (unsigned round = 0; round < 2; round++){
      unsigned ll_lengths[288], d_lengths[32];
      GetDynamicLengths(fstores[i].litlens, fstores[i].dists, 0, fstores[i].size,
                        ll_lengths, d_lengths, 0);

      size_t lsfreq[288];
      memset(lsfreq, 0, sizeof(lsfreq));
      for (size_t t = 0; t < fstores[i].size; t++){
        if (fstores[i].dists[t]) lsfreq[ZopfliGetLengthSymbol(fstores[i].litlens[t])]++;
      }
      unsigned targets[4];
      unsigned ntarget = 0;
      for (unsigned ls = 257; ls < 286 && ntarget < 4; ls++){
        if (lsfreq[ls] && lsfreq[ls] <= 2) targets[ntarget++] = ls;
      }
      /* Pairs as well as singles: two rare symbols can be worth dropping
         together when neither pays alone, since each costs payload and only
         the combined header saving covers it. And one candidate with no symbol
         targeted but every run eligible -- the shapes the ordinary pass
         declines on win rate, which this pass can judge because it prices by
         emitting. Both are quadratic-ish or broad, so both are reserved for
         -9, as the whole-run search above is.

         The relaxed candidate needs no target, so a block with no rare symbol
         still gets it. */
      unsigned npair = options->searchext >= 3 ? ntarget * (ntarget - 1) / 2 : 0;
      unsigned nrelax = options->searchext >= 3 ? 1 : 0;
      if (!ntarget && !nrelax) break;

      int basebt = fbtypes[i];
      double best = emitcost(&fstores[i], &basebt);
      int bestbt = basebt;
      ZopfliLZ77Store keep;
      keep.litlens = 0;
      keep.dists = 0;
      keep.size = 0;

      for (unsigned t = 0; t < ntarget + npair + nrelax; t++){
        unsigned f1 = 0, f2 = 0;
        unsigned char relax = 0;
        if (t >= ntarget + npair) relax = 1;
        else if (t < ntarget) f1 = targets[t];
        else {
          unsigned q = t - ntarget, a_ = 0, b_ = 1;
          while (q--){ if (++b_ >= ntarget){ a_++; b_ = a_ + 1; } }
          f1 = targets[a_]; f2 = targets[b_];
        }
        ZopfliLZ77Store trial = fstores[i];
        trial.litlens = (unsigned short*)malloc(trial.size * sizeof(unsigned short));
        trial.dists = (unsigned short*)malloc(trial.size * sizeof(unsigned short));
        if (!trial.litlens || !trial.dists) exit(1);
        memcpy(trial.litlens, fstores[i].litlens, trial.size * sizeof(unsigned short));
        memcpy(trial.dists, fstores[i].dists, trial.size * sizeof(unsigned short));

        if (RepartitionRuns(in, fstart[i], &trial, ll_lengths, d_lengths, f1, f2, relax)){
          int tb;
          double c = emitcost(&trial, &tb);
          if (c + 1e-9 < best){
            best = c; bestbt = tb;
            free(keep.litlens); free(keep.dists);
            keep = trial;
            continue;
          }
        }
        free(trial.litlens);
        free(trial.dists);
      }

      if (!keep.litlens) break;
      free(fstores[i].litlens);
      free(fstores[i].dists);
      fstores[i] = keep;
      fbtypes[i] = bestbt;
      fcost[i] = best;
    }
  }

  for (size_t i = 0; i < nblocks; i++){
    size_t start = bstart[i];
    size_t end = i + 1 < nblocks ? bstart[i + 1] : inend;
    int islast = (i + 1 == nblocks) && final;
    if (CalculateStoredBlockSize(end - start) < cost[i]) {
      AddNonCompressedBlock(islast, in, start, end, bp, out, outsize);
      ZopfliCleanLZ77Store(&stores[i]);
      continue;
    }
    AddLZ77Block(btypes[i], islast, stores[i].litlens, stores[i].dists, stores[i].size,
                 end - start, bp, out, outsize, options->searchext, in, start,
                 options->replaceCodes, options->advanced);
    if (!options->replaceCodes){
      ZopfliCleanLZ77Store(&stores[i]);
    }
  }
}

#ifndef NOMULTI

static void DeflateSplittingFirst2(
  const ZopfliOptions* options, int final,
  const unsigned char* in, size_t inend,
  unsigned char* bp, unsigned char** out, size_t* outsize,
  size_t npoints, size_t* splitpoints, SymbolStats* statsp,
 unsigned char twiceMode, ZopfliLZ77Store* twiceStore, size_t msize)
{
  size_t mnext = msize;
  unsigned numblocks = npoints + 1;

  unsigned threads = options->multithreading;
  if(threads > numblocks){
    threads = numblocks;
  }
  std::vector<std::thread> multi (threads);
  std::vector<BlockData> d (numblocks);
  size_t i;

  for (i = 0; i < numblocks; i++) {
    d[i].start = i == 0 ? 0 : splitpoints[i - 1];
    d[i].end = i == npoints ? inend : splitpoints[i];
    d[i].statsp = &statsp[i];
  }
  BlockData* data = &d[0];
  BlockData* blockend = data + numblocks;
  std::mutex mtx;
  for (i = 0; i < threads; i++) {
    multi[i] = std::thread(DeflateDynamicBlock2,options, in, &data, blockend, std::ref(mtx));
  }
  for(std::thread& t : multi) {
    t.join();
  }

  if (twiceMode & 1){
    unsigned j = 0;

    for(;;){
      ZopfliInitLZ77Store(twiceStore);
      for(; j < numblocks; j++){
        twiceStore->litlens = (unsigned short*)realloc(twiceStore->litlens, sizeof(unsigned short) * (twiceStore->size + d[j].store.size));
        twiceStore->dists = (unsigned short*)realloc(twiceStore->dists, sizeof(unsigned short) * (twiceStore->size + d[j].store.size));
        memcpy(twiceStore->litlens + twiceStore->size, d[j].store.litlens, d[j].store.size * sizeof(unsigned short));
        memcpy(twiceStore->dists + twiceStore->size, d[j].store.dists, d[j].store.size * sizeof(unsigned short));
        free(d[j].store.dists);
        free(d[j].store.litlens);
        twiceStore->size += d[j].store.size;
        if(d[j].end == mnext){
          mnext += msize;
          j++;
          break;
        }
      }

      if(j == numblocks){
        break;
      }
      twiceStore++;
    }
  }
  else if (numblocks > 1){
    /* Every block's tokens are already in hand here, exactly as on the serial
       path, so the boundaries get the same post-parse re-check. Merging is a
       pure re-encoding of an unchanged token sequence, so it needs no
       coordination with the threads that produced them. */
    std::vector<ZopfliLZ77Store> stores (numblocks);
    std::vector<size_t> bstart (numblocks);
    std::vector<int> btypes (numblocks);
    for (i = 0; i < numblocks; i++) {
      stores[i] = d[i].store;
      bstart[i] = d[i].start;
      btypes[i] = d[i].btype;
    }
    MergeAndEmitBlocks(options, final, in, inend, &bstart[0], &stores[0], numblocks, &btypes[0],
                       bp, out, outsize);
  }
  else{
    for (i = 0; i < numblocks; i++) {
      size_t start = i == 0 ? 0 : splitpoints[i - 1];
      size_t end = i == npoints ? inend : splitpoints[i];

      double chosencost = ZopfliCalculateBlockSize(d[i].store.litlens, d[i].store.dists, 0, d[i].store.size, d[i].btype, options->searchext, d[i].store.symbols);
      if (CalculateStoredBlockSize(end - start) < chosencost) {
        AddNonCompressedBlock(i == npoints && final, in, start, end, bp, out, outsize);
        ZopfliCleanLZ77Store(&d[i].store);
        continue;
      }
      AddLZ77Block(d[i].btype, i == npoints && final,
                   d[i].store.litlens, d[i].store.dists, d[i].store.size,
                   end - start, bp, out, outsize, options->searchext, in, start, options->replaceCodes, options->advanced);
      if (!options->replaceCodes){
        ZopfliCleanLZ77Store(&d[i].store);
      }
    }
  }

  free(splitpoints);
  free(statsp);
}

static void ZopfliDeflateMulti(const ZopfliOptions* options, int final,
                               const unsigned char* in, const size_t insize,
                               unsigned char* bp, unsigned char** out, size_t* outsize){
  size_t msize = ZOPFLI_MASTER_BLOCK_SIZE;

  if (!options->isPNG && options->numiterations == 1){
    msize /= 5;
  }
  ZopfliLZ77Store* lf = 0;//!
  ZopfliLZ77Store dummy;
  if(options->twice){
    lf = (ZopfliLZ77Store*)malloc(((insize / msize) + 1) * sizeof(ZopfliLZ77Store));
    if(!lf){
      return;
    }
  }

  for (unsigned it = 0; it <= options->twice; it++) {
    size_t i = 0;
    size_t npoints = 0;
    size_t* splitpoints = 0;
    SymbolStats* stats = 0;

    unsigned mblocks = 0;
    while (i < insize) {
      if(it == 0 && options->twice){
        ZopfliInitLZ77Store(lf + mblocks);
      }

      int masterfinal = (i + msize >= insize);
      size_t size = masterfinal ? insize - i : msize;
      ZopfliBlockSplit(options, in, i, i + size, &splitpoints, &npoints, &stats, 1 + (!!it), it ? lf[mblocks] : dummy);
      if(i + size < insize){
        ZOPFLI_APPEND_DATA(i + size, &splitpoints, &npoints);
      }
      mblocks++;
      i += size;
    }

    DeflateSplittingFirst2(options, final, in, insize, bp,
                           out, outsize, npoints, splitpoints, stats,
                           options->twice && it != options->twice, lf, msize);
  }
  if(options->twice){
    free(lf);
  }
}
#endif

/*
 Does squeeze strategy where first block splitting is done, then each block is
 squeezed.
 Parameters: see description of the ZopfliDeflate function.
 */
static void DeflateSplittingFirst(const ZopfliOptions* options,
                                  int final,
                                  const unsigned char* in,
                                  size_t instart, size_t inend,
                                  unsigned char* bp,
                                  unsigned char** out, size_t* outsize, unsigned char* costmodelnotinited, unsigned char twiceMode, ZopfliLZ77Store* twiceStore) {
  size_t* splitpoints = 0;
  size_t npoints = 0;
  SymbolStats* statsp = 0;
  ZopfliBlockSplit(options, in, instart, inend, &splitpoints, &npoints, &statsp, twiceMode, *twiceStore);

  ZopfliLZ77Store* stores = 0;
  /* Collect every block's optimal-parse tokens before emitting anything, so the
     boundaries can be re-checked against the tokens that will actually be
     encoded (see MergeAndEmitBlocks). DeflateDynamicBlock already supports
     collect-instead-of-emit for the "twice" mode; reuse it. */
  unsigned char collect = !(twiceMode & 1);
  size_t* bstart = 0;
  int* btypes = 0;
  if ((twiceMode & 1) || collect){
    stores = (ZopfliLZ77Store*)malloc((npoints + 1) * sizeof(ZopfliLZ77Store));
    if(!stores){
      exit(1);
    }
  }
  if (collect){
    bstart = (size_t*)malloc((npoints + 1) * sizeof(size_t));
    btypes = (int*)malloc((npoints + 1) * sizeof(int));
    if(!bstart || !btypes){
      exit(1);
    }
    for (size_t i = 0; i <= npoints; i++){
      btypes[i] = 2;   /* refined from the collected tokens in MergeAndEmitBlocks */
    }
  }
  for (size_t i = 0; i <= npoints; i++) {
    size_t start = i == 0 ? instart : splitpoints[i - 1];
    size_t end = i == npoints ? inend : splitpoints[i];
    unsigned x = npoints == 0 ? 0 : i == 0 ? 2 : i == npoints ? 1 : 3;
    if (collect){
      bstart[i] = start;
    }
    DeflateDynamicBlock(options, i == npoints && final, in, start, end,
                        bp, out, outsize, costmodelnotinited, &(statsp[i]),
                        collect ? (twiceMode | 1) : twiceMode, stores ? stores + i : 0, x);
  }
  if (collect){
    MergeAndEmitBlocks(options, final, in, inend, bstart, stores, npoints + 1, btypes,
                       bp, out, outsize);
    free(bstart);
    free(btypes);
    free(stores);
    free(splitpoints);
    free(statsp);
    return;
  }
  if (twiceMode & 1){
    ZopfliInitLZ77Store(twiceStore);
    for(size_t i = 0; i < npoints + 1; i++){
      twiceStore->litlens = (unsigned short*)realloc(twiceStore->litlens, sizeof(unsigned short) * (twiceStore->size + stores->size));
      twiceStore->dists = (unsigned short*)realloc(twiceStore->dists, sizeof(unsigned short) * (twiceStore->size + stores->size));
      memcpy(twiceStore->litlens + twiceStore->size, stores->litlens, stores->size * sizeof(unsigned short));
      memcpy(twiceStore->dists + twiceStore->size, stores->dists, stores->size * sizeof(unsigned short));
      free(stores->dists);
      free(stores->litlens);
      twiceStore->size += stores->size;
      stores++;
    }
    free(stores - (npoints + 1));
  }

  free(splitpoints);
  free(statsp);
}

/*
Deflate a part, to allow ZopfliDeflate() to use multiple master blocks if
needed.
It is possible to call this function multiple times in a row, shifting
instart and inend to next bytes of the data. If instart is larger than 0, then
previous bytes are used as the initial dictionary for LZ77.
This function will usually output multiple deflate blocks. If final is 1, then
the final bit will be set on the last block.
*/
static void ZopfliDeflatePart(const ZopfliOptions* options, int final,
                       const unsigned char* in, size_t instart, size_t inend,
                       unsigned char* bp, unsigned char** out,
                       size_t* outsize, unsigned char* costmodelnotinited, unsigned char twiceMode, ZopfliLZ77Store* twiceStore) {
  DeflateSplittingFirst(options, final, in, instart, inend, bp, out, outsize, costmodelnotinited, twiceMode, twiceStore);
}

void ZopfliDeflate(const ZopfliOptions* options, int final,
                   const unsigned char* in, size_t insize,
                   unsigned char* bp, unsigned char** out, size_t* outsize) {
  if (!insize){
    (*out) = (unsigned char*)realloc(*out, *outsize + 10);
    if (!(*out)){
      exit(1);
    }
    /* AddBit/AddBits OR into these bytes (and the fast AddBits writes 3 bytes
       past), so they must start zeroed -- otherwise the end-of-block code
       carries whatever the allocator left behind. Reachable from the new
       ancillary-chunk path when a chunk decompresses to zero bytes. */
    memset(&((*out)[*outsize]), 0, 10);
    AddBit(final, bp, out, outsize);
    AddBits(1, 2, bp, *out, outsize);  // btype 01
    AddBits(0, 7, bp, *out, outsize);
    return;
  }
#ifndef NOMULTI
  if(options->multithreading > 1 && insize >= options->noblocksplit){
    ZopfliDeflateMulti(options, final, in, insize, bp, out, outsize);
    return;
  }
#endif
#if ZOPFLI_MASTER_BLOCK_SIZE == 0
  ZopfliDeflatePart(options, final, in, 0, insize, bp, out, outsize, &costmodelnotinited);
#else

  size_t i = 0;
  size_t msize = ZOPFLI_MASTER_BLOCK_SIZE;
  unsigned char costmodelnotinited = 1;
  if (!options->isPNG && options->numiterations == 1){
    msize /= 5;
  }
  while (i < insize) {
    int masterfinal = (i + msize >= insize);
    int final2 = final && masterfinal;
    size_t size = masterfinal ? insize - i : msize;
    ZopfliLZ77Store lf;
    ZopfliInitLZ77Store(&lf);
    if (!options->twice){
      ZopfliDeflatePart(options, final2, in, i, i + size, bp, out, outsize, &costmodelnotinited, 0, &lf);
    }
    else{
      unsigned char cache = costmodelnotinited;
      ZopfliDeflatePart(options, final2, in, i, i + size, bp, out, outsize, &costmodelnotinited, 1, &lf);
      for (unsigned it = 0; it < options->twice; it++) {
        costmodelnotinited = cache;
        ZopfliDeflatePart(options, final2, in, i, i + size, bp, out, outsize, &costmodelnotinited, 2 + (it != options->twice - 1), &lf);
      }
    }
    i += size;
  }
#endif
}
