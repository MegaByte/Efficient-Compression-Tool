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

#ifndef ZOPFLI_ZOPFLI_H_
#define ZOPFLI_ZOPFLI_H_

/* Options used throughout the compressor. ZopfliInitOptions() sets those of a mode. */
struct ZopfliOptions {
  /* The most times that a block is parsed with the statistics of the previous time. */
  int numiterations;

  /* Stops after this many iterations without improvement. */
  int numstagnations;

  /* Leaves out what takes long for a small gain. With 1, these are the last improvements of the
  finished blocks. With 2, also most of those before, and for PNG a second iteration if the
  statistics for the first one were good. With 3, the search for the best place to split a block
  estimates the size of the codes instead of making them, and the search for the encoding of the code
  lengths is shorter. With 4, only a few strings are compared to find the matches. */
  unsigned fast;

  /* Blocks up to this many bytes only use the fixed code. */
  unsigned skipdynamic;

  /* Also tries the fixed code for blocks with fewer literals and matches than this. */
  unsigned trystatic;

  /* Inputs with fewer bytes than this are not split into blocks. */
  unsigned noblocksplit;

  /* The number of points that are compared at a time in the search for the best place to
  split a block, 9 at most. */
  unsigned num;

  /* Effort for the Huffman codes and the blocks: 0 is for estimates by a single method, 1
  compares some ways to encode the code lengths, 2 all of them, and also improves the
  blocks after parsing. 3 tries more changes for that. */
  unsigned searchext;

  /* Starts with the final statistics of the previous block. */
  unsigned reuse_costmodel;

  /* The parser randomizes the statistics if it does not improve any more. Different seeds
  have slightly different results. */
  unsigned seed;

  /* The weight of the statistics of the previous iteration, compared to the last one. */
  float statweight;

  /* One of this many frequencies is changed when they are randomized. */
  unsigned ranmod;

  /* The number of threads for a single stream. */
  unsigned multithreading;

  /* The input is a filtered image. */
  unsigned isPNG;

  /* How often to look for matches that literals can replace. */
  unsigned replaceCodes;

  /* The number of times that the result is used to split the blocks better. */
  unsigned twice;

  /* How often to parse with the exact code lengths at the end: 1 for once or more, 2 and 3
  also consider more matches. */
  unsigned ultra;

  /* The parser for the block splitter uses matches of at least this length right away. */
  unsigned greed;

  /* 1 tries several ways to choose the code lengths, 2 also searches for better ones. */
  unsigned advanced;

  /* Does without a valid sequence that Apple's libcompression and the decmpfs decoder of the
  macOS kernel can not read, see tree.cpp. */
  unsigned applecompat;
};

/* mode is 2 to 9. More than that is a number of iterations, and 10000 for each time that
the blocks are split again. iterations and ultra can be UINT_MAX for the values of the
mode, and stagnations 0 for no limit. */
void ZopfliInitOptions(ZopfliOptions* options, unsigned mode, unsigned multithreading, unsigned isPNG,
                       unsigned iterations, unsigned stagnations, unsigned ultra);

#endif  /* ZOPFLI_ZOPFLI_H_ */
