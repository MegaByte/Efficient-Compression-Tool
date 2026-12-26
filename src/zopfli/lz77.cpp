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

#include "lz77.h"

#include <string.h>

#include <algorithm>
#include <memory>

#include "hashchain.h"
#include "match.h"

size_t GetByteSize(const LZ77Token* tokens, size_t numtokens) {
  size_t size = 0;
  for (size_t i = 0; i < numtokens; i++) size += tokens[i].length();
  return size;
}

bool VerifyLZ77(const LZ77Token* tokens, size_t numtokens, const unsigned char* in, size_t start, size_t end) {
  for (size_t i = 0; i < numtokens; i++) {
    const LZ77Token t = tokens[i];
    if (t.length() > end - start) return false;
    if (!t.dist) {
      if (in[start] != t.litlen) return false;
    } else {
      if (t.litlen < ZOPFLI_MIN_MATCH || t.litlen > ZOPFLI_MAX_MATCH || t.dist > start) return false;
      for (size_t k = start; k < start + t.litlen; k++) {
        if (in[k] != in[k - t.dist]) return false;
      }
    }
    start += t.length();
  }
  return start == end;
}

void CountSymbols(const LZ77Token* tokens, size_t numtokens, SymbolCounts* counts) {
  /* Lengths and then literals. Two tables are faster if a symbol occurs repeatedly. */
  enum { LITERALS = ZOPFLI_MAX_MATCH + 1 };
  size_t litlens[2][LITERALS + 256] = {{0}};
  size_t dists[2][kNumDists] = {{0}};
  for (size_t i = 0; i < numtokens; i++) {
    const LZ77Token t = tokens[i];
    litlens[i & 1][t.litlen + (t.dist ? 0 : LITERALS)]++;
    dists[i & 1][GetDistSymbol(t.dist) + 1]++;
  }

  *counts = SymbolCounts();
  for (unsigned i = 0; i < 256; i++) {
    counts->litlens[i] = litlens[0][LITERALS + i] + litlens[1][LITERALS + i];
  }
  counts->litlens[256] = 1;
  for (unsigned i = ZOPFLI_MIN_MATCH; i <= ZOPFLI_MAX_MATCH; i++) {
    counts->litlens[GetLengthSymbol(i)] += litlens[0][i] + litlens[1][i];
  }
  for (unsigned i = 0; i < 30; i++) counts->dists[i] = dists[0][i + 1] + dists[1][i + 1];
}

void LZ77Symbols::Add(unsigned litlen, unsigned dist) {
  litlens_.push_back(dist ? GetLengthSymbol(litlen) | ((litlen - ZOPFLI_MIN_MATCH) & 127) << 9 : litlen);
  dists_.push_back(GetDistSymbol(dist) + 1);
}

LZ77Symbols::LZ77Symbols(const LZ77Token* tokens, size_t numtokens) {
  litlens_.reserve(numtokens);
  dists_.reserve(numtokens);
  for (size_t i = 0; i < numtokens; i++) Add(tokens[i].litlen, tokens[i].dist);
}

void LZ77Symbols::Count(size_t start, size_t end, SymbolCounts* counts) const {
  if (end - start < 512) {
    size_t litlens[512] = {0};
    size_t dists[kNumDists + 1] = {0};
    for (size_t i = start; i < end; i++) {
      litlens[litlens_[i] & 511]++;
      dists[dists_[i]]++;
    }
    std::copy(litlens, litlens + kNumLitLens, counts->litlens);
    counts->litlens[256] = 1;
    std::copy(dists + 1, dists + kNumDists, counts->dists);
    counts->dists[kNumDists - 1] = 0;
    return;
  }
  size_t litlens[4][kNumLitLens] = {{0}};
  size_t dists[4][kNumDists] = {{0}};
  size_t i = start;
  for (; end - i >= 8; i += 8) {
    const uint64_t mask = 0x01FF01FF01FF01FFULL;
    uint64_t a = ECTLoadU64(&litlens_[i]) & mask;
    uint64_t b = ECTLoadU64(&litlens_[i + 4]) & mask;
    uint64_t c = ECTLoadU64(&dists_[i]);
    for (unsigned k = 0; k < 4; k++) {
      litlens[k][(uint16_t)(a >> (16 * k))]++;
      litlens[k][(uint16_t)(b >> (16 * k))]++;
      dists[k][(uint8_t)(c >> (8 * k))]++;
      dists[k][(uint8_t)(c >> (8 * k + 32))]++;
    }
  }
  for (; i < end; i++) {
    litlens[0][litlens_[i] & 511]++;
    dists[0][dists_[i]]++;
  }
  for (i = 0; i < kNumLitLens; i++) {
    counts->litlens[i] = litlens[0][i] + litlens[1][i] + litlens[2][i] + litlens[3][i];
  }
  counts->litlens[256] = 1;
  for (i = 0; i < 31; i++) {
    counts->dists[i] = dists[0][i + 1] + dists[1][i + 1] + dists[2][i + 1] + dists[3][i + 1];
  }
  counts->dists[31] = 0;
}

