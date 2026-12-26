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

/*
The squeeze functions compress by optimal parsing with a cost model, instead of choosing
the longest match or a single step of lazy matching.

The cost model is based on the Huffman codes, which are only known after parsing. So there
are several runs, each with a cost model from the previous one.
*/

#ifndef ZOPFLI_SQUEEZE_H_
#define ZOPFLI_SQUEEZE_H_

#include <memory>

#include "lz77.h"
#include "matchfinder.h"

struct SymbolStats {
  SymbolCounts counts;
  /* The lengths of the symbols in bits, according to their entropy or a Huffman code. */
  float litlens[kNumLitLens];
  float dists[kNumDists];
};

/* Calculates the entropy of the symbols. */
void CalculateStatistics(SymbolStats* stats);

/* What the parser keeps of a block for the next one. */
struct ParserState {
  /* end is that of the last block. */
  explicit ParserState(const unsigned char* end) : end(end) {}

  const unsigned char* const end;
  std::unique_ptr<MatchFinder> finder;  /* At the end of the block. */
  SymbolStats stats;
  bool hasstats = false;
};

/*
Finds the cheapest literals and matches for in[start..end). Bytes before start are used as
the dictionary. initialstats is the first estimate of the statistics.
state has to be new, or from the block before this one. It can also be 0.
*/
LZ77Store OptimalParse(const ZopfliOptions& options, const unsigned char* in, size_t start, size_t end,
                       const SymbolStats& initialstats, ParserState* state);

/* The same for the fixed code. */
LZ77Store OptimalParseFixed(const ZopfliOptions& options, const unsigned char* in, size_t start, size_t end, ParserState* state);

#endif  /* ZOPFLI_SQUEEZE_H_ */
