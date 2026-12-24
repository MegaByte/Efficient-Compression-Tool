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

#ifndef ZOPFLI_LZ77_H_
#define ZOPFLI_LZ77_H_

#include <stddef.h>
#include <stdint.h>

#include <vector>

#include "util.h"
#include "zopfli.h"

/* A literal or a match. */
struct LZ77Token {
  uint16_t litlen;  /* The byte or the length. */
  uint16_t dist;  /* 0 for literals. */

  /* The number of bytes that it stands for. */
  size_t length() const { return dist ? litlen : 1; }
};

typedef std::vector<LZ77Token> LZ77Store;

/* The number of bytes that the tokens stand for. */
size_t GetByteSize(const LZ77Token* tokens, size_t numtokens);

/* Whether the tokens stand for these bytes, for assertions. */
bool VerifyLZ77(const LZ77Token* tokens, size_t numtokens, const unsigned char* in, size_t start, size_t end);

/* How often each symbol occurs. */
struct SymbolCounts {
  size_t litlens[kNumLitLens];
  size_t dists[kNumDists];
};

/* Counts the symbols of the tokens and one end symbol. */
void CountSymbols(const LZ77Token* tokens, size_t numtokens, SymbolCounts* counts);

/* LZ77 data in the form for the block splitter, which has to count symbols often. */
class LZ77Symbols {
 public:
  /* Finds matches like gzip does, with lazy matching. Bytes before start are used as the
  dictionary. */
  LZ77Symbols(const ZopfliOptions& options, const unsigned char* in, size_t start, size_t end);
  LZ77Symbols(const LZ77Token* tokens, size_t numtokens);

  size_t size() const { return dists_.size(); }

  /* The number of bytes that a token stands for. */
  size_t length(size_t i) const {
    unsigned symbol = litlens_[i] & 511;
    return symbol < 256 ? 1 : ZOPFLI_MIN_MATCH + (litlens_[i] >> 9) + 128 * (symbol >= 281);
  }

  /* Counts the symbols from start to end and one end symbol. */
  void Count(size_t start, size_t end, SymbolCounts* counts) const;

 private:
  void Add(unsigned litlen, unsigned dist);

  /* The symbols, with the lengths in the upper 7 bits. */
  std::vector<uint16_t> litlens_;
  /* The symbols plus 1, or 0 for literals. */
  std::vector<unsigned char> dists_;
};

#endif  /* ZOPFLI_LZ77_H_ */