namespace {

typedef HashChain<4, 15, 16> Chain4;
typedef HashChain<3, 10, 10> Chain3;

/* Finds a match at p that is longer than length, which is at least 3. Returns its length,
or length if there is none. */
unsigned FindLongerMatch(Chain4* chain, int attempts, const unsigned char* p, const unsigned char* end, unsigned length,
                         unsigned* dist) {
  chain->InsertUpTo(p);
  const uint32_t limit = chain->Limit(p);
  uint32_t index = chain->Last(p);
  /* A longer match needs an earlier position with the last 4 of its bytes. */
  if (chain->Last(p + length - 3) < limit + length - 3) return length;
  const uint32_t first4 = ECTLoadU32(p);
  uint32_t last4 = ECTLoadU32(p + length - 3);

  for (; index >= limit && attempts; attempts--) {
    const unsigned char* match = chain->Pointer(index);
    if (ECTLoadU32(match + length - 3) == last4 && ECTLoadU32(match) == first4) {
      const unsigned found = GetMatch(p + 2, match + 2, end) - p;
      if (found > length) {
        length = found;
        *dist = p - match;
        if (p + length == end) return length;
        last4 = ECTLoadU32(p + length - 3);
        if (chain->Last(p + length - 3) < limit + length - 3) return length;
      }
    }
    index = chain->Previous(index);
  }
  return length;
}

/* Returns the distance of the last match with 3 bytes, or 0. */
unsigned FindMatch3(Chain3* chain, const unsigned char* p) {
  chain->InsertUpTo(p);
  const uint32_t limit = chain->Limit(p);
  for (uint32_t index = chain->Last(p); index >= limit; index = chain->Previous(index)) {
    const unsigned char* match = chain->Pointer(index);
    if (ECTLoadLE24(match) == ECTLoadLE24(p)) return p - match;
  }
  return 0;
}

}  // namespace

LZ77Symbols::LZ77Symbols(const ZopfliOptions& options, const unsigned char* in, size_t start, size_t end) {
  struct Finders {
    Chain4 chain4;
    Chain3 chain3;
  };
  std::unique_ptr<Finders> finders(new Finders{
    Chain4(&in[start > 32768 ? start - 32768 : 0]),
    Chain3(&in[start > 1024 ? start - 1024 : 0])});

  const int attempts = options.fast > 3 ? 16 : 650;

  /* The match of the previous position, if it is not certain yet whether to use it. */
  unsigned prevlength = 0;
  unsigned prevdist = 0;

  for (size_t i = start; i < end; i++) {
    const size_t left = end - i;
    const unsigned minlength = prevlength ? prevlength : 3;
    unsigned length = 0;
    unsigned dist = 0;
    if (left > minlength) {
      length = FindLongerMatch(&finders->chain4, attempts, &in[i],
                               &in[i + (left < ZOPFLI_MAX_MATCH ? left : ZOPFLI_MAX_MATCH)], minlength, &dist);
    }
    if (!dist) {
      length = 0;
      if (!prevlength) {
        if (left >= 3) dist = FindMatch3(&finders->chain3, &in[i]);
        if (!dist) {
          Add(in[i], 0);
          continue;
        }
        length = 3;
      }
    }

    if (length == ZOPFLI_MAX_MATCH) {
      if (prevlength) Add(in[i - 1], 0);
      prevlength = 0;
      Add(length, dist);
      i += length;
      if (dist == 1) {
        /* Do not search in a long run of the same byte. */
        for (; end - i >= ZOPFLI_MAX_MATCH && !memcmp(&in[i], &in[i - 1], ZOPFLI_MAX_MATCH); i += ZOPFLI_MAX_MATCH) {
          Add(length, dist);
        }
      }
      i--;
      continue;
    }

    if (prevlength) {
      /* Short matches are not worth it if they are far away. */
      const unsigned score = length - ((length == 4 && dist > 2048) || (length == 5 && dist > 4096));
      if (length && score > prevlength + 1) {
        Add(in[i - 1], 0);
        prevlength = length;
        prevdist = dist;
      } else {
        Add(prevlength, prevdist);
        i += prevlength - 2;
        prevlength = 0;
      }
    } else if (length < options.greed) {
      prevlength = length;
      prevdist = dist;
    } else {
      Add(length, dist);
      i += length - 1;
    }
  }
  /* The last position never has a match, so prevlength is 0 here. */
}
