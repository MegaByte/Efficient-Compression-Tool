#include <cstdlib>
// Copyright 2013 Google Inc. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//    http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// Author: lode.vandevenne@gmail.com (Lode Vandevenne)
// Author: jyrki.alakuijala@gmail.com (Jyrki Alakuijala)

// Command line tool to recompress and optimize PNG images, using zopflipng_lib.

/*Modified by Felix Hanau*/

#include <cstdio>
#include <cassert>
#include <cmath>
#include <limits.h>
#include <set>
#include <unordered_set>
#include <vector>
#include <string>
#ifndef NOMULTI
#include <atomic>
#include <thread>
#endif

#include "lodepng/lodepng_util.h"
#include "zopfli/deflate.h"
#include "main.h"
#include "apng.h"
#include "lodepng/lodepng.h"
#include "support.h"
#include "zlib/zlib.h"
#include "libdeflate/libdeflate.h"

struct ZopfliPNGOptions {
  ZopfliPNGOptions();

  unsigned Mode;

  // Allow altering hidden colors of fully transparent pixels
  bool lossy_transparent;

  // Convert 16-bit per channel images to 8-bit per channel
  bool lossy_8bit;

  // remove PNG chunks
  bool strip;

  // Keep the exact color mode (type, depth, palette order) and interlacing of
  // the input. Required for APNG: fdAT frames are raw scanlines in that format.
  bool keep_color;

  // Replace an embedded ICC profile with the sRGB chunk when the profile is
  // sRGB. Colour is preserved exactly; the profile's own text is not, so this
  // is off under --strict.
  bool srgb_substitution;

  // Keep the gAMA and cHRM chunks that an sRGB chunk makes redundant.
  bool keep_srgb_hints;

  //Use per block multithreading
  unsigned multithreading;

  unsigned quiet;

  // Absolute maximum number of iterations
  unsigned iterations;

  // Number of iterations without improvement
  unsigned stagnations;

  // Ultra level
  unsigned ultra;

  // Thread budget for the genetic filter search. Set by the caller, which owns
  // the machine-wide split across --mt-file and the --allfilters trial batch.
  unsigned threads;

  // How many differently-seeded parses to race for each deflate. 0/1 is the
  // ordinary single attempt.
  unsigned extreme;

  // Which tuning the genetic filter finder's scoring deflate uses.
  unsigned ga_scorer_variant;
};

ZopfliPNGOptions::ZopfliPNGOptions()
: lossy_transparent(true)
, lossy_8bit(false)
, strip(false)
, keep_color(false)
, srgb_substitution(false)
, keep_srgb_hints(false)
, threads(1)
, extreme(0)
, ga_scorer_variant(0)
{
}


// Deflate compressor passed as function pointer to LodePNG to have it use Zopfli
// as its compression backend.
static unsigned CustomPNGDeflate(unsigned char** out, size_t* outsize, const unsigned char* in, size_t insize, const LodePNGCompressSettings* settings) {
  const ZopfliPNGOptions* png_options = static_cast<const ZopfliPNGOptions*>(settings->custom_context);
  ZopfliOptions options;
  ZopfliInitOptions(&options, png_options->Mode, png_options->multithreading, 1, png_options->iterations, png_options->stagnations, png_options->ultra);

#ifndef NOMULTI
  /* Extreme mode: the optimal parser is a heuristic search with randomized
     restarts, and its result is chaotically sensitive to where those restarts
     land -- differently seeded runs of the SAME settings differ by up to 0.57%
     on large photographic images. There is no way to know in advance which seed
     wins, so race several and keep the smallest. Every candidate is a complete,
     valid encoding of the same data, so this cannot be lossy and cannot be
     worse than one attempt; the seeds are fixed, so it stays deterministic.
     The runs are independent, which is what makes the wall-clock cost far below
     the CPU cost on an idle machine. */
  if (png_options->extreme > 1) {
    unsigned n = png_options->extreme;
    std::vector<unsigned char*> outs(n, 0);
    std::vector<size_t> sizes(n, 0);
    std::vector<std::thread> pool;
    pool.reserve(n - 1);
    /* Two independent things perturb where the search lands, and they are
       worth different amounts: the randomized-restart seed, and skipdynamic,
       the size under which a block is parsed against a fixed tree instead of
       an iterated one. skipdynamic looks like a rule about tiny blocks but
       every block's parse is coupled to its neighbours' through shared
       matchfinder state, so changing it reshapes the whole stream -- on one
       1.7MB photo the mode's own value costs 1.8% against another. Variant 0
       is always the untouched baseline, so racing can only help. */
    /* Axes, in the order they earn their place. skipdynamic and the restart
       seed were measured here; num, greed, statweight and ranmod are the four
       knobs zopfli-krzymod exposes (--bsr, --mls, --si, --rm) that ECT had
       compiled in. Its other two search knobs are already covered: --ohh is
       the fuse_7/fuse_8 flags, which the shortest-path code-length parse
       subsumes, and --brotli is OptimizeHuffmanCountsForRlezop, which
       GetAdvancedLengths already races. Zero means "leave the mode's value".
       num is bounded by blocksplitter.c's NUM (9): it indexes fixed-size stack
       arrays there, so unlike krzymod's --bsr it cannot be raised freely. */
    struct Variant { unsigned seed, skipdynamic, num, greed, ranmod; float statweight; };
    static const Variant variants[] = {
      /* Ordered by measured worth, because --extreme=N takes the first N:
         skipdynamic and the seed are the two that were measured here, so they
         fill the first eight; the krzymod axes extend the table beyond that. */
      {0,   0, 0,   0, 0, 0.0f},   /* untouched baseline, always first */
      {0, 400, 0,   0, 0, 0.0f},
      {1,   0, 0,   0, 0, 0.0f},
      {0, 800, 0,   0, 0, 0.0f},
      {2,   0, 0,   0, 0, 0.0f},
      {1, 400, 0,   0, 0, 0.0f},
      {0, 200, 0,   0, 0, 0.0f},
      {3,   0, 0,   0, 0, 0.0f},
      {0,   0, 0,   0, 0, 0.25f},
      {2, 800, 0,   0, 0, 0.0f},
      {0,   0, 0,   0, 2, 0.0f},
      {4,   0, 0,   0, 0, 0.0f},
      {0,   0, 3,   0, 0, 0.0f},
      {1, 400, 0,   0, 0, 0.75f},
      {0,   0, 0, 100, 0, 0.0f},
      {5,   0, 5,   0, 4, 0.0f},
    };
    const unsigned nvar = (unsigned)(sizeof(variants) / sizeof(variants[0]));
    auto body = [&](unsigned k) {
      ZopfliOptions o = options;
      const Variant& v = variants[k % nvar];
      o.seed = v.seed + (k / nvar) * 977u;
      if (v.skipdynamic) o.skipdynamic = v.skipdynamic;
      if (v.num) o.num = v.num;
      if (v.greed) o.greed = v.greed;
      if (v.ranmod) o.ranmod = v.ranmod;
      if (v.statweight > 0.0f) o.statweight = v.statweight;
      o.multithreading = 0;  /* the race already uses the cores */
      unsigned char bp2 = 0;
      ZopfliDeflate(&o, 1, in, insize, &bp2, &outs[k], &sizes[k]);
    };
    for (unsigned k = 1; k < n; k++) pool.emplace_back(body, k);
    body(0);
    for (size_t k = 0; k < pool.size(); k++) pool[k].join();
    unsigned best = 0;
    for (unsigned k = 1; k < n; k++) {
      if (outs[k] && (!outs[best] || sizes[k] < sizes[best])) best = k;
    }
    for (unsigned k = 0; k < n; k++) {
      if (k != best) free(outs[k]);
    }
    *out = outs[best];
    *outsize = sizes[best];
    return 0;
  }
#endif

  unsigned char bp = 0;
  ZopfliDeflate(&options, 1, in, insize, &bp, out, outsize);
  return 0;
}

// Returns 32-bit integer value for RGBA color.
static unsigned ColorIndex(const unsigned char* color) {
  return color[0] + (color[1] << 8) + (color[2] << 16) + (color[3] << 24);
}

// Counts amount of colors in the image, up to 257. If transparent_counts_as_one
// is enabled, any color with alpha channel 0 is treated as a single color with
// index 0.
static void CountColors(std::unordered_set<unsigned>* unique, const unsigned char* image, unsigned w, unsigned h) {
  unique->reserve(512);
  unsigned prev = ColorIndex(image) + 1;
  for (size_t i = 0; i < w * h; i++) {
    unsigned index = ColorIndex(&image[i * 4]);
    if (image[i * 4 + 3] == 0) index = 0;
    if(prev != index) {
      unique->insert(index);
      prev = index;
      if (unique->size() > 256) break;
    }
  }
}

static unsigned FindUnusedColor(unsigned char* image, unsigned w, unsigned h) {
  std::set<unsigned> opaque;
  unsigned prev = 0xFFFFFFFF;
   for (size_t i = 0; i < w * h; i++) {
     if(image[i * 4 + 3] == 0) {continue;}
     unsigned index = ColorIndex(&image[i * 4]) & 0xFFFFFF;
     if(prev != index) {
       opaque.insert(index);
       prev = index;
     }
   }

   // Try greyscale colors first, might also be easier to compress
   for (unsigned i = 0; i <= 0xFFFFFF; i += 0x010101) {
     if (!opaque.count(i)) {
       return i;
     }
   }

   // Find first unused color
   unsigned expected = 0;
   for(unsigned p : opaque) {
     if (p != expected) {
       return expected;
     }
     expected++;
   }

   // only reachable if every possible color is used, forego key in that case
   return 0xFF000000;
}

