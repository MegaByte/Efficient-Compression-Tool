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

#ifndef ZOPFLI_TREE_H_
#define ZOPFLI_TREE_H_

/* The Huffman codes of blocks, and their encoding at the start of dynamic blocks. */

#include <stddef.h>

#include "lz77.h"
#include "util.h"

struct CodeLengths {
  unsigned litlens[kNumLitLens];
  unsigned dists[kNumDists];
};

/* The lengths of the fixed code. */
void GetFixedCodeLengths(CodeLengths* lengths);

/* Changes the counts so that the resulting code lengths have more repetitions, which can
be encoded in fewer bits. */
void OptimizeCountsForRle(SymbolCounts* counts);

/* Finds good code lengths for the counts in a single attempt. Returns the size of the
symbols and their extra bits. */
size_t GetCodeLengths(const SymbolCounts& counts, CodeLengths* lengths);

/* Tries several ways to find code lengths, and considers the size of their encoding. */
void GetBestCodeLengths(const SymbolCounts& counts, CodeLengths* lengths);

/* Returns the size of the symbols and their extra bits. */
size_t GetSymbolSize(const SymbolCounts& counts, const CodeLengths& lengths);

/* Estimates the size of the encoded code lengths. effort is ZopfliOptions.searchext. */
size_t GetTreeSize(const CodeLengths& lengths, unsigned effort);

/* Estimates the size of a dynamic block with the code lengths of GetCodeLengths. */
size_t GetDynamicBlockSize(const LZ77Token* tokens, size_t numtokens, unsigned effort);

/* The size of a block with the fixed code. */
size_t GetFixedBlockSize(const LZ77Token* tokens, size_t numtokens);

/* A way to encode code lengths. */
struct TreeEncoding {
  unsigned numsymbols;
  unsigned char symbols[kNumLitLens + kNumDists];  /* 0 to 18 */
  unsigned char extra[kNumLitLens + kNumDists];  /* The extra bits of 16 to 18. */
  unsigned lengths[19];  /* The code lengths of these symbols. */
  unsigned hlit, hdist, hclen;
  size_t size;  /* In bits. */
};

/* Finds the smallest encoding that it can, or with fast, one that is almost as small. applecompat is that of
ZopfliOptions. */
void GetBestTreeEncoding(const CodeLengths& lengths, bool applecompat, bool fast, TreeEncoding* best);

/* The order of the lengths of the code length code. */
extern const unsigned char kCodeLengthOrder[19];

#endif  /* ZOPFLI_TREE_H_ */
