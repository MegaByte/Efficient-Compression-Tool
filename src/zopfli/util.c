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

#include "util.h"
#include "zopfli.h"

unsigned ZopfliGetDistExtraBits(unsigned dist) {
#ifdef __GNUC__
  if (dist < 5) return 0;
  return (31 ^ __builtin_clz(dist - 1)) - 1; /* log2(dist - 1) - 1 */
#else
  if (dist < 5) return 0;
  else if (dist < 9) return 1;
  else if (dist < 17) return 2;
  else if (dist < 33) return 3;
  else if (dist < 65) return 4;
  else if (dist < 129) return 5;
  else if (dist < 257) return 6;
  else if (dist < 513) return 7;
  else if (dist < 1025) return 8;
  else if (dist < 2049) return 9;
  else if (dist < 4097) return 10;
  else if (dist < 8193) return 11;
  else if (dist < 16385) return 12;
  else return 13;
#endif
}

unsigned ZopfliGetDistExtraBitsValue(unsigned dist) {
#ifdef __GNUC__
  if (dist < 5) {
    return 0;
  }
  int l = 31 ^ __builtin_clz(dist - 1); /* log2(dist - 1) */
  return (dist - (1 + (1 << l))) & ((1 << (l - 1)) - 1);
#else
  if (dist < 5) return 0;
  else if (dist < 9) return (dist - 5) & 1;
  else if (dist < 17) return (dist - 9) & 3;
  else if (dist < 33) return (dist - 17) & 7;
  else if (dist < 65) return (dist - 33) & 15;
  else if (dist < 129) return (dist - 65) & 31;
  else if (dist < 257) return (dist - 129) & 63;
  else if (dist < 513) return (dist - 257) & 127;
  else if (dist < 1025) return (dist - 513) & 255;
  else if (dist < 2049) return (dist - 1025) & 511;
  else if (dist < 4097) return (dist - 2049) & 1023;
  else if (dist < 8193) return (dist - 4097) & 2047;
  else if (dist < 16385) return (dist - 8193) & 4095;
  else return (dist - 16385) & 8191;
#endif
}

int ZopfliGetDistSymbol(int dist) {
#ifdef __GNUC__
  if (dist < 5) {
    return dist - 1;
  }
  int l = (31 ^ __builtin_clz(dist - 1)); /* log2(dist - 1) */
  int r = ((dist - 1) >> (l - 1)) & 1;
  return l * 2 + r;
#else
  if (dist < 193) {
    if (dist < 13) {  /* dist 0..13. */
      if (dist < 5) return dist - 1;
      else if (dist < 7) return 4;
      else if (dist < 9) return 5;
      else return 6;
    } else {  /* dist 13..193. */
      if (dist < 17) return 7;
      else if (dist < 25) return 8;
      else if (dist < 33) return 9;
      else if (dist < 49) return 10;
      else if (dist < 65) return 11;
      else if (dist < 97) return 12;
      else if (dist < 129) return 13;
      else return 14;
    }
  } else {
    if (dist < 2049) {  /* dist 193..2049. */
      if (dist < 257) return 15;
      else if (dist < 385) return 16;
      else if (dist < 513) return 17;
      else if (dist < 769) return 18;
      else if (dist < 1025) return 19;
      else if (dist < 1537) return 20;
      else return 21;
    } else {  /* dist 2049..32768. */
      if (dist < 3073) return 22;
      else if (dist < 4097) return 23;
      else if (dist < 6145) return 24;
      else if (dist < 8193) return 25;
      else if (dist < 12289) return 26;
      else if (dist < 16385) return 27;
      else if (dist < 24577) return 28;
      else return 29;
    }
  }
#endif
}

int ZopfliNextDistSymbol(int sym) {
  if (sym < 20) {return 0;}
  if (sym == 20) {return 1537;}
  if (sym == 21) {return 2049;}
  if (sym == 22) {return 3073;}
  if (sym == 23) {return 4097;}
  if (sym == 24) {return 6145;}
  if (sym == 25) {return 8193;}
  if (sym == 26) {return 12289;}
  if (sym == 27) {return 16385;}
  if (sym == 28) {return 24577;}
  return 32769;
}