// Remove RGB information from pixels with alpha=0
static void LossyOptimizeTransparent(lodepng::State* inputstate, unsigned char* image,
                                     unsigned w, unsigned h, int filter) {
  std::unordered_set<unsigned> count;  // Color count, up to 257.

  // If true, means palette is possible so avoid using different RGB values for
  // the transparent color.
  CountColors(&count, image, w, h);
  unsigned long colors = count.size();
  bool palette_possible = colors <= 256;
  if(12 + colors * 4 > w * h / 2) palette_possible = false;

  // First check if we want to preserve potential color-key background color,
  // or instead use the last encountered RGB value all the time to save bytes.
  bool key_possible = true;
  for (size_t i = 0; i < w * h; i++) {
    if (image[i * 4 + 3] > 0 && image[i * 4 + 3] < 255) {
      key_possible = false;
      break;
    }
  }

  unsigned unused_color = 0xFF000000;
  if (key_possible && (unused_color = FindUnusedColor(image, w, h)) != 0xFF000000) {
    unsigned char* uc = (unsigned char*)&unused_color;
    unsigned char r = uc[0];
    unsigned char g = uc[1];
    unsigned char b = uc[2];

    for (size_t i = 0; i < w * h; i++) {
      if (image[i * 4 + 3] == 0) {
        image[i * 4] = r;
        image[i * 4 + 1] = g;
        image[i * 4 + 2] = b;
      }
    }
  } else {
    int pre = 0, pgr = 0, pbl = 0;

    if (!filter || palette_possible){
      for (size_t i = 0; i < w * h; i++) {
        // if alpha is 0, alter the RGB values to 0.
        if (image[i * 4 + 3] == 0) {
          image[i * 4] = 0;
          image[i * 4 + 1] = 0;
          image[i * 4 + 2] = 0;
        }
      }
    }
    else if (filter == 1){
      for (size_t i = 0; i < ((w << 2) * h); i += (w << 2)) {
        for (size_t j = 3; j < (w << 2); j += 4) {
          // if alpha is 0, set the RGB values to those of the pixel on the
          // left.
          if (image[i + j] == 0) {
            image[i + j - 3] = pre;
            image[i + j - 2] = pgr;
            image[i + j - 1] = pbl;
          } else {
            // Use the last encountered RGB value.
            pre = image[i + j - 3];
            pgr = image[i + j - 2];
            pbl = image[i + j - 1];
          }
        }
        if (w > 1) {
          for (size_t j = ((w - 2) << 2) + 3; j + 1 > 0; j -= 4) {
            // if alpha is 0, set the RGB values to those of the pixel on the
            // right.
            if (image[i + j] == 0) {
              image[i + j - 3] = pre;
              image[i + j - 2] = pgr;
              image[i + j - 1] = pbl;
            } else {
              // Use the last encountered RGB value.
              pre = image[i + j - 3];
              pgr = image[i + j - 2];
              pbl = image[i + j - 1];
            }
          }
        }
        pre = pgr = pbl = 0;   // reset to zero at each new line
      }

    }
    else if (filter == 2){
      for (size_t j = 3; j < (w << 2); j += 4) {
        // if alpha is 0, set the RGB values to zero (black), first line only.
        if (image[j] == 0) {
          image[j - 3] = 0;
          image[j - 2] = 0;
          image[j - 1] = 0;
        }
      }
      if (h > 1) {
        for (size_t j = 3; j < (w << 2); j += 4) {
          for (size_t i = (w << 2); i < ((w << 2) * h); i += (w << 2)) {
            // if alpha is 0, set the RGB values to those of the upper pixel.
            if (image[i + j] == 0) {
              image[i + j - 3] = image[i + j - 3 - (w << 2)];
              image[i + j - 2] = image[i + j - 2 - (w << 2)];
              image[i + j - 1] = image[i + j - 1 - (w << 2)];
            }
          }
          for (size_t i = (w << 2) * (h - 2); i + (w << 2) > 0; i -= (w << 2)) {
            // if alpha is 0, set the RGB values to those of the lower pixel.
            if (image[i + j] == 0) {
              image[i + j - 3] = image[i + j - 3 + (w << 2)];
              image[i + j - 2] = image[i + j - 2 + (w << 2)];
              image[i + j - 1] = image[i + j - 1 + (w << 2)];
            }
          }
        }
      }
    }
    else if (filter == 3){
      for (size_t j = 3; j < (w << 2); j += 4) {
        // if alpha is 0, set the RGB values to the half of those of the pixel
        // on the left, first line only.
        if (image[j] == 0) {
          pre = pre >> 1;
          pgr = pgr >> 1;
          pbl = pbl >> 1;
          image[j - 3] = pre;
          image[j - 2] = pgr;
          image[j - 1] = pbl;
        } else {
          pre = image[j - 3];
          pgr = image[j - 2];
          pbl = image[j - 1];
        }
      }
      if (h > 1) {
        for (size_t i = (w << 2); i < ((w << 2) * h); i += (w << 2)) {
          pre = pgr = pbl = 0;   // reset to zero at each new line
          for (size_t j = 3; j < (w << 2); j += 4) {
            // if alpha is 0, set the RGB values to the half of the sum of the
            // pixel on the left and the upper pixel.
            if (image[i + j] == 0) {
              pre = (pre + (int)image[i + j - (3 + (w << 2))]) >> 1;
              pgr = (pgr + (int)image[i + j - (2 + (w << 2))]) >> 1;
              pbl = (pbl + (int)image[i + j - (1 + (w << 2))]) >> 1;
              image[i + j - 3] = pre;
              image[i + j - 2] = pgr;
              image[i + j - 1] = pbl;
            } else {
              pre = image[i + j - 3];
              pgr = image[i + j - 2];
              pbl = image[i + j - 1];
            }
          }
        }
      }
    }
    else if (filter == 4){
      for (size_t j = 3; j < (w << 2); j += 4) {  // First line (border effects)
        // if alpha is 0, alter the RGB value to a possibly more efficient one.
        if (image[j] == 0) {
          image[j - 3] = pre;
          image[j - 2] = pgr;
          image[j - 1] = pbl;
        } else {
          pre = image[j - 3];
          pgr = image[j - 2];
          pbl = image[j - 1];
        }
      }
      if (h > 1) {
        int a, b, c, pa, pb, pc, p;
        for (size_t i = (w << 2); i < ((w << 2) * h); i += (w << 2)) {
          pre = pgr = pbl = 0;   // reset to zero at each new line
          for (size_t j = 3; j < (w << 2); j += 4) {
            // if alpha is 0, set the RGB values to the Paeth predictor.
            if (image[i + j] == 0) {
              if (j != 3) {  // not in first column
                a = pre;
                b = (int)image[i + j - (3 + (w << 2))];
                c = (int)image[i + j - (7 + (w << 2))];
                p = b - c;
                pc = a - c;
                pa = abs(p);
                pb = abs(pc);
                pc = abs(p + pc);
                pre = (pa <= pb && pa <=pc) ? a : (pb <= pc) ? b : c;

                a = pgr;
                b = (int)image[i + j - (2 + (w << 2))];
                c = (int)image[i + j - (6 + (w << 2))];
                p = b - c;
                pc = a - c;
                pa = abs(p);
                pb = abs(pc);
                pc = abs(p + pc);
                pgr = (pa <= pb && pa <=pc) ? a : (pb <= pc) ? b : c;

                a = pbl;
                b = (int)image[i + j - (1 + (w << 2))];
                c = (int)image[i + j - (5 + (w << 2))];
                p = b - c;
                pc = a - c;
                pa = abs(p);
                pb = abs(pc);
                pc = abs(p + pc);
                pbl = (pa <= pb && pa <=pc) ? a : (pb <= pc) ? b : c;

                image[i + j - 3] = pre;
                image[i + j - 2] = pgr;
                image[i + j - 1] = pbl;
              } else {
                // first column, set the RGB values to those of the upper pixel.
                pre = (int)image[i + j - (3 + (w << 2))];
                pgr = (int)image[i + j - (2 + (w << 2))];
                pbl = (int)image[i + j - (1 + (w << 2))];
                image[i + j - 3] = pre;
                image[i + j - 2] = pgr;
                image[i + j - 1] = pbl;
              }
            } else {
              pre = image[i + j - 3];
              pgr = image[i + j - 2];
              pbl = image[i + j - 1];
            }
          }
        }
      }
    }
  }
}

/* Trial order. The four axes (order x priority x transparency x direction)
   give 135 distinct palettes with alpha and 45 without, and --pal_sort is a
   budget that truncates this list -- so the ORDER decides what a small
   budget buys. Enumerating axis-major spent the early budget on many
   variants of one order before trying a second one.

   This sequence is greedy-optimal on 40 indexed images: repeatedly take the
   configuration that most reduces the summed per-image best. Measured
   against axis-major on those images, a budget of 1 improves by 19631 bytes
   and a budget of 5 by 5932, and 5 entries land within 377 bytes (0.018%) of
   searching all of them. Configurations never observed to win are appended
   afterwards in the original order, so nothing becomes unreachable and a
   full budget still searches the identical set.

   Cost-aware: the greedy is run over every order EXCEPT 8 (the palette GA),
   which is a ~900-encode genetic search per trial rather than a palette
   construction like the others. Ranked purely on size it lands at position
   6 -- on diversity, not merit, since as a single pick it is one of the
   worst -- and a budget of 20 then cost 2.1x the time for 0.12%. It now
   sits at 133, so only a near-full budget pays for it. */
static const unsigned char kPaletteTrialOrder[135][4] = {
  {0,1,0,0}, {2,2,0,0}, {2,2,0,1}, {2,0,0,1}, {5,4,0,1},
  {0,2,0,0}, {3,1,0,0}, {0,4,0,0}, {2,0,0,0}, {0,0,0,1},
  {1,2,0,0}, {3,3,0,0}, {2,3,0,1}, {1,0,0,1}, {0,0,0,0},
  {0,0,1,0}, {0,0,1,1}, {0,1,0,1}, {0,2,0,1}, {0,2,1,0},
  {0,2,1,1}, {0,2,2,0}, {0,2,2,1}, {0,3,0,0}, {0,3,0,1},
  {0,3,1,0}, {0,3,1,1}, {0,3,2,0}, {0,3,2,1}, {0,4,0,1},
  {0,4,1,0}, {0,4,1,1}, {0,4,2,0}, {0,4,2,1}, {1,0,0,0},
  {1,0,1,0}, {1,0,1,1}, {1,0,2,0}, {1,0,2,1}, {1,1,0,0},
  {1,1,0,1}, {1,1,1,0}, {1,1,1,1}, {1,1,2,0}, {1,1,2,1},
  {1,2,0,1}, {1,2,1,0}, {1,2,1,1}, {1,2,2,0}, {1,2,2,1},
  {1,3,0,0}, {1,3,0,1}, {1,3,1,0}, {1,3,1,1}, {1,3,2,0},
  {1,3,2,1}, {1,4,0,0}, {1,4,0,1}, {1,4,1,0}, {1,4,1,1},
  {1,4,2,0}, {1,4,2,1}, {2,0,1,0}, {2,0,1,1}, {2,0,2,0},
  {2,0,2,1}, {2,1,0,0}, {2,1,0,1}, {2,1,1,0}, {2,1,1,1},
  {2,1,2,0}, {2,1,2,1}, {2,2,1,0}, {2,2,1,1}, {2,2,2,0},
  {2,2,2,1}, {2,3,0,0}, {2,3,1,0}, {2,3,1,1}, {2,3,2,0},
  {2,3,2,1}, {2,4,0,0}, {2,4,0,1}, {2,4,1,1}, {2,4,2,1},
  {3,0,0,0}, {3,0,0,1}, {3,0,1,0}, {3,0,1,1}, {3,0,2,0},
  {3,0,2,1}, {3,1,0,1}, {3,1,1,0}, {3,1,1,1}, {3,1,2,0},
  {3,1,2,1}, {3,2,0,0}, {3,2,0,1}, {3,2,1,0}, {3,2,1,1},
  {3,2,2,0}, {3,2,2,1}, {3,3,0,1}, {3,3,1,0}, {3,3,1,1},
  {3,3,2,0}, {3,3,2,1}, {3,4,0,0}, {3,4,0,1}, {3,4,1,0},
  {3,4,1,1}, {3,4,2,0}, {3,4,2,1}, {4,4,0,1}, {4,4,1,1},
  {5,4,1,1}, {6,4,0,1}, {6,4,1,1}, {7,4,0,1}, {7,4,1,1},
  {0,0,2,0}, {0,0,2,1}, {0,1,1,0}, {0,1,1,1}, {0,1,2,0},
  {0,1,2,1}, {2,4,1,0}, {2,4,2,0}, {4,4,2,1}, {5,4,2,1},
  {6,4,2,1}, {7,4,2,1}, {8,4,0,1}, {8,4,1,1}, {8,4,2,1},
};

unsigned ECTPaletteTrialCount(void) {
  return sizeof(kPaletteTrialOrder) / sizeof(kPaletteTrialOrder[0]);
}

void ECTPaletteTrial(unsigned i, int k[4]) {
  k[0] = kPaletteTrialOrder[i][0];
  k[1] = kPaletteTrialOrder[i][1];
  k[2] = kPaletteTrialOrder[i][2];
  k[3] = kPaletteTrialOrder[i][3];
}

/* --- APNG bridge ---------------------------------------------------------
   One frame of an animation, encoded as a standalone PNG whose IDAT payload
   the APNG system transplants into an fdAT chunk. The colour mode is pinned on
   both sides because IHDR/PLTE are shared by every frame, so none of the
   colour-mode candidates TryOptimize weighs apply here -- that choice is made
   once for the whole animation. Everything below it is the still-PNG path. */
unsigned ECTEncodeAPNGFrame(const unsigned char* raw, size_t rawsize, unsigned w, unsigned h,
                            const LodePNGColorMode* raw_mode, const LodePNGColorMode* png_mode,
                            const ECTFrameParams& p, int filter,
                            const unsigned char* predefined_filters,
                            std::vector<unsigned char>* out) {
  ZopfliPNGOptions png_options;
  png_options.Mode = p.Mode;
  png_options.multithreading = p.multithreading;
  png_options.quiet = p.quiet;
  png_options.iterations = p.iterations;
  png_options.stagnations = p.stagnations;
  png_options.ultra = p.ultra;
  png_options.threads = p.threads;
  png_options.extreme = p.extreme;

  lodepng::State state;
  state.encoder.zlibsettings.custom_deflate = CustomPNGDeflate;
  state.encoder.zlibsettings.custom_context = &png_options;
  state.encoder.clean_alpha = p.clean_alpha;
  state.encoder.quiet = p.quiet;
  state.encoder.threads = p.threads;
  state.encoder.ga.number_of_generations = UINT_MAX;
  if (p.stagnations > 0) state.encoder.ga.number_of_stagnations = p.stagnations;

  ZopfliOptions dummyoptions;
  ZopfliInitOptions(&dummyoptions, p.Mode, 0, 0, p.iterations, p.stagnations, p.ultra);
  /* Priced against 2 rows of committed output only where that pays. Scoring by
     deflate (brute force, strategy 5) is the expensive filter path; since the
     optipng level-3 change it is what the default path runs at every mode from
     3 up whenever optipng's filtered trial wins. At -8/-9 the context is worth
     0.27% for ~3% more time and stays on. At -3 it was costing 1.5s of a 7s
     run to find 917 bytes, so below -8 the row is scored alone. Strategies
     that never deflate a candidate are byte-identical either way. (The same
     gate was measured a strict no-op for the raced --allfilters trials, and
     APNG's raced -7 trial keeps its context below.) */
  /* The APNG ladder races brute force from -7, where its context is as free
     as in the --allfilters batch. */
  state.encoder.ctxrows = (p.Mode % 10000) >= 7 ? 2 : 0;
  state.encoder.filter_style = dummyoptions.filter_style;
  state.encoder.text_compression = 0;
  state.encoder.filter_strategy = (LodePNGFilterStrategy)filter;
  state.encoder.predefined_filters = predefined_filters;
  state.encoder.auto_convert = 0;
  state.div = p.Mode == 2 ? 6 : p.Mode < 8 ? 3 : 2;
  lodepng_color_mode_copy(&state.info_raw, raw_mode);
  lodepng_color_mode_copy(&state.info_png.color, png_mode);

  LodePNGPaletteSettings pal;
  pal.order = LPOS_NONE;
  pal.dedup = 0;
  out->clear();
  /* state.out_mode is only written by an auto_convert encode, and neither
     lodepng_state_init nor the destructor touches it -- so with the mode
     pinned it stays uninitialized and must not be cleaned up. */
  return lodepng::encode(*out, raw, rawsize, w, h, state, pal);
}

