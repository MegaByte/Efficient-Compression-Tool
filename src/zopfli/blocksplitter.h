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

#ifndef ZOPFLI_BLOCKSPLITTER_H_
#define ZOPFLI_BLOCKSPLITTER_H_

#include "lz77.h"
#include "squeeze.h"

/* Returns the tokens where new blocks should start to make the result small. */
std::vector<size_t> SplitTokens(const ZopfliOptions& options, const LZ77Symbols& symbols);

/* A block of the input, and an estimate of its statistics. */
struct InputBlock {
  size_t start;
  size_t end;
  SymbolStats stats;
};

/* Splits in[start..end) into blocks, according to its LZ77 data. */
std::vector<InputBlock> SplitInput(const ZopfliOptions& options, const LZ77Symbols& symbols, size_t start, size_t end);

#endif  /* ZOPFLI_BLOCKSPLITTER_H_ */