unsigned ZopfliGetLengthExtraBits(unsigned l) {
  static const unsigned table[259] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1,
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
    4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
    4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
    4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
    5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
    5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
    5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
    5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
    5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
    5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
    5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
    5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 0
  };
  return table[l];
}

unsigned ZopfliGetLengthExtraBitsValue(unsigned l) {
  static const unsigned table[259] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 2, 3, 0,
    1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5,
    6, 7, 0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6,
    7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12,
    13, 14, 15, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2,
    3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,
    10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28,
    29, 30, 31, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17,
    18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 0, 1, 2, 3, 4, 5, 6,
    7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26,
    27, 28, 29, 30, 31, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
    16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 0
  };
  return table[l];
}

/*
Returns symbol in range [257-285] (inclusive).
*/
unsigned ZopfliGetLengthSymbol(unsigned l) {
  static const unsigned table[259] = {
    0, 0, 0, 257, 258, 259, 260, 261, 262, 263, 264,
    265, 265, 266, 266, 267, 267, 268, 268,
    269, 269, 269, 269, 270, 270, 270, 270,
    271, 271, 271, 271, 272, 272, 272, 272,
    273, 273, 273, 273, 273, 273, 273, 273,
    274, 274, 274, 274, 274, 274, 274, 274,
    275, 275, 275, 275, 275, 275, 275, 275,
    276, 276, 276, 276, 276, 276, 276, 276,
    277, 277, 277, 277, 277, 277, 277, 277,
    277, 277, 277, 277, 277, 277, 277, 277,
    278, 278, 278, 278, 278, 278, 278, 278,
    278, 278, 278, 278, 278, 278, 278, 278,
    279, 279, 279, 279, 279, 279, 279, 279,
    279, 279, 279, 279, 279, 279, 279, 279,
    280, 280, 280, 280, 280, 280, 280, 280,
    280, 280, 280, 280, 280, 280, 280, 280,
    281, 281, 281, 281, 281, 281, 281, 281,
    281, 281, 281, 281, 281, 281, 281, 281,
    281, 281, 281, 281, 281, 281, 281, 281,
    281, 281, 281, 281, 281, 281, 281, 281,
    282, 282, 282, 282, 282, 282, 282, 282,
    282, 282, 282, 282, 282, 282, 282, 282,
    282, 282, 282, 282, 282, 282, 282, 282,
    282, 282, 282, 282, 282, 282, 282, 282,
    283, 283, 283, 283, 283, 283, 283, 283,
    283, 283, 283, 283, 283, 283, 283, 283,
    283, 283, 283, 283, 283, 283, 283, 283,
    283, 283, 283, 283, 283, 283, 283, 283,
    284, 284, 284, 284, 284, 284, 284, 284,
    284, 284, 284, 284, 284, 284, 284, 284,
    284, 284, 284, 284, 284, 284, 284, 284,
    284, 284, 284, 284, 284, 284, 284, 285
  };
  return table[l];
}

/* Columns follow ZopfliOptionsMin: numiterations, numstagnations, searchext,
   filter_style, noblocksplit, trystatic, skipdynamic, noblocksplitlz.
   numstagnations is not used: ZopfliInitOptions takes the stagnation count from
   its caller. It was added to the struct without a column here, so every later
   value took effect one field before the one it was chosen for, and
   noblocksplitlz was 0. The modes have been tuned with the values in effect,
   and moving them back makes gzip -3 0.1% larger and changes -9 by 0.01% at
   most, so they stay where they are: searchext is 2 at -8 and 3 at -9. */