// Tries to optimize given a single PNG filter strategy.
// Returns 0 if ok, other value for error

static unsigned TryOptimize(unsigned char* image, size_t imagesize, unsigned w, unsigned h, bool bit16, const lodepng::State& inputstate,
                            const ZopfliPNGOptions* png_options, std::vector<unsigned char>* out, int best_filter, std::vector<unsigned char> filters, unsigned palette_filter) {
  lodepng::State state;
  state.encoder.zlibsettings.custom_deflate = CustomPNGDeflate;
  state.encoder.zlibsettings.custom_context = png_options;
  state.encoder.clean_alpha = png_options->lossy_transparent;
  state.encoder.quiet = png_options->quiet;
  state.encoder.threads = png_options->threads;
  /* The genetic filter finder stops when it stops improving (stagnations), not
     after a fixed number of generations, and its default cap is unbounded. It
     used to be capped by --iterations, which means zopfli iterations -- so
     asking for MORE deflate effort silently gave the GA LESS search:
     `--genetic --iterations=500` came out 70 bytes BIGGER than plain --genetic
     on a 23KB image, because 500 generations is fewer than the default run to
     500 stagnations. Use --stagnations to bound the GA. */
  state.encoder.ga.number_of_generations = UINT_MAX;
  if (png_options->stagnations > 0) state.encoder.ga.number_of_stagnations = png_options->stagnations;
  state.encoder.ga.scorer_variant = png_options->ga_scorer_variant;

  ZopfliOptions dummyoptions;
  ZopfliInitOptions(&dummyoptions, png_options->Mode, 0, 0, png_options->iterations, png_options->stagnations, png_options->ultra);
  /* See the note above: 2 rows only where scoring by deflate pays. Giving the
     raced --allfilters brute-force trial its context back was measured a strict
     no-op at -3 and -5 (byte-identical output), so the gate stays mode-only. */
  state.encoder.ctxrows = (png_options->Mode % 10000) >= 8 ? 2 : 0;
  state.encoder.filter_style = dummyoptions.filter_style;
  state.encoder.text_compression = 0;
  if (bit16) {
    state.info_raw.bitdepth = 16;
  }

  state.encoder.filter_strategy = (LodePNGFilterStrategy)best_filter;
  if (best_filter == 6)
  {
    state.encoder.predefined_filters = &filters[0];
    state.encoder.auto_convert = 0;
    lodepng_color_mode_copy(&state.info_png.color, &inputstate.info_png.color);
  } else if (best_filter == 14) {
    state.encoder.predefined_filters = &filters[0];
  }
  if (png_options->keep_color && best_filter != 6) {
    // APNG: fdAT frames are raw scanlines in the original color mode, so the
    // IHDR color type/bit depth and palette order must not change.
    state.encoder.auto_convert = 0;
    lodepng_color_mode_copy(&state.info_png.color, &inputstate.info_png.color);
  }
  if (png_options->keep_color) {
    state.info_png.interlace_method = inputstate.info_png.interlace_method;
  }

  LodePNGPaletteSettings p;
  p.order = LPOS_NONE;
  p.dedup = 0;
  state.div = png_options->Mode == 2 ? 6 : png_options->Mode < 8 ? 3 : 2;
  unsigned error = lodepng::encode(*out, image, imagesize, w, h, state, p);
  LodePNGColorMode ref_color;

  // No need for palette sort or compressing without palette when reusing color.
  if (best_filter == 6 || png_options->keep_color || error){
    return error;
  }
  lodepng_color_mode_init(&ref_color);
  lodepng_color_mode_copy(&ref_color, &state.out_mode);

  // Default path (no --pal_sort): for palette images with transparency, try one
  // extra encode with the transparent-first sorted palette; it frequently beats
  // the unsorted order (see the TODO below) at the cost of a single encode.
  if (!palette_filter && state.out_mode.colortype == LCT_PALETTE && state.out_mode.palettesize > 1
      && lodepng_has_palette_alpha(&state.out_mode)) {
    std::vector<unsigned char> out2;
    p.order = (LodePNGPaletteOrderStrategy)3;
    p.priority = (LodePNGPalettePriorityStrategy)0;
    p.trans = (LodePNGPaletteTransparencyStrategy)0;
    p.direction = (LodePNGPaletteDirectionStrategy)1;
    lodepng_color_mode_cleanup(&state.out_mode);
    lodepng::encode(out2, image, imagesize, w, h, state, p);
    if (out2.size() < out->size() && !state.note){
      out->swap(out2);
    }
  }

  // Try different ways to sort palette
  if (!error && state.out_mode.colortype == LCT_PALETTE && palette_filter && state.out_mode.palettesize > 1) {
    /* Trial-local palette-order dedup set; freed unconditionally at loop exit
       (the old file-static leaked on duplicate-detected or truncated loops and
       raced under concurrent --mt-file encodes). */
    p.dedup = lodepng_palette_dedup_new();
    std::vector<unsigned char> out2;
    unsigned tries = 0;
    const unsigned kPaletteStale = 15;
    unsigned stale = 0;

    for (unsigned t = 0; t < sizeof(kPaletteTrialOrder) / sizeof(kPaletteTrialOrder[0]); t++) {
      int k4 = kPaletteTrialOrder[t][0], k3 = kPaletteTrialOrder[t][1];
      int k2 = kPaletteTrialOrder[t][2], k1 = kPaletteTrialOrder[t][3];
      /* Orders 4+ rank every entry outright, so priority and direction cannot
         change the result; the table already holds only one of each. Without
         alpha the transparency strategy is equally inert. */
      if (k2 && !lodepng_can_have_alpha(&state.out_mode)) continue;

      p.order = (LodePNGPaletteOrderStrategy)k4;
      p.priority = (LodePNGPalettePriorityStrategy)k3;
      p.trans = (LodePNGPaletteTransparencyStrategy)k2;
      p.direction = (LodePNGPaletteDirectionStrategy)k1;

      lodepng_color_mode_cleanup(&state.out_mode);
      lodepng::encode(out2, image, imagesize, w, h, state, p);

      if (out2.size() < out->size() && !state.note){
        out->swap(out2);
        stale = 0;
      } else if (++stale >= kPaletteStale) {
        /* The trial order is front-loaded by measured worth, so the winner
           turns up early: over 37 indexed images its median position is 3 and
           it is never later than 11. Giving up after 15 consecutive trials
           that beat nothing halves the sweep at no cost on that corpus, and
           only bites at large --pal_sort (the default budget of 1 stops
           first). Sizes still vary between trials even when the best does not
           move, so a stricter "this axis is inert" test never fires. */
        out2.clear();
        break;
      }
      out2.clear();
      if (++tries == palette_filter) break;
    }
    lodepng_palette_dedup_free(p.dedup);
    p.dedup = 0;
  }

  // The palette bit depth is chosen as the theoretical minimum for the colour
  // count (1/2/4/8 bits) and never checked against a real encode. Sub-byte
  // packing saves raw bytes but destroys byte alignment, so the PNG filters
  // and LZ77 both work on interleaved samples -- for many images the 8-bit
  // form compresses better despite being 8x larger before deflate. Try it as
  // a competing candidate whenever the heuristic picked under 8 bits.
  if (!error && !png_options->keep_color && state.out_mode.colortype == LCT_PALETTE
      && state.out_mode.bitdepth < 8) {
    std::vector<unsigned char> out2;
    lodepng::State s8;
    lodepng_color_mode_copy(&s8.info_png.color, &ref_color);
    s8.info_png.color.bitdepth = 8;
    s8.encoder.auto_convert = 0;
    s8.encoder.filter_strategy = state.encoder.filter_strategy;
    s8.encoder.predefined_filters = state.encoder.predefined_filters;
    s8.encoder.zlibsettings = state.encoder.zlibsettings;
    /* Same scoring rules as the candidate it competes with, or the sub-byte
       vs 8-bit comparison is between inconsistently filtered encodes. */
    s8.encoder.ctxrows = state.encoder.ctxrows;
    s8.div = state.div;
    LodePNGPaletteSettings p8;
    p8.order = LPOS_NONE;
    if (!lodepng::encode(out2, image, imagesize, w, h, s8, p8)
        && !out2.empty() && out2.size() < out->size()) {
      out->swap(out2);
    }
  }

  // For very small output, also try without palette, it may be smaller thanks
  // to no palette storage overhead.
  unsigned long testboth = out->size();
  if (!error && testboth < 3800 && w * h < 100000 && state.out_mode.colortype == LCT_PALETTE) {
    LodePNGColorMode& color = ref_color;
    unsigned ux = color.palettesize;
    int wh_ok = (ux + 2) * 390 + 370;
    int size_ok = (ux + 2) * 40;

    if ((wh_ok > w*h || ux > 170)
        && (size_ok > testboth || ux > 180)
        && (size_ok / 2 > testboth || ux < 24)
        && (png_options->Mode > 2 || (testboth < 3400 && w*h < 20000 &&(size_ok * 7/ 20 > testboth || ux < 64))))
    {
      std::vector<unsigned char> out2;
      state.encoder.auto_convert = 0;
      bool grey = true;
      unsigned has_alpha = lodepng_has_palette_alpha(&color);
      for (size_t i = 0; i < color.palettesize; i++) {
        if (color.palette[i * 4] != color.palette[i * 4 + 2]
            || color.palette[i * 4 + 1] != color.palette[i * 4 + 2]) {
          grey = false;
          break;
        }
      }
      if (grey) {
        state.info_png.color.colortype = has_alpha ? LCT_GREY_ALPHA : LCT_GREY;
      } else{
        state.info_png.color.colortype = has_alpha ? LCT_RGBA : LCT_RGB;
      }
      error = lodepng::encode(out2, image, imagesize, w, h, state, p);
      if (out2.size() < out->size()){
        out->swap(out2);
      }

    }
  }

  if(!error){
    lodepng_color_mode_cleanup(&ref_color);
    lodepng_color_mode_cleanup(&state.out_mode);
  }
  return error;
}

// Returns true if the PNG stream contains a chunk of the given type.
static bool HasChunk(const std::vector<unsigned char>& png, const char* name) {
  if (png.size() < 8) return false;
  const unsigned char* chunk = png.data() + 8;
  const unsigned char* end = png.data() + png.size();
  while (chunk < end && end - chunk >= 8) {
    if (lodepng_chunk_type_equals(chunk, name)) return true;
    if (lodepng_chunk_type_equals(chunk, "IEND")) break;
    chunk = lodepng_chunk_next_const(chunk, end);
  }
  return false;
}

/* APNG detection. Any of the three animation chunks means the file carries
   frame data in the IHDR colour mode: fdAT frames are raw filtered scanlines
   in that mode, so converting colour type/bit depth/palette would corrupt
   them. Checking only acTL missed files whose acTL is absent or damaged but
   which still carry fcTL/fdAT (those decode as garbage once a repair tool or
   a lenient decoder reads the frames). */
static bool IsAPNG(const std::vector<unsigned char>& png) {
  return HasChunk(png, "acTL") || HasChunk(png, "fcTL") || HasChunk(png, "fdAT");
}

// ---- Embedded-stream recompression (iCCP / zTXt / iTXt / tEXt) ----

// Compress with zopfli and wrap in a zlib container (header + adler32).
static void ZopfliZlib(const ZopfliPNGOptions* png_options, const unsigned char* in, size_t insize, std::vector<unsigned char>& out) {
  unsigned char* deflated = 0;
  size_t deflatesize = 0;
  unsigned char bp = 0;
  ZopfliOptions options;
  ZopfliInitOptions(&options, png_options->Mode, 0, 0, png_options->iterations, png_options->stagnations, png_options->ultra);
  ZopfliDeflate(&options, 1, in, insize, &bp, &deflated, &deflatesize);

  out.clear();
  out.reserve(deflatesize + 6);
  unsigned CMFFLG = 256 * 120 + 64 * 3; /*CM 8, CINFO 7, FLEVEL 3, FDICT 0*/
  CMFFLG += 31 - CMFFLG % 31;
  out.push_back(CMFFLG >> 8);
  out.push_back(CMFFLG & 255);
  out.insert(out.end(), deflated, deflated + deflatesize);
  unsigned ADLER = adler32(1, in, (unsigned)insize);
  out.push_back((ADLER >> 24) & 255);
  out.push_back((ADLER >> 16) & 255);
  out.push_back((ADLER >> 8) & 255);
  out.push_back(ADLER & 255);
  free(deflated);
}

