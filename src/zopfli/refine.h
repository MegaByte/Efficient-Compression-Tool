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

#ifndef ZOPFLI_REFINE_H_
#define ZOPFLI_REFINE_H_

/* Improves blocks after parsing, when the literals and matches are known. */

#include <vector>

#include "lz77.h"
#include "tree.h"

/* A block of the output. */
struct Block {
  size_t start;  /* In the input. */
  LZ77Store tokens;

  /* The rest is set by RefineBlocks. */
  size_t size;  /* In bits. */
  bool fixed = false;  /* Uses the fixed code. */
  CodeLengths lengths;
  TreeEncoding tree;
};

/* Finds the best encoding of blocks with these starts and tokens: joins and splits them,
changes the matches, and chooses the types and the codes. */
void RefineBlocks(const ZopfliOptions& options, const unsigned char* in, std::vector<Block>* blocks);

#endif  /* ZOPFLI_REFINE_H_ */
