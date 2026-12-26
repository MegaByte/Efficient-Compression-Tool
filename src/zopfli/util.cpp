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

#include <limits.h>

#include "zopfli.h"

namespace {

struct LengthCodeTable {
  LengthCode codes[ZOPFLI_MAX_MATCH + 1];
  constexpr LengthCodeTable() : codes{} {
    unsigned length = ZOPFLI_MIN_MATCH;
    for (unsigned symbol = 257; symbol < 285; symbol++) {
      const unsigned extrabits = symbol < 265 ? 0 : (symbol - 261) / 4;
      for (unsigned value = 0; value < 1u << extrabits && length < ZOPFLI_MAX_MATCH; value++) {
        codes[length++] = {(unsigned short)symbol, (unsigned char)extrabits, (unsigned char)value};
      }
    }
    codes[ZOPFLI_MAX_MATCH] = {285, 0, 0};
  }
};

constexpr LengthCodeTable kLengthCodeTable;

/* The settings of a mode. */
struct ModeOptions {
  int numiterations;
  unsigned searchext;
  unsigned noblocksplit;
  unsigned trystatic;
  unsigned skipdynamic;
};

/* One iteration uses only the statistics of the block splitter, which can be far off: a periodic file
of 134 KB needed 78 KB, and only 476 bytes with gzip -9. The second one corrects this. */
const ModeOptions kModes[8] = {
  { 2, 0,    0, 180, 800}, /* 2 */
  { 2, 0,    0, 180, 512}, /* 3 */
  { 2, 0,    0, 180, 512}, /* 4 */
  { 3, 1,    0, 180, 200}, /* 5 */
  { 8, 1,  800,  80, 200}, /* 6 */
  {13, 1, 1800,  80, 200}, /* 7 */
  {40, 2, 2000,  80, 120}, /* 8 */
  {60, 3, 3000,  80, 100}  /* 9 */
};

}  // namespace

const LengthCode* const kLengthCodes = kLengthCodeTable.codes;

void ZopfliInitOptions(ZopfliOptions* options, unsigned mode, unsigned multithreading, unsigned isPNG,
                       unsigned iterations, unsigned stagnations, unsigned ultra) {
  options->twice = mode / 10000;
  mode %= 10000;
  if (mode > 9 && iterations == UINT_MAX) iterations = mode;
  if (mode > 9) mode = 9;
  if (mode < 2) mode = 2;

  const ModeOptions& m = kModes[mode - 2];
  options->numiterations = iterations != UINT_MAX ? iterations > 0 ? iterations : 1 : m.numiterations;
  /* It is good enough for images. */
  if (isPNG && mode == 2 && iterations == UINT_MAX) options->numiterations = 1;
  options->numstagnations = stagnations ? stagnations : options->numiterations;
  if (iterations != UINT_MAX || mode > 5) options->fast = 0;
  else if (isPNG) options->fast = mode > 3 ? 1 : 2;
  else options->fast = mode > 3 ? 2 : mode == 3 ? 3 : 4;
  options->searchext = m.searchext;
  options->noblocksplit = m.noblocksplit;
  options->trystatic = m.trystatic;
  options->skipdynamic = m.skipdynamic;
  options->num = mode < 6 ? 3 : 9;
  options->replaceCodes = mode > 2 ? 1001 : 1;
  options->multithreading = multithreading;
  options->isPNG = isPNG;
  /* A single iteration has no chance to correct statistics that do not fit. */
  options->reuse_costmodel = (!isPNG || mode > 6) && multithreading < 2 && options->numiterations > 1;
  options->seed = 0;
  options->statweight = 0.5f;
  options->ranmod = 3;
  /* Level 1 makes files a little smaller in almost no time. At -9, level 2 takes 9.5 times
  as long for another 0.005%. */
  options->ultra = ultra != UINT_MAX ? ultra : mode >= 5;
  options->greed = isPNG && mode <= 3 ? 50 : 258;
  options->advanced = mode >= 5 ? 2 : 1;
#ifdef ZOPFLI_NO_REPEAT_AFTER_ZERO_RUN
  options->applecompat = 1;
#else
  options->applecompat = 0;
#endif
}