// Inflate a zlib stream, verifying the header and adler32 checksum.
// Returns 0 on success.
/* Ancillary chunks come from untrusted files, so cap the expansion: an iCCP
   that inflates to gigabytes would otherwise be decompressed in full just to
   decide whether it is worth recompressing. */
static const size_t kMaxChunkInflate = 64u << 20;

/* Reused per thread: --allfilters runs trials concurrently and each may
   recompress ancillary chunks. */
static struct libdeflate_compressor* GetLd12Compressor() {
  static thread_local struct libdeflate_compressor* c = nullptr;
  if (!c) c = libdeflate_alloc_compressor(12);
  return c;
}

static struct libdeflate_decompressor* GetChunkDecompressor() {
  static thread_local struct libdeflate_decompressor* d = nullptr;
  if (!d) {
    d = libdeflate_alloc_decompressor();
    if (!d) exit(1);
  }
  return d;
}

/* Streaming zlib inflate that stops as soon as the output would exceed the
   cap, so a hostile chunk cannot force a large allocation before we notice.
   (Inflating first and checking the size afterwards still let a 500KB iCCP
   drive peak RSS past 500MB.) */
static unsigned InflateZlib(const unsigned char* in, size_t insize, std::vector<unsigned char>& out) {
  if (insize < 6) return 1;
  if ((in[0] * 256 + in[1]) % 31 != 0) return 1;      /*FCHECK*/
  if ((in[0] & 15) != 8 || ((in[0] >> 4) & 15) > 7) return 1; /*CM/CINFO*/
  if ((in[1] >> 5) & 1) return 1;                     /*FDICT*/

  /* libdeflate is whole-buffer only, so the output size has to be guessed.
     Grow geometrically from a generous first guess (real ICC profiles and text
     chunks land on the first try) and stop at the cap, which keeps the
     decompression-bomb bound while being markedly faster than streaming. */
  size_t guess = insize * 8 + 4096;
  if (guess > kMaxChunkInflate) guess = kMaxChunkInflate;
  for (;;) {
    out.resize(guess);
    size_t actual = 0;
    enum libdeflate_result r = libdeflate_zlib_decompress(GetChunkDecompressor(), in, insize,
                                                          out.data(), guess, &actual);
    if (r == LIBDEFLATE_SUCCESS) {
      out.resize(actual);
      return 0;                 /* the zlib wrapper's adler32 is checked by libdeflate */
    }
    if (r != LIBDEFLATE_INSUFFICIENT_SPACE || guess >= kMaxChunkInflate) {
      out.clear();
      return 1;
    }
    guess = guess > kMaxChunkInflate / 4 ? kMaxChunkInflate : guess * 4;
  }
}

// Assemble a full chunk (length + type + data + CRC).
static void BuildChunk(std::vector<unsigned char>& chunk, const char* type, const std::vector<unsigned char>& data) {
  size_t len = data.size();
  chunk.clear();
  chunk.reserve(len + 12);
  chunk.push_back((len >> 24) & 255);
  chunk.push_back((len >> 16) & 255);
  chunk.push_back((len >> 8) & 255);
  chunk.push_back(len & 255);
  chunk.insert(chunk.end(), type, type + 4);
  chunk.insert(chunk.end(), data.begin(), data.end());
  unsigned c = libdeflate_crc32(0, &chunk[4], len + 4);
  chunk.push_back((c >> 24) & 255);
  chunk.push_back((c >> 16) & 255);
  chunk.push_back((c >> 8) & 255);
  chunk.push_back(c & 255);
}

/* Final-stream race, OFF by default: ECT_LDMAX=4 races libdeflate-12 against
   the winning candidate's IDAT at modes 2..ECT_LDMAX, keeping the smaller.
   Worth 0.37-0.40% there -- but roughly doubling those modes' time, because
   the cost IS the level-12 compression: at the default modes there is about
   one encode per image, so the old per-trial placement was never the expense,
   and the fast modes stay fast by defaulting this off. This single choke point
   replaces the RaceLibdeflateLow that used to run inside the deflate callback;
   it needs no plumbing and races the --allfilters winner too. At -5 and up
   zopfli wins outright (measured: libdeflate never beats it below level 10).
   Interlaced files are left alone, and any parse or inflate surprise leaves
   the input untouched. */
static void RaceFinalIDAT(std::vector<unsigned char>& png, unsigned Mode) {
  unsigned m = Mode % 10000;
  static int ldmax = -2;
  if (ldmax == -2) { const char* e = getenv("ECT_LDMAX"); ldmax = e ? atoi(e) : 0; }
  if ((int)m < 2 || (int)m > ldmax) return;
  if (png.size() < 45 || memcmp(&png[0], "\x89PNG\r\n\x1a\n", 8)) return;

  size_t pos = 8;
  unsigned w = 0, h = 0, bd = 0, ct = 0, interlace = 1;
  std::vector<unsigned char> idat;
  size_t first_idat = 0, idat_payload = 0;
  while (pos + 12 <= png.size()) {
    unsigned len = ((unsigned)png[pos] << 24) | ((unsigned)png[pos+1] << 16) | ((unsigned)png[pos+2] << 8) | png[pos+3];
    if (pos + 12 + (size_t)len > png.size()) return;
    const unsigned char* type = &png[pos + 4];
    if (!memcmp(type, "IHDR", 4) && len >= 13) {
      const unsigned char* d = &png[pos + 8];
      w = ((unsigned)d[0] << 24) | ((unsigned)d[1] << 16) | ((unsigned)d[2] << 8) | d[3];
      h = ((unsigned)d[4] << 24) | ((unsigned)d[5] << 16) | ((unsigned)d[6] << 8) | d[7];
      bd = d[8]; ct = d[9]; interlace = d[12];
    } else if (!memcmp(type, "IDAT", 4)) {
      if (!first_idat) first_idat = pos;
      idat.insert(idat.end(), png.begin() + pos + 8, png.begin() + pos + 8 + len);
      idat_payload += len;
    }
    pos += 12 + (size_t)len;
  }
  if (!first_idat || interlace || !w || !h) return;

  unsigned channels = ct == 2 ? 3 : ct == 4 ? 2 : ct == 6 ? 4 : 1;
  size_t rowbits = (size_t)w * channels * bd;
  size_t rawsize = (size_t)h * (1 + (rowbits + 7) / 8);

  std::vector<unsigned char> raw(rawsize);
  size_t got = 0;
  if (libdeflate_zlib_decompress(GetChunkDecompressor(), &idat[0], idat.size(), &raw[0], rawsize, &got)
      != LIBDEFLATE_SUCCESS || got != rawsize) return;

  struct libdeflate_compressor* c = GetLd12Compressor();
  if (!c) return;
  size_t bound = libdeflate_zlib_compress_bound(c, rawsize);
  std::vector<unsigned char> packed(bound);
  size_t n = libdeflate_zlib_compress(c, &raw[0], rawsize, &packed[0], packed.size());
  if (!n || n >= idat_payload) return;

  /* Rebuild with a single IDAT at the position of the first: everything else
     is carried over untouched. */
  std::vector<unsigned char> out;
  out.reserve(png.size() - idat_payload + n + 12);
  out.insert(out.end(), png.begin(), png.begin() + first_idat);
  packed.resize(n);
  std::vector<unsigned char> chunk;
  BuildChunk(chunk, "IDAT", packed);
  out.insert(out.end(), chunk.begin(), chunk.end());
  pos = first_idat;
  while (pos + 12 <= png.size()) {
    unsigned len = ((unsigned)png[pos] << 24) | ((unsigned)png[pos+1] << 16) | ((unsigned)png[pos+2] << 8) | png[pos+3];
    if (memcmp(&png[pos + 4], "IDAT", 4)) out.insert(out.end(), png.begin() + pos, png.begin() + pos + 12 + (size_t)len);
    pos += 12 + (size_t)len;
  }
  png.swap(out);
}

// Recompress the zlib stream at data[zlib_off..datasize) of a chunk. The bytes
// before zlib_off (keyword etc.) are kept as-is. Replaces the chunk only if the
// recompressed version round-trips exactly and the chunk gets smaller.
static void RecompressChunkTail(std::vector<unsigned char>& chunk, const char* type, const unsigned char* data, size_t datasize, size_t zlib_off, const ZopfliPNGOptions* png_options) {
  std::vector<unsigned char> raw;
  if (InflateZlib(data + zlib_off, datasize - zlib_off, raw)) return;
  std::vector<unsigned char> newzlib;
  ZopfliZlib(png_options, raw.empty() ? (const unsigned char*)"" : &raw[0], raw.size(), newzlib);
  if (newzlib.size() >= datasize - zlib_off) return;
  // Round-trip verification: the new stream must decompress to the same bytes.
  std::vector<unsigned char> check;
  if (InflateZlib(&newzlib[0], newzlib.size(), check) || check != raw) return;
  std::vector<unsigned char> newdata(data, data + zlib_off);
  newdata.insert(newdata.end(), newzlib.begin(), newzlib.end());
  BuildChunk(chunk, type, newdata);
}

// ---- eXIf orientation ---------------------------------------------------
//
// EXIF Orientation says "the stored pixels are rotated; turn them before
// showing them". Support for acting on that in PNG is patchy in a way it is
// not for JPEG, so a file can look right in one viewer and sideways in
// another. --autorotate settles it: the pixels are turned once, the tag is set
// to 1, and every viewer agrees afterwards.
//
// It is not only a correctness fix. PNG filters predict along a scanline and
// from the row above, so turning an image changes which direction the
// predictor runs relative to the content, and the same picture can compress
// differently either way. The rotation happens up front and the ordinary
// optimizer runs on the result, so whatever that is worth is picked up.

/* A cheap compressor for the rewrite: the real optimizer runs over the result
   immediately afterwards, so nothing here needs to be small. */
static unsigned FastDeflate(unsigned char** out, size_t* outsize, const unsigned char* in,
                            size_t insize, const LodePNGCompressSettings* settings) {
  struct libdeflate_compressor* c = libdeflate_alloc_compressor(6);
  if (!c) return 83;
  size_t bound = libdeflate_deflate_compress_bound(c, insize);
  unsigned char* buf = (unsigned char*)malloc(bound);
  if (!buf) { libdeflate_free_compressor(c); return 83; }
  size_t n = libdeflate_deflate_compress(c, in, insize, buf, bound);
  libdeflate_free_compressor(c);
  if (!n) { free(buf); return 83; }
  *out = buf;
  *outsize = n;
  return 0;
}

/* Finds the Orientation tag in an eXIf payload. Returns 0 if it is not there
   or the payload does not parse; otherwise the value, with *value_off set to
   where the two bytes holding it live so they can be reset to 1. */
static unsigned ExifOrientation(const unsigned char* p, size_t n, size_t* value_off) {
  if (n < 8) return 0;
  bool be;
  if (!memcmp(p, "II", 2)) be = false;
  else if (!memcmp(p, "MM", 2)) be = true;
  else return 0;
  #define RD16(q) (be ? (((unsigned)(q)[0] << 8) | (q)[1]) : (((unsigned)(q)[1] << 8) | (q)[0]))
  #define RD32(q) (be ? (((unsigned)(q)[0] << 24) | ((unsigned)(q)[1] << 16) | ((unsigned)(q)[2] << 8) | (q)[3]) \
                      : (((unsigned)(q)[3] << 24) | ((unsigned)(q)[2] << 16) | ((unsigned)(q)[1] << 8) | (q)[0]))
  if (RD16(p + 2) != 42) return 0;
  size_t ifd = RD32(p + 4);
  if (ifd + 2 > n) return 0;
  unsigned count = RD16(p + ifd);
  if (count > (n - ifd - 2) / 12) return 0;
  for (unsigned i = 0; i < count; i++) {
    const unsigned char* e = p + ifd + 2 + (size_t)i * 12;
    if (RD16(e) != 0x0112) continue;
    if (RD16(e + 2) != 3) return 0;          /* must be SHORT */
    if (RD32(e + 4) != 1) return 0;          /* exactly one of them */
    unsigned v = RD16(e + 8);                /* count 1 SHORT is stored inline */
    if (v < 1 || v > 8) return 0;
    *value_off = (size_t)(e + 8 - p);
    return v;
  }
  #undef RD16
  #undef RD32
  return 0;
}

/* Writes an inline SHORT value into a TIFF payload in whichever byte order the
   payload declares. The one writer for every place that sets Orientation. */
static void WriteExifValue(std::vector<unsigned char>& d, size_t off, unsigned v) {
  d[off] = 0;
  d[off + 1] = 0;
  if (!memcmp(&d[0], "II", 2)) d[off] = (unsigned char)v;
  else d[off + 1] = (unsigned char)v;
}