static const ZopfliOptionsMin opt[8] =
{
  { 1, 0, 0, 2000,    0, 180, 800, 0}, /* 2 */
  /* Mode 3 is the default. A single iteration parses only with the initial
     block-splitter cost model, which is catastrophic on some inputs (a
     134 KB periodic file compressed to 78 KB where gzip -9 gets 476 B, and
     ~17% worse than gzip -9 on ordinary source). A second iteration re-parses
     with statistics from the first and fixes it: -2.2% on the gzip corpus and
     -0.2% on PNG for ~8%/24% more time. */
  { 2, 1, 0, 2000,    0, 180, 512, 0}, /* 3 */
  { 2, 1, 0, 2000,    0, 180, 512, 0}, /* 4 */
  { 3, 1, 1, 2000,    0, 180, 200, 0}, /* 5 */
  { 8, 1, 1, 1300,  800,  80, 200, 0}, /* 6 */
  {13, 1, 1, 1000, 1800,  80, 200, 0}, /* 7 */
  {40, 1, 2,  800, 2000,  80, 120, 0}, /* 8 */
  {60, 2, 3,  800, 3000,  80, 100, 0}  /* 9 */
};

void ZopfliInitOptions(ZopfliOptions* options, unsigned _mode, unsigned multithreading, unsigned isPNG, unsigned iterations, unsigned stagnations, unsigned ultra) {
  options->twice = (_mode - (_mode % 10000)) / 10000;
  unsigned mode = _mode % 10000 > 9 ? 9 : _mode % 10000;
  if (mode < 2){
    //mode 1 means zlib is used instead, use negative iterations to indicate this.
    options->numiterations = -1;
    return;
  }

  ZopfliOptionsMin min = opt[mode - 2];
  options->numiterations = iterations != UINT_MAX ? iterations : _mode % 10000 > 9 ? _mode % 10000 : min.numiterations;
  options->numstagnations = stagnations == 0 ? options->numiterations : stagnations;
  options->searchext = min.searchext;
  options->filter_style = min.filter_style;
  options->noblocksplit = min.noblocksplit;
  options->trystatic = min.trystatic;
  options->skipdynamic = min.skipdynamic;
  options->noblocksplitlz = min.noblocksplitlz;

  options->num = mode < 6 ? 3 : 9;

  options->replaceCodes = 1000 * (mode > 2) + 1;
  options->multithreading = multithreading;
  options->isPNG = isPNG;
  /* Seeding a block's parse with the previous block's finished cost model pays
     only when there are further iterations to correct a seed that turned out to
     be wrong for this block. At one iteration the seed IS the cost model, so an
     inherited one that does not fit is never recovered from: measured over two
     disjoint corpora, mode 2 gives up 0.068% to it (4319045 -> 4316107 bytes),
     while modes 3-6, which iterate, gain 0.01-0.065% from it. */
  options->reuse_costmodel = (!isPNG || mode > 6) && multithreading < 2
                             && options->numiterations > 1;
  /*Search-diversification knobs. Defaults reproduce the unperturbed search;
    --extreme varies them per racing variant.*/
  options->seed = 0;
  options->statweight = 0.5f;
  options->ranmod = 3;
  options->useCache = 1;
  /* Ultra runs extra whole-block refinement passes after the main loop. Level 1
     is nearly free and slightly positive; levels 2 and 3 are not. Measured over
     a 32-file set at -9: ultra 1 costs 0.6% time for -45 B, ultra 2 costs
     **9.5x the CPU** for -166 B (-0.005%).
     It used to be derived from the iteration count, so --iterations>60 silently
     forced ultra=2 and >90 forced ultra=3 -- asking for more iterations bought
     an order of magnitude more time for a rounding error, without asking. Level
     now follows the mode alone; --ultra=i selects it explicitly. */
  options->ultra = ultra != UINT_MAX ? ultra : (mode >= 5);
  options->entropysplit = 0;  /* was mode < 3 */
  options->greed = isPNG ? mode > 3 ? 258 : 50 : 258;
  options->advanced = mode >= 5;
}