/* A minimal little-endian TIFF carrying nothing but Orientation. */
static void BuildMinimalExif(std::vector<unsigned char>& ex, unsigned tag) {
  static const unsigned char kTiff[] = {
    'I','I', 42,0, 8,0,0,0, 1,0, 0x12,0x01, 3,0, 1,0,0,0, 0,0, 0,0, 0,0,0,0
  };
  std::vector<unsigned char> exdata(kTiff, kTiff + sizeof(kTiff));
  exdata[18] = (unsigned char)tag;
  BuildChunk(ex, "eXIf", exdata);
}

/* The eight EXIF orientations as a source-pixel lookup. `swap` means the
   output is the input transposed, so the dimensions exchange. */
static void OrientMap(unsigned o, bool* swap, bool* flip_x, bool* flip_y) {
  /* 1 none, 2 mirror, 3 half turn, 4 flip, 5 transpose, 6 quarter turn CW,
     7 transverse, 8 quarter turn CCW. */
  static const bool kSwap[9]  = {0,0,0,0,0,1,1,1,1};
  static const bool kFlipX[9] = {0,0,1,1,0,0,0,1,1};
  static const bool kFlipY[9] = {0,0,0,1,1,0,1,1,0};
  *swap = kSwap[o];
  *flip_x = kFlipX[o];
  *flip_y = kFlipY[o];
}

/* The transform that undoes each orientation. Storing the image turned by t
   and tagging it inv(t) makes a viewer turn it back, so what it displays is
   what it displayed before. The reflections are their own inverse; the two
   quarter turns are each other's. */
static unsigned OrientInverse(unsigned t) {
  static const unsigned kInv[9] = {1, 1, 2, 3, 4, 5, 8, 7, 6};
  return t < 9 ? kInv[t] : 1;
}

/* a after b, in OrientPixels' semantics: OrientCompose(a, b) is the single
   orientation whose transform equals applying b first and then a. Derived by
   simulating OrientPixels on an asymmetric grid and verified to satisfy the
   group axioms and to agree with the inverse table above. */
static unsigned OrientCompose(unsigned a, unsigned b) {
  static const unsigned char kC[8][8] = {
    {1, 2, 3, 4, 5, 6, 7, 8},
    {2, 1, 4, 3, 6, 5, 8, 7},
    {3, 4, 1, 2, 7, 8, 5, 6},
    {4, 3, 2, 1, 8, 7, 6, 5},
    {5, 8, 7, 6, 1, 4, 3, 2},
    {6, 7, 8, 5, 2, 3, 4, 1},
    {7, 6, 5, 8, 3, 2, 1, 4},
    {8, 5, 6, 7, 4, 1, 2, 3},
  };
  return (a - 1 < 8 && b - 1 < 8) ? kC[a - 1][b - 1] : 1;
}

/* Applies orientation transform `t` to an RGBA buffer. */
static void OrientPixels(const unsigned char* in, unsigned w, unsigned h, unsigned pb, unsigned t,
                         std::vector<unsigned char>* out, unsigned* out_w, unsigned* out_h) {
  bool swap, flip_x, flip_y;
  OrientMap(t, &swap, &flip_x, &flip_y);
  unsigned nw = swap ? h : w, nh = swap ? w : h;
  out->resize((size_t)nw * nh * pb);
  for (unsigned y = 0; y < nh; y++) {
    for (unsigned x = 0; x < nw; x++) {
      unsigned sx = swap ? y : x, sy = swap ? x : y;
      if (flip_x) sx = w - 1 - sx;
      if (flip_y) sy = h - 1 - sy;
      memcpy(&(*out)[((size_t)y * nw + x) * pb], in + ((size_t)sy * w + sx) * pb, pb);
    }
  }
  *out_w = nw;
  *out_h = nh;
}

/* Ranks orientations without encoding them: the classic minimum-sum-of-
   absolute-differences filter and a fast deflate, which is enough to order
   them but not to pick between the close ones -- on a sample it found the
   smallest outright only 2 times in 8. So it is used to shortlist, and the
   caller encodes the shortlist for real. */
/* One copy of the per-byte filter math; the scorer and the applier in
   OrientProxy both call it, so they cannot drift apart. */
static inline unsigned char OrientFilterByte(unsigned char type, unsigned char x,
                                             unsigned a, unsigned b, unsigned c) {
  switch (type) {
    case 1: return (unsigned char)(x - a);
    case 2: return (unsigned char)(x - b);
    case 3: return (unsigned char)(x - ((a + b) >> 1));
    case 4: {
      int q = (int)a + (int)b - (int)c;
      int pa = q > (int)a ? q - (int)a : (int)a - q;
      int pb2 = q > (int)b ? q - (int)b : (int)b - q;
      int pc = q > (int)c ? q - (int)c : (int)c - q;
      return (unsigned char)(x - ((pa <= pb2 && pa <= pc) ? a : (pb2 <= pc ? b : c)));
    }
    default: return x;
  }
}

/* Scratch reused across the eight orientations of one image: a level-9
   compressor is not cheap to build, and the buffer capacities only depend on
   the pixel count, which orientation cannot change. */
struct OrientScratch {
  struct libdeflate_compressor* c;
  std::vector<unsigned char> filtered;
  std::vector<unsigned char> packed;
  OrientScratch() : c(libdeflate_alloc_compressor(9)) {}
  ~OrientScratch() { if (c) libdeflate_free_compressor(c); }
};

static size_t OrientProxy(const unsigned char* p, unsigned w, unsigned h, unsigned pb,
                          OrientScratch& sc) {
  size_t linebytes = (size_t)w * pb;
  std::vector<unsigned char>& filtered = sc.filtered;
  filtered.resize((linebytes + 1) * h);
  const unsigned char* prev = 0;
  for (unsigned r = 0; r < h; r++) {
    const unsigned char* line = p + (size_t)r * linebytes;
    unsigned char* out = &filtered[(linebytes + 1) * r];
    unsigned char best = 0;
    unsigned long long bestsum = ~0ull;
    for (unsigned char type = 0; type < 5; type++) {
      unsigned long long sum = 0;
      for (size_t k = 0; k < linebytes && sum < bestsum; k++) {
        unsigned a = k >= pb ? line[k - pb] : 0;
        unsigned b = prev ? prev[k] : 0;
        unsigned c = (prev && k >= pb) ? prev[k - pb] : 0;
        unsigned char u = OrientFilterByte(type, line[k], a, b, c);
        sum += u < 128 ? u : 256u - u;
      }
      if (sum < bestsum) { bestsum = sum; best = type; }
    }
    out[0] = best;
    for (size_t k = 0; k < linebytes; k++) {
      unsigned a = k >= pb ? line[k - pb] : 0;
      unsigned b = prev ? prev[k] : 0;
      unsigned c = (prev && k >= pb) ? prev[k - pb] : 0;
      out[1 + k] = OrientFilterByte(best, line[k], a, b, c);
    }
    prev = line;
  }
  if (!sc.c) return filtered.size();
  size_t bound = libdeflate_deflate_compress_bound(sc.c, filtered.size());
  if (sc.packed.size() < bound) sc.packed.resize(bound);
  size_t n = libdeflate_deflate_compress(sc.c, &filtered[0], filtered.size(), &sc.packed[0], sc.packed.size());
  return n ? n : filtered.size();
}

/* Everything the orientation trials share, decoded and scanned once: the
   raw file, its chunk list, the pixels, and where (and whether) an eXIf
   Orientation can be written. One image is decoded once however many
   candidates are tried, where the first version of this feature re-loaded and
   re-decoded the input for every one. */
struct PNGOrientCtx {
  std::vector<unsigned char> png;
  std::vector<std::string> names[3];
  std::vector<std::vector<unsigned char> > chunks[3];
  unsigned w, h, bd, pb;
  unsigned char* img;
  unsigned existing;
  bool have_exif;
  int exif_loc;
  size_t exif_idx, value_off;
  PNGOrientCtx() : img(0) {}
  ~PNGOrientCtx() { free(img); }
};

void PNGOrientClose(PNGOrientCtx* ctx) { delete ctx; }

PNGOrientCtx* PNGOrientOpen(const char* Infile, unsigned* order) {
  PNGOrientCtx* ctx = new PNGOrientCtx();
  if (lodepng::load_file(ctx->png, Infile)) { delete ctx; return 0; }
  if (lodepng::getChunks(ctx->names, ctx->chunks, ctx->png)) { delete ctx; return 0; }

  /* Animated PNGs reorient frame by frame or not at all; acTL rides ahead of
     the image, so the chunk list already answers this. */
  for (int loc = 0; loc < 3; loc++) {
    for (size_t i = 0; i < ctx->chunks[loc].size(); i++) {
      std::vector<unsigned char>& c = ctx->chunks[loc][i];
      if (c.size() >= 12 && lodepng_chunk_type_equals(&c[0], "acTL")) { delete ctx; return 0; }
    }
  }

  lodepng::State inspect;
  if (lodepng_inspect(&ctx->w, &ctx->h, &inspect, &ctx->png[0], ctx->png.size())) { delete ctx; return 0; }
  ctx->bd = inspect.info_png.color.bitdepth == 16 ? 16 : 8;
  ctx->pb = ctx->bd == 16 ? 8 : 4;

  size_t imgsize = 0;
  unsigned gw, gh;
  if (lodepng::decode(&ctx->img, imgsize, gw, gh, &ctx->png[0], ctx->png.size(), LCT_RGBA, ctx->bd)) {
    delete ctx; return 0;
  }

  /* Where the tag will go. A file whose eXIf exists but holds no writable
     Orientation entry cannot take a non-identity tag without rewriting its
     TIFF directory, and a second eXIf chunk is invalid PNG; PNGWriteOriented
     refuses those candidates using what is recorded here. */
  ctx->existing = 1;
  ctx->have_exif = false;
  ctx->exif_loc = -1;
  ctx->exif_idx = 0;
  ctx->value_off = 0;
  for (int loc = 0; loc < 3 && ctx->exif_loc < 0; loc++) {
    for (size_t i = 0; i < ctx->chunks[loc].size(); i++) {
      std::vector<unsigned char>& c = ctx->chunks[loc][i];
      if (c.size() < 12 || !lodepng_chunk_type_equals(&c[0], "eXIf")) continue;
      ctx->have_exif = true;
      size_t off;
      unsigned v = ExifOrientation(&c[8], c.size() - 12, &off);
      if (v) { ctx->existing = v; ctx->exif_loc = loc; ctx->exif_idx = (size_t)i; ctx->value_off = off; break; }
    }
  }

  /* Rank the eight ways up, cheapest-looking first. */
  size_t score[9];
  std::vector<unsigned char> buf;
  OrientScratch sc;
  for (unsigned t = 1; t <= 8; t++) {
    unsigned nw, nh;
    OrientPixels(ctx->img, ctx->w, ctx->h, ctx->pb, t, &buf, &nw, &nh);
    score[t] = OrientProxy(&buf[0], nw, nh, ctx->pb, sc);
  }
  for (unsigned i = 0; i < 8; i++) order[i] = i + 1;
  for (unsigned i = 1; i < 8; i++) {
    for (unsigned j = i; j && score[order[j]] < score[order[j - 1]]; j--) {
      unsigned tmp = order[j]; order[j] = order[j - 1]; order[j - 1] = tmp;
    }
  }
  return ctx;
}

/* Writes the context's image turned by transform `t`, tagged so it still
   displays the same way. The caller keeps whichever candidate came out
   smallest after the ordinary optimizer has run over each. */
int PNGWriteOriented(PNGOrientCtx* ctx, const char* Outfile, unsigned t, unsigned* final_tag) {
  unsigned tag = OrientCompose(ctx->existing, OrientInverse(t));
  if (ctx->have_exif && ctx->exif_loc < 0 && tag != 1) return 1;
  if (final_tag) *final_tag = tag;

  std::vector<unsigned char> out;
  unsigned nw, nh;
  OrientPixels(ctx->img, ctx->w, ctx->h, ctx->pb, t, &out, &nw, &nh);

  lodepng::State st;
  st.encoder.zlibsettings.custom_deflate = FastDeflate;
  st.encoder.auto_convert = 1;
  st.encoder.quiet = 1;
  st.info_raw.bitdepth = ctx->bd;
  st.div = 3;
  LodePNGPaletteSettings pal;
  pal.order = LPOS_NONE;
  pal.dedup = 0;
  lodepng_color_mode_init(&st.out_mode);
  std::vector<unsigned char> result;
  unsigned error = lodepng::encode(result, out.empty() ? (const unsigned char*)"" : &out[0], out.size(), nw, nh, st, pal);
  lodepng_color_mode_cleanup(&st.out_mode);
  if (error) return -1;

  /* The trials mutate the metadata (the tag, and pHYs under a quarter turn),
     so each works on its own copy of the shared chunk list. */
  std::vector<std::vector<unsigned char> > chunks[3];
  for (int loc = 0; loc < 3; loc++) chunks[loc] = ctx->chunks[loc];

  if (ctx->exif_loc >= 0) {
    std::vector<unsigned char>& ex = chunks[ctx->exif_loc][ctx->exif_idx];
    std::vector<unsigned char> exdata(ex.begin() + 8, ex.end() - 4);
    WriteExifValue(exdata, ctx->value_off, tag);
    BuildChunk(ex, "eXIf", exdata);
  } else if (tag != 1) {
    std::vector<unsigned char> ex;
    BuildMinimalExif(ex, tag);
    chunks[0].push_back(ex);
  }

  bool swap, flip_x, flip_y;
  OrientMap(t, &swap, &flip_x, &flip_y);
  /* A quarter turn exchanges the physical axes along with the pixels. */
  if (swap) {
    for (int loc = 0; loc < 3; loc++) {
      for (size_t i = 0; i < chunks[loc].size(); i++) {
        std::vector<unsigned char>& c = chunks[loc][i];
        if (c.size() != 21 || !lodepng_chunk_type_equals(&c[0], "pHYs")) continue;
        std::vector<unsigned char> d(c.begin() + 8, c.end() - 4);
        for (int k = 0; k < 4; k++) std::swap(d[k], d[k + 4]);
        BuildChunk(c, "pHYs", d);
      }
    }
  }

  lodepng::insertChunks(result, chunks);
  return lodepng::save_file(result, Outfile) ? -1 : 0;
}

/* Puts an already-composed eXIf orientation tag on a file that has been
   written, adding a minimal chunk carrying nothing else if there is none. -strip removes
   the eXIf chunk along with the rest of the metadata, and the tag is not
   metadata here -- it is what makes the stored pixels mean the right picture --
   so it is put back afterwards, alone. */
int PNGSetOrientation(const char* Infile, unsigned tag) {
  if (tag == 1) return 1;
  std::vector<unsigned char> png;
  if (lodepng::load_file(png, Infile)) return -1;
  std::vector<std::string> names[3];
  std::vector<std::vector<unsigned char> > chunks[3];
  if (lodepng::getChunks(names, chunks, png)) return -1;

  for (int loc = 0; loc < 3; loc++) {
    for (size_t i = 0; i < chunks[loc].size(); i++) {
      std::vector<unsigned char>& c = chunks[loc][i];
      if (c.size() < 12 || !lodepng_chunk_type_equals(&c[0], "eXIf")) continue;
      size_t off;
      if (!ExifOrientation(&c[8], c.size() - 12, &off)) continue;
      std::vector<unsigned char> d(c.begin() + 8, c.end() - 4);
      WriteExifValue(d, off, tag);
      BuildChunk(c, "eXIf", d);
      lodepng::insertChunks(png, chunks);
      return lodepng::save_file(png, Infile) ? -1 : 0;
    }
  }
  std::vector<unsigned char> ex;
  BuildMinimalExif(ex, tag);
  /* Straight after IHDR; eXIf has no ordering constraint beyond the image. */
  size_t at = 8;
  if (at + 8 <= png.size()) at += 12 + lodepng_chunk_length(&png[at]);
  png.insert(png.begin() + at, ex.begin(), ex.end());
  return lodepng::save_file(png, Infile) ? -1 : 0;
}


/* Rewrites the file with its pixels turned to match the eXIf orientation and
   the tag reset to 1. Returns 0 if it rotated, 1 if there was nothing to do,
   -1 on error. The ordinary optimizer runs afterwards, so this only has to be
   correct, not small. */
int PNGAutorotate(const char* Infile) {
  std::vector<unsigned char> png;
  if (lodepng::load_file(png, Infile)) return -1;

  std::vector<std::string> names[3];
  std::vector<std::vector<unsigned char> > chunks[3];
  if (lodepng::getChunks(names, chunks, png)) return -1;

  unsigned orient = 0;
  int exif_loc = -1;
  size_t exif_idx = 0, value_off = 0;
  for (int loc = 0; loc < 3 && !orient; loc++) {
    for (size_t i = 0; i < chunks[loc].size(); i++) {
      std::vector<unsigned char>& c = chunks[loc][i];
      if (c.size() < 12 || !lodepng_chunk_type_equals(&c[0], "eXIf")) continue;
      orient = ExifOrientation(&c[8], c.size() - 12, &value_off);
      if (orient) { exif_loc = loc; exif_idx = i; break; }
    }
  }
  if (orient <= 1) return 1;

  bool swap, flip_x, flip_y;
  OrientMap(orient, &swap, &flip_x, &flip_y);

  unsigned w, h;
  lodepng::State inspect;
  if (lodepng_inspect(&w, &h, &inspect, &png[0], png.size())) return -1;
  unsigned bd = inspect.info_png.color.bitdepth == 16 ? 16 : 8;
  unsigned pb = bd == 16 ? 8 : 4;

  unsigned char* img = 0;
  size_t imgsize = 0;
  unsigned gw, gh;
  if (lodepng::decode(&img, imgsize, gw, gh, &png[0], png.size(), LCT_RGBA, bd)) { free(img); return -1; }

  unsigned nw = swap ? h : w, nh = swap ? w : h;
  std::vector<unsigned char> out((size_t)nw * nh * pb);
  for (unsigned y = 0; y < nh; y++) {
    for (unsigned x = 0; x < nw; x++) {
      unsigned sx = swap ? y : x, sy = swap ? x : y;
      if (flip_x) sx = w - 1 - sx;
      if (flip_y) sy = h - 1 - sy;
      memcpy(&out[((size_t)y * nw + x) * pb], img + ((size_t)sy * w + sx) * pb, pb);
    }
  }
  free(img);

  lodepng::State st;
  st.encoder.zlibsettings.custom_deflate = FastDeflate;
  st.encoder.auto_convert = 1;
  st.encoder.quiet = 1;
  st.info_raw.bitdepth = bd;
  st.div = 3;
  LodePNGPaletteSettings pal;
  pal.order = LPOS_NONE;
  pal.dedup = 0;
  lodepng_color_mode_init(&st.out_mode);
  std::vector<unsigned char> result;
  unsigned error = lodepng::encode(result, &out[0], out.size(), nw, nh, st, pal);
  lodepng_color_mode_cleanup(&st.out_mode);
  if (error) return -1;

  /* The tag has been honoured, so it must not be honoured twice. */
  std::vector<unsigned char>& ex = chunks[exif_loc][exif_idx];
  std::vector<unsigned char> exdata(ex.begin() + 8, ex.end() - 4);
  WriteExifValue(exdata, value_off, 1);
  BuildChunk(ex, "eXIf", exdata);

  /* A quarter turn exchanges the physical axes along with the pixels. */
  if (swap) {
    for (int loc = 0; loc < 3; loc++) {
      for (size_t i = 0; i < chunks[loc].size(); i++) {
        std::vector<unsigned char>& c = chunks[loc][i];
        if (c.size() != 21 || !lodepng_chunk_type_equals(&c[0], "pHYs")) continue;
        std::vector<unsigned char> d(c.begin() + 8, c.end() - 4);
        for (int k = 0; k < 4; k++) std::swap(d[k], d[k + 4]);
        BuildChunk(c, "pHYs", d);
      }
    }
  }

  lodepng::insertChunks(result, chunks);
  std::string tmpname = std::string(Infile) + ".tmp";
  if (lodepng::save_file(result, tmpname.c_str()) != 0) {
    remove(tmpname.c_str());
    return -1;
  }
  if (RenameAndReplace(tmpname.c_str(), Infile)) {
    remove(tmpname.c_str());
    return -1;
  }
  return 0;
}

// ---- iCCP -> sRGB ------------------------------------------------------
//
// An embedded ICC profile that IS sRGB says nothing the one-byte sRGB chunk
// does not, and costs a few hundred bytes to say it. Substituting is only safe
// if the profile really is sRGB, and "named sRGB" is not good enough: the
// system ITU-709 profile carries byte-identical colorants and white point to
// sRGB and differs only in its transfer function, so anything that stops at
// the primaries would silently regrade every such image.
//
// So the profile is checked for what it does, not what it is called: RGB data
// in an XYZ connection space, the three colorants matching sRGB's D50-adapted
// primaries, and all three tone curves tracking the sRGB transfer function
// across their whole range. Profiles that merely approximate sRGB -- a plain
// gamma 2.2 curve, say, which departs by more than the tolerance in the
// shadows -- fail the check and are left alone.
//
// The white point is deliberately not checked: v2 profiles in the wild store
// D65 there (the system sRGB profile does) and v4 ones store D50, and both are
// sRGB. The colorants are what pin the primaries down.

static unsigned ICCRead32(const unsigned char* p) {
  return ((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) | ((unsigned)p[2] << 8) | p[3];
}

static double ICCs15Fixed16(const unsigned char* p) {
  return (double)(int)ICCRead32(p) / 65536.0;
}

// Locates a tag in the profile's tag table, bounds-checked against the profile.
static bool ICCFindTag(const unsigned char* p, size_t n, const char* sig, size_t* off, size_t* size) {
  if (n < 132) return false;
  unsigned count = ICCRead32(p + 128);
  if (count > (n - 132) / 12) return false;
  for (unsigned i = 0; i < count; i++) {
    const unsigned char* e = p + 132 + (size_t)i * 12;
    if (memcmp(e, sig, 4)) continue;
    size_t o = ICCRead32(e + 4), s = ICCRead32(e + 8);
    if (o > n || s > n - o) return false;
    *off = o;
    *size = s;
    return true;
  }
  return false;
}

// The XYZ triple of a colorant tag.
static bool ICCColorant(const unsigned char* p, size_t n, const char* sig, double xyz[3]) {
  size_t off, size;
  if (!ICCFindTag(p, n, sig, &off, &size) || size < 20 || memcmp(p + off, "XYZ ", 4)) return false;
  for (int i = 0; i < 3; i++) xyz[i] = ICCs15Fixed16(p + off + 8 + i * 4);
  return true;
}

/* Evaluates a tone curve at x in [0,1]. Returns false for a curve type this
   does not understand, which is then treated as "not sRGB" rather than as a
   match. */
static bool ICCCurveEval(const unsigned char* p, size_t off, size_t size, double x, double* y) {
  if (size < 12) return false;
  if (!memcmp(p + off, "curv", 4)) {
    unsigned count = ICCRead32(p + off + 8);
    if (!count) { *y = x; return true; }                     /* identity */
    if (count == 1) {                                        /* u8Fixed8 gamma */
      if (size < 14) return false;
      double g = (double)((p[off + 12] << 8) | p[off + 13]) / 256.0;
      *y = pow(x, g);
      return true;
    }
    if (size < 12 + (size_t)count * 2) return false;
    double pos = x * (count - 1);
    size_t i = (size_t)pos;
    if (i >= count - 1) { i = count - 2; }
    double frac = pos - (double)i;
    const unsigned char* t = p + off + 12;
    double a = (double)((t[i * 2] << 8) | t[i * 2 + 1]) / 65535.0;
    double b = (double)((t[i * 2 + 2] << 8) | t[i * 2 + 3]) / 65535.0;
    *y = a + (b - a) * frac;
    return true;
  }
  if (!memcmp(p + off, "para", 4)) {
    if (size < 12) return false;
    unsigned type = ((unsigned)p[off + 8] << 8) | p[off + 9];
    static const unsigned counts[5] = {1, 3, 4, 5, 7};
    if (type > 4) return false;
    unsigned np = counts[type];
    if (size < 12 + (size_t)np * 4) return false;
    double v[7];
    for (unsigned i = 0; i < np; i++) v[i] = ICCs15Fixed16(p + off + 12 + i * 4);
    double g = v[0];
    switch (type) {
      case 0: *y = pow(x, g); return true;
      case 1: *y = (v[1] * x + v[2] >= 0.0) ? pow(v[1] * x + v[2], g) : 0.0; return true;
      case 2: *y = ((v[1] * x + v[2] >= 0.0) ? pow(v[1] * x + v[2], g) : 0.0) + v[3]; return true;
      case 3: *y = (x >= v[4]) ? pow(v[1] * x + v[2], g) : v[3] * x; return true;
      case 4: *y = (x >= v[4]) ? pow(v[1] * x + v[2], g) + v[5] : v[3] * x + v[6]; return true;
    }
  }
  return false;
}

// The sRGB transfer function, encoded value to linear light.
static double SRGBTransfer(double x) {
  return x <= 0.04045 ? x / 12.92 : pow((x + 0.055) / 1.055, 2.4);
}

static bool ICCCurveIsSRGB(const unsigned char* p, size_t n, const char* sig) {
  size_t off, size;
  if (!ICCFindTag(p, n, sig, &off, &size)) return false;
  /* 33 samples across the range, which catches both a wrong exponent and a
     wrong toe -- a plain gamma 2.2 curve matches in the midtones and misses
     here in the shadows. */
  for (int i = 0; i <= 32; i++) {
    double x = i / 32.0, y = 0.0;
    if (!ICCCurveEval(p, off, size, x, &y)) return false;
    double want = SRGBTransfer(x);
    double d = y - want;
    if (d < 0) d = -d;
    if (d > 0.002) return false;
  }
  return true;
}

static bool IsSRGBProfile(const unsigned char* p, size_t n) {
  if (n < 132) return false;
  if (memcmp(p + 16, "RGB ", 4) || memcmp(p + 20, "XYZ ", 4)) return false;
  /* sRGB's primaries, chromatically adapted to the D50 connection space. The
     two system profiles that are sRGB sit within 3e-4 of these; the nearest
     profile that is not (ITU-709, same primaries) is separated by its curve,
     and every other RGB profile on the machine is orders of magnitude away. */
  static const double kSRGB[3][3] = {
    {0.4360747, 0.2225045, 0.0139322},
    {0.3850649, 0.7168786, 0.0971045},
    {0.1430804, 0.0606169, 0.7141733},
  };
  static const char* kTags[3] = {"rXYZ", "gXYZ", "bXYZ"};
  for (int c = 0; c < 3; c++) {
    double xyz[3];
    if (!ICCColorant(p, n, kTags[c], xyz)) return false;
    for (int i = 0; i < 3; i++) {
      double d = xyz[i] - kSRGB[c][i];
      if (d < 0) d = -d;
      if (d > 0.001) return false;
    }
  }
  return ICCCurveIsSRGB(p, n, "rTRC") && ICCCurveIsSRGB(p, n, "gTRC") && ICCCurveIsSRGB(p, n, "bTRC");
}

// Rewrites compressed ancillary chunks (iCCP, zTXt, iTXt) with zopfli and
// converts large tEXt chunks to zTXt, whenever that makes the file smaller.
static void RecompressChunks(std::vector<std::vector<unsigned char> > chunks[3], const ZopfliPNGOptions* png_options) {
  bool have_srgb = false;
  for (int loc = 0; loc < 3; loc++) {
    for (size_t i = 0; i < chunks[loc].size(); i++) {
      if (chunks[loc][i].size() >= 12 && lodepng_chunk_type_equals(&chunks[loc][i][0], "sRGB")) have_srgb = true;
    }
  }
  for (int loc = 0; loc < 3; loc++) {
    for (size_t i = 0; i < chunks[loc].size(); i++) {
      std::vector<unsigned char>& chunk = chunks[loc][i];
      if (chunk.size() < 12 || lodepng_chunk_length(&chunk[0]) + 12 != chunk.size()) continue;
      const unsigned char* data = &chunk[8];
      size_t datasize = chunk.size() - 12;

      if (lodepng_chunk_type_equals(&chunk[0], "iCCP") || lodepng_chunk_type_equals(&chunk[0], "zTXt")) {
        // layout: keyword, NUL, compression method (0), zlib stream
        size_t nul = 0;
        while (nul < datasize && data[nul]) nul++;
        if (!nul || nul > 79 || nul + 2 >= datasize || data[nul + 1] != 0) continue;
        if (png_options->srgb_substitution && lodepng_chunk_type_equals(&chunk[0], "iCCP")) {
          std::vector<unsigned char> profile;
          if (!InflateZlib(data + nul + 2, datasize - nul - 2, profile) && !profile.empty()
              && IsSRGBProfile(&profile[0], profile.size())) {
            if (have_srgb) {
              // A file saying sRGB twice is not legal, and the chunk already
              // there says everything this one did.
              chunk.clear();
            } else {
              // The profile's own rendering intent, which is the same 0..3
              // enumeration the PNG chunk uses.
              unsigned char intent = profile.size() > 67 ? profile[67] : 0;
              if (intent > 3) intent = 0;
              std::vector<unsigned char> newchunk, payload(1, intent);
              BuildChunk(newchunk, "sRGB", payload);
              if (newchunk.size() < chunk.size()) {
                chunk.swap(newchunk);
                have_srgb = true;
              }
            }
            continue;
          }
        }
        char type[5];
        lodepng_chunk_type(type, &chunk[0]);
        RecompressChunkTail(chunk, type, data, datasize, nul + 2, png_options);
      } else if (lodepng_chunk_type_equals(&chunk[0], "iTXt")) {
        // layout: keyword NUL compflag compmethod language NUL translated NUL text
        size_t nul = 0;
        while (nul < datasize && data[nul]) nul++;
        if (!nul || nul > 79 || nul + 3 >= datasize) continue;
        if (data[nul + 1] != 1 || data[nul + 2] != 0) continue; /*only compressed iTXt*/
        size_t p = nul + 3;
        while (p < datasize && data[p]) p++; /*language tag*/
        if (p >= datasize) continue;
        p++;
        while (p < datasize && data[p]) p++; /*translated keyword*/
        if (p >= datasize) continue;
        p++;
        if (p >= datasize) continue;
        RecompressChunkTail(chunk, "iTXt", data, datasize, p, png_options);
      } else if (lodepng_chunk_type_equals(&chunk[0], "tEXt")) {
        // layout: keyword, NUL, text. Convert to zTXt when smaller.
        size_t nul = 0;
        while (nul < datasize && data[nul]) nul++;
        if (!nul || nul > 79 || nul >= datasize) continue;
        size_t textlen = datasize - nul - 1;
        if (textlen <= 100) continue;
        std::vector<unsigned char> zlibdata;
        ZopfliZlib(png_options, data + nul + 1, textlen, zlibdata);
        // zTXt data = keyword + NUL + method byte + zlib stream (one byte more
        // of header than tEXt), so it must beat the raw text by 2+ bytes.
        if (nul + 2 + zlibdata.size() >= datasize) continue;
        std::vector<unsigned char> check;
        if (InflateZlib(&zlibdata[0], zlibdata.size(), check)) continue;
        if (check.size() != textlen || memcmp(check.empty() ? (const unsigned char*)"" : &check[0], data + nul + 1, textlen)) continue;
        std::vector<unsigned char> newdata(data, data + nul + 1);
        newdata.push_back(0); /*compression method*/
        newdata.insert(newdata.end(), zlibdata.begin(), zlibdata.end());
        std::vector<unsigned char> newchunk;
        BuildChunk(newchunk, "zTXt", newdata);
        if (newchunk.size() < chunk.size()) chunk.swap(newchunk);
      }
    }
  }

  /* An sRGB chunk defines the transfer function and the primaries, and a
     decoder that understands it is required to ignore gAMA and cHRM. They are
     kept in the format for decoders that do not, which is what --srgb-compat
     is for; by default they go, because for everything that does understand
     sRGB they are 56 bytes saying nothing.
     Only when they agree with sRGB, though. A file whose gAMA or cHRM says
     something else is contradicting itself, and the two kinds of decoder are
     already seeing different images -- dropping the chunks would quietly pick
     a side, so those are left exactly as they were. */
  if (have_srgb && !png_options->keep_srgb_hints) {
    static const unsigned char kSRGBGama[4] = {0, 0, 0xb1, 0x8f};  /* 45455 */
    static const unsigned kSRGBChrm[8] = {31270, 32900, 64000, 33000, 30000, 60000, 15000, 6000};
    for (int loc = 0; loc < 3; loc++) {
      for (size_t i = 0; i < chunks[loc].size(); i++) {
        std::vector<unsigned char>& chunk = chunks[loc][i];
        if (chunk.size() < 12 || lodepng_chunk_length(&chunk[0]) + 12 != chunk.size()) continue;
        const unsigned char* data = &chunk[8];
        size_t datasize = chunk.size() - 12;
        if (lodepng_chunk_type_equals(&chunk[0], "gAMA")) {
          if (datasize == 4 && !memcmp(data, kSRGBGama, 4)) chunk.clear();
        } else if (lodepng_chunk_type_equals(&chunk[0], "cHRM")) {
          if (datasize != 32) continue;
          bool same = true;
          for (int k = 0; k < 8; k++) {
            if (ICCRead32(data + k * 4) != kSRGBChrm[k]) { same = false; break; }
          }
          if (same) chunk.clear();
        }
      }
    }
  }
}

/* Same pass, for the APNG system: an animation carries the identical ancillary
   chunks a still PNG does, and they compress the same way. */
void ECTRecompressChunks(std::vector<std::vector<unsigned char> > chunks[3], const ECTFrameParams& p) {
  ZopfliPNGOptions png_options;
  png_options.Mode = p.Mode;
  png_options.multithreading = p.multithreading;
  png_options.quiet = p.quiet;
  png_options.iterations = p.iterations;
  png_options.stagnations = p.stagnations;
  png_options.ultra = p.ultra;
  png_options.srgb_substitution = p.srgb_substitution;
  png_options.keep_srgb_hints = p.keep_srgb_hints;
  RecompressChunks(chunks, &png_options);
}

/* Decode + encode one strategy trial from in-memory PNG bytes. Pure with
   respect to shared state: fills *new_filters with the encode's per-row filter
   types and *out_h with the image height, but touches neither the filter bank
   nor the ancillary chunks, so concurrent calls only share the (const) input
   buffer. */
static unsigned ZopfliPNGOptimizeCore(const char * Infile, const std::vector<unsigned char>& origpng, const ZopfliPNGOptions& png_options, std::vector<unsigned char>* resultpng, int best_filter,
                                      const std::vector<unsigned char>& filters, unsigned palette_filter, std::vector<unsigned char>* new_filters, unsigned* out_h) {
  unsigned char* image = 0;
  size_t imagesize = 0;
  unsigned w, h;
  lodepng::State inputstate;

  unsigned error = lodepng::decode(&image, imagesize, w, h, inputstate, &origpng[0], origpng.size());

  bool bit16 = false;  // Using 16-bit per channel raw image
  if (!error && inputstate.info_png.color.bitdepth == 16 && !png_options.lossy_8bit) {
    // Decode as 16-bit
    free(image);
    error = lodepng::decode(&image, imagesize, w, h, &origpng[0], origpng.size(), LCT_RGBA, 16);
    bit16 = true;
  }

  if (error) {
    fprintf(stderr, "%s decoding error %i: %s\n", Infile, error, lodepng_error_text(error));
    return error;
  }
  // If lossy_transparent, remove RGB information from pixels with alpha=0
  if (png_options.lossy_transparent && !bit16 && lodepng_can_have_alpha(&inputstate.info_png.color)) {
    LossyOptimizeTransparent(&inputstate, image, w, h, best_filter < 5 ? best_filter : 1);
  }

  std::vector<unsigned char> temp;
  error = TryOptimize(image, imagesize, w, h, bit16, inputstate, &png_options, &temp, best_filter, filters, palette_filter);
  free(image);
  if (error) {
    fprintf(stderr, "%s encoding error %u: %s\n", Infile, error, lodepng_error_text(error));
    return error;
  }

  lodepng::getFilterTypes(*new_filters, temp);
  *out_h = h;
  (*resultpng).swap(temp);  // Store best result so far in the output.
  return 0;
}

/* Copy the chunks the encoder does not write from the original to the result,
   recompressing those that hold a zlib stream. With -strip only the animation
   chunks of an APNG are kept: dropping them would turn it into a still image. */
static void CarryChunks(const std::vector<unsigned char>& origpng, const ZopfliPNGOptions& png_options, std::vector<unsigned char>* resultpng) {
  if (png_options.strip && !png_options.keep_color) return;
  std::vector<std::string> names[3];
  std::vector<std::vector<unsigned char> > chunks[3];
  lodepng::getChunks(names, chunks, origpng);
  if (png_options.strip) {
    for (int i = 0; i < 3; i++) {
      std::vector<std::vector<unsigned char> > kept;
      for (size_t j = 0; j < names[i].size(); j++) {
        if (names[i][j] == "acTL" || names[i][j] == "fcTL" || names[i][j] == "fdAT") kept.push_back(chunks[i][j]);
      }
      chunks[i].swap(kept);
    }
  } else {
    RecompressChunks(chunks, &png_options);
  }
  lodepng::insertChunks(*resultpng, chunks);
}

static unsigned ZopfliPNGOptimize(const char * Infile, const std::vector<unsigned char>& origpng, const ZopfliPNGOptions& png_options, std::vector<unsigned char>* resultpng, int best_filter,
                                  const std::vector<unsigned char>& filters, unsigned palette_filter, std::vector<unsigned char>& filter_bank, int filter_index) {
  std::vector<unsigned char> new_filters;
  unsigned h;
  unsigned error = ZopfliPNGOptimizeCore(Infile, origpng, png_options, resultpng, best_filter, filters, palette_filter, &new_filters, &h);
  if (error) return error;

  if (filter_bank.size() < (filter_index + 1) * h) filter_bank.resize((filter_index + 1) * h);
  if (new_filters.size() == h) {
    std::copy(new_filters.begin(), new_filters.end(), filter_bank.begin() + filter_index * h);
  }

  CarryChunks(origpng, png_options, resultpng);
  return 0;
}

/* Last check before the input is overwritten. The encoders here can only be lossy
   through a bug, but the file being replaced may be the only copy, so decode the
   result and compare it with the original. RGB under fully transparent pixels is
   not compared when the caller is allowed to rewrite it. */
static bool SamePixels(const std::vector<unsigned char>& origpng, const std::vector<unsigned char>& resultpng, bool ignore_hidden) {
  unsigned w, h, rw, rh;
  lodepng::State inspect;
  if (lodepng_inspect(&w, &h, &inspect, origpng.data(), origpng.size())) return false;
  /* Compared at the original's sample width: 16-bit samples that fit in 8 may
     have been narrowed, and nothing is ever widened. */
  unsigned bitdepth = inspect.info_png.color.bitdepth == 16 ? 16 : 8;
  size_t channel = bitdepth / 8, pixel = 4 * channel;

  unsigned char* orig = 0;
  unsigned char* result = 0;
  size_t origsize = 0, resultsize = 0;
  bool same = !lodepng::decode(&orig, origsize, w, h, origpng.data(), origpng.size(), LCT_RGBA, bitdepth)
      && !lodepng::decode(&result, resultsize, rw, rh, resultpng.data(), resultpng.size(), LCT_RGBA, bitdepth)
      && w == rw && h == rh && origsize == resultsize;
  if (same && memcmp(orig, result, origsize)) {
    static const unsigned char transparent[2] = {0, 0};
    same = ignore_hidden;
    for (size_t i = 0; same && i < origsize; i += pixel) {
      if (!memcmp(orig + i, result + i, pixel)) continue;
      same = !memcmp(orig + i + 3 * channel, transparent, channel)
          && !memcmp(result + i + 3 * channel, transparent, channel);
    }
  }
  free(orig);
  free(result);
  return same;
}

/* Verifies the result, writes it to a temp file and renames that over the input
   (as the gzip path does) so an interrupted write cannot destroy the original.
   Returns 0 if the file was replaced, -1 if it was left as it was. */
static int VerifyAndReplace(const char* Infile, const std::vector<unsigned char>& origpng, const std::vector<unsigned char>& resultpng, bool ignore_hidden) {
  if (!SamePixels(origpng, resultpng, ignore_hidden)) {
    fprintf(stderr, "%s: optimized PNG does not decode to the original image, result discarded\n", Infile);
    return -1;
  }
  std::string tmpname = std::string(Infile) + ".tmp";
  if (lodepng::save_file(resultpng, tmpname.c_str()) != 0) {
    fprintf(stderr, "Failed to write to file %s\n", tmpname.c_str());
    remove(tmpname.c_str());
    return -1;
  }
  if (RenameAndReplace(tmpname.c_str(), Infile)) {
    remove(tmpname.c_str());
    return -1;
  }
  return 0;
}

int Zopflipng(bool strip, const char * Infile, bool strict, unsigned Mode, int filter, unsigned multithreading, unsigned quiet, unsigned iterations, unsigned stagnations, unsigned ultra, std::vector<unsigned char>& filter_bank, int filter_index, unsigned threads, unsigned extreme, bool srgb_compat) {
  ZopfliPNGOptions png_options;
  png_options.Mode = Mode;
  png_options.threads = threads;
  png_options.extreme = extreme;
  png_options.multithreading = multithreading;
  png_options.quiet = quiet;
  /* All bits above the low byte carry the palette-trial budget (main.cpp packs
     palette_sort << 8). Masking with 0xFF00 silently truncated budgets > 255 --
     --pal_sort=300 became 44 trials, fewer than --pal_sort=120. */
  unsigned palette_filter = ((unsigned)filter) >> 8;
  filter &= 0xFF;
  png_options.lossy_transparent = !strict && filter != 6;
  png_options.srgb_substitution = !strict;
  png_options.keep_srgb_hints = strict || srgb_compat;
  png_options.strip = strip;
  png_options.iterations = iterations;
  png_options.stagnations = stagnations;
  png_options.ultra = ultra;
  std::vector<unsigned char> origpng;

  std::vector<unsigned char> filters;
  unsigned error = lodepng::load_file(origpng, Infile);
  if (error) {
    fprintf(stderr, "Could not load PNG %s\n", Infile);
    return -1;
  }
  /* APNG: fdAT frames are raw filtered scanlines in the original color mode and
     may composite over frame 0, so the color type, bit depth, palette and
     interlacing must not be converted, and fully transparent pixels of the
     default image must not be altered. This holds with -strip too, which keeps
     the animation. */
  if (IsAPNG(origpng)) {
    png_options.keep_color = true;
    png_options.lossy_transparent = false;
  }
  if (filter == 6 || filter == 14) {
    lodepng::getFilterTypes(filters, origpng);
    if(!filters.size()){
      fprintf(stderr, "%s: Could not load PNG filters\n", Infile);
      return -1;
    }
  }
  if (filter == 14) {
    size_t h = filters.size();
    lodepng::State state;
    filters.resize(h * state.encoder.ga.population_size);
    /* Clamp: the bank can hold more strategy vectors than the population has
       slots (genome 0 is the on-disk filters). */
    size_t bank_use = filter_bank.size() < filters.size() - h ? filter_bank.size() : filters.size() - h;
    std::copy(filter_bank.begin(), filter_bank.begin() + bank_use, filters.begin() + h);
    if (bank_use + h < filters.size()) {
      lodepng::randomFilter(&filters[bank_use + h], filters.size() - bank_use - h);
    }
  }
  std::vector<unsigned char> resultpng;
  if (filter == 14) {
    /* Race the genome scorer. The GA ranks candidates with a cut-down deflate,
       and which tuning ranks them best is file-dependent: over 18 mixed files
       each of the three wins on some file and none dominates. Racing has
       to happen here, from one in-memory input: running the passes as
       successive Zopflipng calls chains them through the file on disk, so each
       pass reseeds genome 0 from the previous winner's filters and the result
       is path-dependent rather than a race (that recovered 34 bytes of 224).
       Each variant's filters go to its own bank slot so a later trial can seed
       from any of them. */
    for (unsigned g = 0; g < 3; g++) {
      ZopfliPNGOptions o = png_options;
      o.ga_scorer_variant = g;
      std::vector<unsigned char> trial;
      if (ZopfliPNGOptimize(Infile, origpng, o, &trial, filter, filters, palette_filter, filter_bank, filter_index + (int)g)) {return -1;}
      if (resultpng.empty() || trial.size() < resultpng.size()) {resultpng.swap(trial);}
    }
  }
  else if (ZopfliPNGOptimize(Infile, origpng, png_options, &resultpng, filter, filters, palette_filter, filter_bank, filter_index)) {return -1;}
  RaceFinalIDAT(resultpng, png_options.Mode);
  if (resultpng.size() >= origpng.size()) {return 1;}
  return VerifyAndReplace(Infile, origpng, resultpng, png_options.lossy_transparent);
}

#ifndef NOMULTI
/* Run a batch of --allfilters strategy trials concurrently. Unlike the
   sequential ladder (one Zopflipng() call per strategy, each reloading and
   possibly rewriting the file), every trial here decodes the same in-memory
   copy of the input, the smallest result wins (ties: earliest strategy in
   trial_filters order), and the file is written at most once at the end.
   filter_bank slot first_filter_index + i always receives trial i's filter
   vector, regardless of completion order. Returns -1 on error (input unusable
   or the first trial failed, matching the sequential ladder which only checks
   the first call), 0 if the file was replaced, 1 if no trial beat the input. */
int ZopflipngBatch(bool strip, const char * Infile, bool strict, unsigned Mode, const int* trial_filters, unsigned n_trials, unsigned threads, unsigned multithreading, unsigned quiet,
                   unsigned iterations, unsigned stagnations, unsigned ultra, std::vector<unsigned char>& filter_bank, int first_filter_index, unsigned extreme, bool srgb_compat) {
  std::vector<unsigned char> origpng;
  if (lodepng::load_file(origpng, Infile)) {
    fprintf(stderr, "Could not load PNG %s\n", Infile);
    return -1;
  }
  bool apng = IsAPNG(origpng);
  const std::vector<unsigned char> no_filters;
  std::vector<unsigned char> disk_filters;
  bool need_disk_filters = false;
  for (unsigned i = 0; i < n_trials; i++) {
    if ((((unsigned)trial_filters[i]) & 0xFF) == 6) need_disk_filters = true;
  }
  if (need_disk_filters) {
    lodepng::getFilterTypes(disk_filters, origpng);
    if (!disk_filters.size()) {
      fprintf(stderr, "%s: Could not load PNG filters\n", Infile);
      return -1;
    }
  }

  struct Trial {
    std::vector<unsigned char> result;
    std::vector<unsigned char> new_filters;
    unsigned h = 0;
    unsigned error = 1;
  };
  std::vector<Trial> trials(n_trials);

  /* Schedule the brute-force strategies (9, 10) first: they dominate wall
     time, so starting them last would serialize the tail. The result and the
     bank layout are indexed by canonical position i, so the schedule order
     never affects the output. */
  std::vector<unsigned> order;
  order.reserve(n_trials);
  for (unsigned i = 0; i < n_trials; i++) {
    unsigned f = ((unsigned)trial_filters[i]) & 0xFF;
    if (f == 9 || f == 10) order.push_back(i);
  }
  for (unsigned i = 0; i < n_trials; i++) {
    unsigned f = ((unsigned)trial_filters[i]) & 0xFF;
    if (f != 9 && f != 10) order.push_back(i);
  }

  if (threads > n_trials) threads = n_trials;
  /* Trials are already one-per-thread; composing --mt-deflate's per-block
     threads on top would oversubscribe. Only honor it with a 1-thread pool. */
  unsigned trial_mt = threads > 1 ? 0 : multithreading;
  std::atomic<unsigned> next(0);
  auto worker = [&]() {
    for (;;) {
      unsigned k = next.fetch_add(1);
      if (k >= n_trials) break;
      unsigned i = order[k];
      unsigned palette_filter = ((unsigned)trial_filters[i]) >> 8;
      int filter = trial_filters[i] & 0xFF;
      ZopfliPNGOptions png_options;
      png_options.Mode = Mode;
      png_options.multithreading = trial_mt;
      png_options.quiet = quiet;
      png_options.lossy_transparent = !strict && filter != 6 && !apng;
      png_options.srgb_substitution = !strict;
      png_options.keep_srgb_hints = strict || srgb_compat;
      png_options.strip = strip;
      png_options.iterations = iterations;
      png_options.stagnations = stagnations;
      png_options.ultra = ultra;
      png_options.extreme = extreme;
      if (apng) png_options.keep_color = true;
      trials[i].error = ZopfliPNGOptimizeCore(Infile, origpng, png_options, &trials[i].result, filter,
                                              filter == 6 ? disk_filters : no_filters, palette_filter, &trials[i].new_filters, &trials[i].h);
    }
  };
  if (threads > 1) {
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < threads; t++) pool.emplace_back(worker);
    for (auto& t : pool) t.join();
  } else {
    worker();
  }

  /* The sequential ladder only propagates an error from its first call. */
  if (trials[0].error) return -1;

  unsigned h = trials[0].h;
  if (filter_bank.size() < (first_filter_index + n_trials) * h) filter_bank.resize((first_filter_index + n_trials) * h);
  for (unsigned i = 0; i < n_trials; i++) {
    if (!trials[i].error && trials[i].new_filters.size() == h) {
      std::copy(trials[i].new_filters.begin(), trials[i].new_filters.end(), filter_bank.begin() + (first_filter_index + i) * h);
    }
  }

  unsigned best = 0;
  for (unsigned i = 1; i < n_trials; i++) {
    if (!trials[i].error && trials[i].result.size() < trials[best].result.size()) best = i;
  }
  std::vector<unsigned char> resultpng;
  resultpng.swap(trials[best].result);
  RaceFinalIDAT(resultpng, Mode);

  /* The recompressed ancillary chunks are identical for every trial (they only
     depend on the input and the effort settings), so unlike the sequential
     ladder they are computed once, after the IDAT winner is known. Since every
     trial gets the same constant added, the best-of choice is unaffected. */
  if (!strip || apng) {
    ZopfliPNGOptions png_options;
    png_options.Mode = Mode;
    /* Runs on the main thread after the pool has been joined, so the original
       --mt-deflate setting applies, as in the sequential ladder. */
    png_options.multithreading = multithreading;
    png_options.quiet = quiet;
    png_options.iterations = iterations;
    png_options.stagnations = stagnations;
    png_options.ultra = ultra;
    png_options.strip = strip;
    png_options.keep_color = apng;
    png_options.srgb_substitution = !strict;
    png_options.keep_srgb_hints = strict || srgb_compat;
    CarryChunks(origpng, png_options, &resultpng);
  }

  if (resultpng.size() >= origpng.size()) return 1;
  return VerifyAndReplace(Infile, origpng, resultpng, !strict && (trial_filters[best] & 0xFF) != 6 && !apng);
}
#endif
