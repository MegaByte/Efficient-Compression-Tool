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

#include <algorithm>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cmath>
#include <limits.h>
#include <set>
#include <unordered_set>
#include <vector>
#include <string>

#include "lodepng/lodepng_util.h"
#include "zopfli/deflate.h"
#include "main.h"
#include "apng.h"
#include "lodepng/lodepng.h"
#include "imagescore.h"
#include "parallel.h"
#include "support.h"
#include "zlib/zlib.h"
#include "libdeflate/libdeflate.h"

/* What one encode of an image needs to know. */
struct ZopfliPNGOptions {
  explicit ZopfliPNGOptions(const ECTOptions& o)
  : Mode(o.Mode)
  , lossy_transparent(!o.Strict)
  , strip(o.strip)
  , keep_color(false)
  , color_family(LCF_ANY)
  , srgb_substitution(!o.Strict)
  , keep_srgb_hints(o.Strict || o.SRGBCompat)
  , multithreading(o.DeflateMultithreading)
  , quiet(!o.SavingsCounter)
  , iterations(o.Iterations)
  , stagnations(o.Stagnations)
  , ultra(o.Ultra)
  , threads(1)
  , extreme(o.Extreme)
  , palette_trials(o.palette_sort)
  , ga_scorer_variant(0)
  {
  }

  unsigned Mode;

  // Allow altering hidden colors of fully transparent pixels
  bool lossy_transparent;

  // Remove PNG chunks
  bool strip;

  // Keep the exact color mode (type, depth, palette order) and interlacing of
  // the input. Required for APNG: fdAT frames are raw scanlines in that format.
  bool keep_color;

  // Color types to choose from
  LodePNGColorFamily color_family;

  // Replace an embedded ICC profile with the sRGB chunk when the profile is
  // sRGB. This keeps the colors but not the text in the profile.
  bool srgb_substitution;

  // Keep the gAMA and cHRM chunks that an sRGB chunk makes redundant
  bool keep_srgb_hints;

  // Threads for the blocks of one deflate stream
  unsigned multithreading;

  unsigned quiet;

  // Maximum number of iterations
  unsigned iterations;

  // Number of iterations without improvement
  unsigned stagnations;

  // Ultra level
  unsigned ultra;

  // Threads for the genetic filter search and for trying several parses
  unsigned threads;

  // Number of differently seeded parses to try for each deflate stream. 0 and 1
  // are the ordinary single attempt.
  unsigned extreme;

  // Number of palette orders to try, 0 for the default
  unsigned palette_trials;

  // Tuning of the deflate that scores the genetic filter search
  unsigned ga_scorer_variant;
};

// Deflate compressor passed as function pointer to LodePNG to have it use Zopfli
// as its compression backend.
static unsigned CustomPNGDeflate(unsigned char** out, size_t* outsize, const unsigned char* in, size_t insize, const LodePNGCompressSettings* settings) {
  const ZopfliPNGOptions* png_options = static_cast<const ZopfliPNGOptions*>(settings->custom_context);
  ZopfliOptions options;
  ZopfliInitOptions(&options, png_options->Mode, png_options->multithreading, 1, png_options->iterations, png_options->stagnations, png_options->ultra);

  /* Extreme mode: the optimal parser is a heuristic search with randomized
     restarts, and its result is chaotically sensitive to where those restarts
     land -- differently seeded runs of the SAME settings differ by up to 0.57%
     on large photographic images. There is no way to know in advance which seed
     wins, so race several and keep the smallest. Every candidate is a complete,
     valid encoding of the same data, so this cannot be lossy and cannot be
     worse than one attempt; the seeds are fixed, so it stays deterministic. */
  if (png_options->extreme > 1) {
    unsigned n = png_options->extreme;
    std::vector<unsigned char*> outs(n, 0);
    std::vector<size_t> sizes(n, 0);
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
    auto body = [&](size_t k) {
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
    RunJobs(n, png_options->threads, body);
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

  unsigned char bp = 0;
  ZopfliDeflate(&options, 1, in, insize, &bp, out, outsize);
  return 0;
}

// Returns 32-bit integer value for RGBA color.
static unsigned ColorIndex(const unsigned char* color) {
  return color[0] + (color[1] << 8) + (color[2] << 16) + (color[3] << 24);
}

// Counts the colors in the image, up to 257. All fully transparent pixels count
// as one color.
static size_t CountColors(const unsigned char* image, size_t pixels) {
  std::unordered_set<unsigned> unique;
  unique.reserve(512);
  unsigned prev = ColorIndex(image) + 1;
  for (size_t i = 0; i < pixels; i++) {
    unsigned index = ColorIndex(&image[i * 4]);
    if (image[i * 4 + 3] == 0) index = 0;
    if(prev != index) {
      unique.insert(index);
      prev = index;
      if (unique.size() > 256) break;
    }
  }
  return unique.size();
}

// Returns an RGB color that no visible pixel has, or 0xFF000000 if there is none.
static unsigned FindUnusedColor(const unsigned char* image, size_t pixels) {
  std::vector<uint64_t> used(1 << 18);
  for (size_t i = 0; i < pixels; i++) {
    if (image[i * 4 + 3] == 0) continue;
    unsigned color = ColorIndex(&image[i * 4]) & 0xFFFFFF;
    used[color >> 6] |= (uint64_t)1 << (color & 63);
  }

  // Try gray first, might also be easier to compress
  for (unsigned i = 0; i <= 0xFFFFFF; i += 0x010101) {
    if (!(used[i >> 6] >> (i & 63) & 1)) return i;
  }
  for (unsigned i = 0; i <= 0xFFFFFF; i++) {
    if (!(used[i >> 6] >> (i & 63) & 1)) return i;
  }
  return 0xFF000000;
}

// Gives all fully transparent pixels of a 16-bit RGBA image the same color. If
// possible that is one that no visible pixel has, so that it can stand for
// transparency without an alpha channel.
static void CleanTransparent16(unsigned char* image, size_t pixels) {
  std::vector<bool> used(65536);
  bool hidden = false, partial = false;
  for (size_t i = 0; i < pixels; i++) {
    const unsigned char* p = &image[i * 8];
    const unsigned alpha = p[6] << 8 | p[7];
    hidden |= alpha == 0;
    partial |= alpha != 0 && alpha != 65535;
    if (alpha && !memcmp(p, p + 2, 4)) used[p[0] << 8 | p[1]] = true;
  }
  if (!hidden) return;
  unsigned gray = 0;
  if (!partial) {
    // Prefer values that also exist in 8 bits
    while (gray < 65535 && used[gray]) gray += 257;
    if (used[gray]) gray = std::find(used.begin(), used.end(), false) - used.begin();
    if (gray > 65535) gray = 0;
  }
  for (size_t i = 0; i < pixels; i++) {
    unsigned char* p = &image[i * 8];
    if (p[6] | p[7]) continue;
    for (int k = 0; k < 6; k += 2) {
      p[k] = gray >> 8;
      p[k + 1] = gray & 255;
    }
  }
}

// Replaces the RGB values of fully transparent pixels with ones that compress
// well with the given filter.
static void CleanTransparent(unsigned char* image, unsigned w, unsigned h, int filter) {
  const size_t pixels = (size_t)w * h;
  // A color for transparency only works without partial transparency
  bool hidden = false, key_possible = true;
  for (size_t i = 0; i < pixels; i++) {
    const unsigned char alpha = image[i * 4 + 3];
    hidden |= alpha == 0;
    key_possible &= alpha == 0 || alpha == 255;
  }
  if (!hidden) return;

  // With a palette, every color for hidden pixels costs an entry
  const size_t colors = CountColors(image, pixels);
  const bool palette_possible = colors <= 256 && 12 + colors * 4 <= pixels / 2;

  unsigned unused_color = 0xFF000000;
  if (key_possible && (unused_color = FindUnusedColor(image, pixels)) != 0xFF000000) {
    unsigned char* uc = (unsigned char*)&unused_color;
    unsigned char r = uc[0];
    unsigned char g = uc[1];
    unsigned char b = uc[2];

    for (size_t i = 0; i < pixels; i++) {
      if (image[i * 4 + 3] == 0) {
        image[i * 4] = r;
        image[i * 4 + 1] = g;
        image[i * 4 + 2] = b;
      }
    }
  } else {
    int pre = 0, pgr = 0, pbl = 0;

    if (!filter || palette_possible){
      for (size_t i = 0; i < pixels; i++) {
        // if alpha is 0, alter the RGB values to 0.
        if (image[i * 4 + 3] == 0) {
          image[i * 4] = 0;
          image[i * 4 + 1] = 0;
          image[i * 4 + 2] = 0;
        }
      }
    }
    else if (filter == 1){
      for (size_t i = 0; i < (((size_t)w << 2) * h); i += (w << 2)) {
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
          for (size_t i = (w << 2); i < (((size_t)w << 2) * h); i += (w << 2)) {
            // if alpha is 0, set the RGB values to those of the upper pixel.
            if (image[i + j] == 0) {
              image[i + j - 3] = image[i + j - 3 - (w << 2)];
              image[i + j - 2] = image[i + j - 2 - (w << 2)];
              image[i + j - 1] = image[i + j - 1 - (w << 2)];
            }
          }
          for (size_t i = ((size_t)w << 2) * (h - 2); i + (w << 2) > 0; i -= (w << 2)) {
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
        for (size_t i = (w << 2); i < (((size_t)w << 2) * h); i += (w << 2)) {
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
        for (size_t i = (w << 2); i < (((size_t)w << 2) * h); i += (w << 2)) {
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
                            const ECTOptions& Options, unsigned threads, bool clean_alpha, int filter,
                            const unsigned char* predefined_filters,
                            std::vector<unsigned char>* out) {
  ZopfliPNGOptions png_options(Options);
  png_options.threads = threads;

  lodepng::State state;
  state.encoder.zlibsettings.custom_deflate = CustomPNGDeflate;
  state.encoder.zlibsettings.custom_context = &png_options;
  state.encoder.clean_alpha = clean_alpha;
  state.encoder.quiet = png_options.quiet;
  state.encoder.threads = threads;
  state.encoder.ga.number_of_generations = UINT_MAX;
  if (Options.Stagnations > 0) state.encoder.ga.number_of_stagnations = Options.Stagnations;

  ZopfliOptions dummyoptions;
  ZopfliInitOptions(&dummyoptions, Options.Mode, 0, 0, Options.Iterations, Options.Stagnations, Options.Ultra);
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
  state.encoder.ctxrows = (Options.Mode % 10000) >= 7 ? 2 : 0;
  state.encoder.filter_style = dummyoptions.filter_style;
  state.encoder.text_compression = 0;
  state.encoder.filter_strategy = (LodePNGFilterStrategy)filter;
  state.encoder.predefined_filters = predefined_filters;
  state.encoder.auto_convert = 0;
  state.div = Options.Mode == 2 ? 6 : Options.Mode < 8 ? 3 : 2;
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
                            const ZopfliPNGOptions* png_options, std::vector<unsigned char>* out, int best_filter, const std::vector<unsigned char>& filters) {
  const unsigned palette_filter = png_options->palette_trials;
  lodepng::State state;
  state.encoder.zlibsettings.custom_deflate = CustomPNGDeflate;
  state.encoder.zlibsettings.custom_context = png_options;
  state.encoder.clean_alpha = png_options->lossy_transparent;
  state.encoder.quiet = png_options->quiet;
  state.encoder.threads = png_options->threads;
  state.encoder.color_family = png_options->color_family;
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
    s8.info_raw.bitdepth = state.info_raw.bitdepth;
    lodepng_color_mode_copy(&s8.info_png.color, &ref_color);
    s8.info_png.color.bitdepth = 8;
    s8.encoder = state.encoder;
    s8.encoder.auto_convert = 0;
    LodePNGPaletteSettings p8;
    p8.order = LPOS_NONE;
    p8.dedup = 0;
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
      bool gray = png_options->color_family != LCF_NOT_GRAY;
      unsigned has_alpha = lodepng_has_palette_alpha(&color);
      for (size_t i = 0; i < color.palettesize; i++) {
        if (color.palette[i * 4] != color.palette[i * 4 + 2]
            || color.palette[i * 4 + 1] != color.palette[i * 4 + 2]) {
          gray = false;
          break;
        }
      }
      if (gray) {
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

/* The chunks the encoder does not write, by position (see lodepng::getChunks). */
typedef std::vector<std::vector<unsigned char> > ChunkList;

/* Decoders ignore an ICC profile if it is for color and the image is grayscale, or
   the other way around. If there is one in chunks, the image has to stay what it
   is. */
LodePNGColorFamily ECTColorFamily(const ChunkList chunks[3], unsigned colortype) {
  for (int i = 0; i < 3; i++) {
    for (const std::vector<unsigned char>& chunk : chunks[i]) {
      if (chunk.size() >= 12 && lodepng_chunk_type_equals(chunk.data(), "iCCP")) {
        return colortype == LCT_GREY || colortype == LCT_GREY_ALPHA ? LCF_GRAY : LCF_NOT_GRAY;
      }
    }
  }
  return LCF_ANY;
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

/* Reused per thread, because files can be processed concurrently. */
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

// ---- eXIf orientation ----
//
// Support for the eXIf orientation in PNG files is inconsistent: a file can be
// upright in one viewer and sideways in another. --autorotate turns the pixels
// and resets the tag, so that all viewers agree. --try-orientations does the
// opposite. PNG filters predict from the left and from above, so an image can
// be smaller if it is stored turned.

/* Fast compression for files that are optimized right afterwards. */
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

/* Finds the Orientation tag in an eXIf payload. Returns its value, and its
   position in value_off, or 0 if there is none or the payload is malformed. */
static unsigned ExifOrientation(const unsigned char* p, size_t n, size_t* value_off) {
  if (n < 8) return 0;
  bool be;
  if (!memcmp(p, "II", 2)) be = false;
  else if (!memcmp(p, "MM", 2)) be = true;
  else return 0;
  const auto read = [be](const unsigned char* q, int bytes) {
    size_t v = 0;
    for (int i = 0; i < bytes; i++) v |= (size_t)q[i] << 8 * (be ? bytes - 1 - i : i);
    return v;
  };
  if (read(p + 2, 2) != 42) return 0;
  size_t ifd = read(p + 4, 4);
  if (ifd > n - 2) return 0;
  size_t count = read(p + ifd, 2);
  if (count > (n - ifd - 2) / 12) return 0;
  for (size_t i = 0; i < count; i++) {
    const unsigned char* e = p + ifd + 2 + i * 12;
    if (read(e, 2) != 0x0112) continue;
    /* One SHORT, which is stored in the entry itself. */
    if (read(e + 2, 2) != 3 || read(e + 4, 4) != 1) return 0;
    size_t v = read(e + 8, 2);
    if (v < 1 || v > 8) return 0;
    *value_off = (size_t)(e + 8 - p);
    return (unsigned)v;
  }
  return 0;
}

/* Sets the orientation in an eXIf chunk, at the position ExifOrientation() found. */
static void SetExifOrientation(std::vector<unsigned char>& chunk, size_t value_off, unsigned v) {
  std::vector<unsigned char> d(chunk.begin() + 8, chunk.end() - 4);
  bool be = d[0] == 'M';
  d[value_off] = be ? 0 : (unsigned char)v;
  d[value_off + 1] = be ? (unsigned char)v : 0;
  BuildChunk(chunk, "eXIf", d);
}

/* An eXIf chunk with nothing but the orientation. */
static std::vector<unsigned char> OrientationChunk(unsigned tag) {
  const std::vector<unsigned char> tiff = {
    'I','I', 42,0, 8,0,0,0, 1,0, 0x12,0x01, 3,0, 1,0,0,0, (unsigned char)tag,0, 0,0, 0,0,0,0
  };
  std::vector<unsigned char> chunk;
  BuildChunk(chunk, "eXIf", tiff);
  return chunk;
}

/* Where the chunk with a valid orientation is, and what it says. */
struct ExifPosition {
  unsigned tag = 1;
  bool have_exif = false;
  std::vector<unsigned char>* chunk = 0;
  size_t value_off = 0;
};

static ExifPosition FindOrientation(ChunkList chunks[3]) {
  ExifPosition pos;
  for (int loc = 0; loc < 3; loc++) {
    for (std::vector<unsigned char>& c : chunks[loc]) {
      if (c.size() < 12 || !lodepng_chunk_type_equals(c.data(), "eXIf")) continue;
      pos.have_exif = true;
      unsigned tag = ExifOrientation(&c[8], c.size() - 12, &pos.value_off);
      if (tag) {
        pos.tag = tag;
        pos.chunk = &c;
        return pos;
      }
    }
  }
  return pos;
}

/* How to get the pixels of an image turned by each of the eight orientations:
   1 none, 2 mirror, 3 half turn, 4 flip, 5 transpose, 6 quarter turn clockwise,
   7 transverse, 8 quarter turn counterclockwise. With swap, width and height
   change places. */
static void OrientMap(unsigned o, bool* swap, bool* flip_x, bool* flip_y) {
  static const bool kFlipX[9] = {0,0,1,1,0,0,0,1,1};
  static const bool kFlipY[9] = {0,0,0,1,1,0,1,1,0};
  *swap = o > 4;
  *flip_x = kFlipX[o];
  *flip_y = kFlipY[o];
}

/* The orientation that undoes t. */
static unsigned OrientInverse(unsigned t) {
  return t == 6 ? 8 : t == 8 ? 6 : t;
}

/* The orientation that is the same as b followed by a. */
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
  return kC[a - 1][b - 1];
}

/* Applies orientation t to an image with pb bytes per pixel. */
static std::vector<unsigned char> OrientPixels(const unsigned char* in, unsigned w, unsigned h, size_t pb, unsigned t,
                                               unsigned* out_w, unsigned* out_h) {
  bool swap, flip_x, flip_y;
  OrientMap(t, &swap, &flip_x, &flip_y);
  unsigned nw = swap ? h : w, nh = swap ? w : h;
  /* The input position of the first pixel, and the steps to the next one in the
     same output row and column. */
  const ptrdiff_t dx = (flip_x ? -1 : 1) * (ptrdiff_t)pb;
  const ptrdiff_t dy = (flip_y ? -1 : 1) * (ptrdiff_t)(w * pb);
  const unsigned char* start = in + (flip_x ? w - 1 : 0) * pb + (size_t)(flip_y ? h - 1 : 0) * w * pb;
  const ptrdiff_t step = swap ? dy : dx, rowstep = swap ? dx : dy;
  std::vector<unsigned char> out((size_t)nw * nh * pb);
  unsigned char* dst = out.data();
  for (unsigned y = 0; y < nh; y++) {
    const unsigned char* src = start + rowstep * (ptrdiff_t)y;
    if (pb == 4) {
      for (unsigned x = 0; x < nw; x++) memcpy(dst + (size_t)x * 4, src + step * (ptrdiff_t)x, 4);
    } else {
      for (unsigned x = 0; x < nw; x++) memcpy(dst + (size_t)x * 8, src + step * (ptrdiff_t)x, 8);
    }
    dst += nw * pb;
  }
  *out_w = nw;
  *out_h = nh;
  return out;
}

/* A file whose image can be stored in a different orientation. */
struct PNGOrientCtx {
  std::vector<unsigned char> png;
  ChunkList chunks[3];
  ExifPosition exif;
  unsigned w = 0, h = 0, bitdepth = 8;
  size_t pixelbytes = 4;
  unsigned char* image = 0;

  PNGOrientCtx() {}
  PNGOrientCtx(const PNGOrientCtx&) = delete;
  ~PNGOrientCtx() { free(image); }

  bool Load(const char* Infile) {
    std::vector<std::string> names[3];
    if (lodepng::load_file(png, Infile) || IsAPNG(png) || lodepng::getChunks(names, chunks, png)) return false;
    exif = FindOrientation(chunks);
    return true;
  }

  bool Decode() {
    lodepng::State inspect;
    if (lodepng_inspect(&w, &h, &inspect, png.data(), png.size())) return false;
    bitdepth = inspect.info_png.color.bitdepth == 16 ? 16 : 8;
    pixelbytes = bitdepth / 2;
    size_t size;
    return !lodepng::decode(&image, size, w, h, png.data(), png.size(), LCT_RGBA, bitdepth);
  }

  /* Encodes the image turned by t, with the orientation *final_tag that makes it
     display as before. */
  bool Encode(unsigned t, unsigned* final_tag, std::vector<unsigned char>* result) const;
};

bool PNGOrientCtx::Encode(unsigned t, unsigned* final_tag, std::vector<unsigned char>* result) const {
  const unsigned tag = OrientCompose(exif.tag, OrientInverse(t));
  *final_tag = tag;
  /* A second eXIf chunk is not allowed, and adding the tag to an existing one
     would need a new directory. */
  if (exif.have_exif && !exif.chunk && tag != 1) return false;

  unsigned nw, nh;
  const std::vector<unsigned char> pixels = OrientPixels(image, w, h, pixelbytes, t, &nw, &nh);

  lodepng::State state;
  state.encoder.zlibsettings.custom_deflate = FastDeflate;
  state.encoder.auto_convert = 1;
  state.encoder.quiet = 1;
  state.encoder.color_family = ECTColorFamily(chunks, png[25]);
  state.info_raw.bitdepth = bitdepth;
  state.div = 3;
  LodePNGPaletteSettings pal;
  pal.order = LPOS_NONE;
  pal.dedup = 0;
  lodepng_color_mode_init(&state.out_mode);
  unsigned error = lodepng::encode(*result, pixels.data(), pixels.size(), nw, nh, state, pal);
  lodepng_color_mode_cleanup(&state.out_mode);
  if (error) return false;

  unsigned char* check = 0;
  size_t checksize = 0;
  unsigned cw, ch;
  error = lodepng::decode(&check, checksize, cw, ch, result->data(), result->size(), LCT_RGBA, bitdepth);
  const bool same = !error && cw == nw && ch == nh && !memcmp(check, pixels.data(), pixels.size());
  free(check);
  if (!same) return false;

  ChunkList newchunks[3];
  for (int loc = 0; loc < 3; loc++) newchunks[loc] = chunks[loc];
  const ExifPosition pos = FindOrientation(newchunks);
  if (pos.chunk) {
    SetExifOrientation(*pos.chunk, pos.value_off, tag);
  } else if (tag != 1) {
    newchunks[0].push_back(OrientationChunk(tag));
  }
  if (t > 4) {
    /* The horizontal and vertical resolution change places too. */
    for (int loc = 0; loc < 3; loc++) {
      for (std::vector<unsigned char>& c : newchunks[loc]) {
        if (c.size() != 21 || !lodepng_chunk_type_equals(c.data(), "pHYs")) continue;
        std::vector<unsigned char> d(c.begin() + 8, c.end() - 4);
        std::swap_ranges(d.begin(), d.begin() + 4, d.begin() + 4);
        BuildChunk(c, "pHYs", d);
      }
    }
  }
  lodepng::insertChunks(*result, newchunks);
  return true;
}

int PNGAutorotate(const char* Infile) {
  PNGOrientCtx ctx;
  if (!ctx.Load(Infile)) return -1;
  if (ctx.exif.tag == 1) return 1;
  unsigned tag;
  std::vector<unsigned char> result;
  if (!ctx.Decode() || !ctx.Encode(ctx.exif.tag, &tag, &result)) return -1;
  return ReplaceFile(Infile, result.data(), result.size()) ? -1 : 0;
}

PNGOrientCtx* PNGOrientOpen(const char* Infile, unsigned* order, unsigned* tag, unsigned threads) {
  PNGOrientCtx* ctx = new PNGOrientCtx();
  if (!ctx->Load(Infile) || !ctx->Decode()) {
    delete ctx;
    return 0;
  }
  *tag = ctx->exif.tag;

  size_t score[9];
  RunJobs(8, threads, [&](size_t i) {
    unsigned nw, nh;
    const std::vector<unsigned char> pixels = OrientPixels(ctx->image, ctx->w, ctx->h, ctx->pixelbytes, i + 1, &nw, &nh);
    score[i + 1] = ImageScorer(9).Score(pixels.data(), nw * ctx->pixelbytes, nh, ctx->pixelbytes);
  });
  for (unsigned i = 0; i < 8; i++) order[i] = i + 1;
  std::stable_sort(order, order + 8, [&](unsigned a, unsigned b) {return score[a] < score[b];});
  return ctx;
}

void PNGOrientClose(PNGOrientCtx* ctx) { delete ctx; }

int PNGWriteOriented(PNGOrientCtx* ctx, unsigned t, unsigned* final_tag, std::string* tempfile) {
  std::vector<unsigned char> result;
  if (!ctx->Encode(t, final_tag, &result)) return -1;
  *tempfile = WriteTempFile(".png", result.data(), result.size());
  return tempfile->empty() ? -1 : 0;
}

int PNGSetOrientation(const char* Infile, unsigned tag) {
  std::vector<unsigned char> png;
  std::vector<std::string> names[3];
  ChunkList chunks[3];
  if (lodepng::load_file(png, Infile) || lodepng::getChunks(names, chunks, png)) return -1;

  const ExifPosition pos = FindOrientation(chunks);
  if (pos.tag == tag) return 1;
  if (pos.have_exif || png.size() < 33) return -1;
  const std::vector<unsigned char> chunk = OrientationChunk(tag);
  png.insert(png.begin() + 33, chunk.begin(), chunk.end());
  return ReplaceFile(Infile, png.data(), png.size()) ? -1 : 0;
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
static void RecompressChunks(ChunkList chunks[3], const ZopfliPNGOptions* png_options) {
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
void ECTRecompressChunks(ChunkList chunks[3], const ECTOptions& Options) {
  ZopfliPNGOptions png_options(Options);
  RecompressChunks(chunks, &png_options);
}

/* Decodes a PNG and encodes it with one filter strategy. filters holds the filter
   types of the rows for strategy 6, and the initial population for strategy 14.
   Stores the filter types of the result in *new_filters. */
static unsigned EncodeTrial(const char* Infile, const std::vector<unsigned char>& origpng, const ZopfliPNGOptions& png_options, int filter,
                            const std::vector<unsigned char>& filters, std::vector<unsigned char>* resultpng, std::vector<unsigned char>* new_filters) {
  unsigned char* image = 0;
  size_t imagesize = 0;
  unsigned w, h;
  lodepng::State inputstate;

  unsigned error = lodepng::decode(&image, imagesize, w, h, inputstate, &origpng[0], origpng.size());
  const bool bit16 = !error && inputstate.info_png.color.bitdepth == 16;
  if (bit16) {
    free(image);
    image = 0;
    error = lodepng::decode(&image, imagesize, w, h, &origpng[0], origpng.size(), LCT_RGBA, 16);
  }
  if (error) {
    free(image);
    fprintf(stderr, "%s decoding error %i: %s\n", Infile, error, lodepng_error_text(error));
    return error;
  }
  if (png_options.lossy_transparent && lodepng_can_have_alpha(&inputstate.info_png.color)) {
    if (bit16) CleanTransparent16(image, (size_t)w * h);
    else CleanTransparent(image, w, h, filter < 5 ? filter : 1);
  }

  error = TryOptimize(image, imagesize, w, h, bit16, inputstate, &png_options, resultpng, filter, filters);
  free(image);
  if (error) {
    fprintf(stderr, "%s encoding error %u: %s\n", Infile, error, lodepng_error_text(error));
    return error;
  }
  lodepng::getFilterTypes(*new_filters, *resultpng);
  return 0;
}

/* Gets the chunks that belong in the result, with zlib streams recompressed. With
   -strip only the animation chunks of an APNG are kept: dropping them would turn
   it into a still image. */
static void CarriedChunks(const std::vector<unsigned char>& origpng, const ZopfliPNGOptions& png_options, ChunkList chunks[3]) {
  if (png_options.strip && !png_options.keep_color) return;
  std::vector<std::string> names[3];
  lodepng::getChunks(names, chunks, origpng);
  if (png_options.strip) {
    for (int i = 0; i < 3; i++) {
      ChunkList kept;
      for (size_t j = 0; j < names[i].size(); j++) {
        if (names[i][j] == "acTL" || names[i][j] == "fcTL" || names[i][j] == "fdAT") kept.push_back(chunks[i][j]);
      }
      chunks[i].swap(kept);
    }
  } else {
    RecompressChunks(chunks, &png_options);
  }
}

/* The original without its metadata and with a single IDAT chunk. Beats a new
   encode if a stronger encoder made the file. */
static std::vector<unsigned char> KeepImageData(const std::vector<unsigned char>& origpng) {
  std::vector<unsigned char> result(origpng.begin(), origpng.begin() + 8), idat, chunk;
  const unsigned char* end = origpng.data() + origpng.size();
  for (const unsigned char* p = origpng.data() + 8; end - p >= 12; p = lodepng_chunk_next_const(p, end)) {
    const size_t length = lodepng_chunk_length(p);
    if (length > (size_t)(end - p) - 12) break;
    if (lodepng_chunk_type_equals(p, "IDAT")) {
      idat.insert(idat.end(), p + 8, p + 8 + length);
    } else if (lodepng_chunk_type_equals(p, "IHDR") || lodepng_chunk_type_equals(p, "PLTE") || lodepng_chunk_type_equals(p, "tRNS")) {
      result.insert(result.end(), p, p + length + 12);
    } else if (lodepng_chunk_type_equals(p, "IEND")) {
      break;
    }
  }
  BuildChunk(chunk, "IDAT", idat);
  result.insert(result.end(), chunk.begin(), chunk.end());
  BuildChunk(chunk, "IEND", {});
  result.insert(result.end(), chunk.begin(), chunk.end());
  return result;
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

int VerifyAndReplace(const char* Infile, const std::vector<unsigned char>& origpng, const std::vector<unsigned char>& resultpng, bool ignore_hidden) {
  if (!SamePixels(origpng, resultpng, ignore_hidden)) {
    fprintf(stderr, "%s: optimized PNG does not decode to the original image, result discarded\n", Infile);
    return -1;
  }
  return ReplaceFile(Infile, resultpng.data(), resultpng.size()) ? -1 : 0;
}

struct PNGTrial {
  ZopfliPNGOptions options;
  int filter;
  std::vector<unsigned char> result;
  std::vector<unsigned char> filters;
  unsigned error;
};

int StripPNG(const char* Infile, const ECTOptions& Options) {
  std::vector<unsigned char> origpng;
  if (lodepng::load_file(origpng, Infile) || origpng.size() < 8) return -1;
  ZopfliPNGOptions o(Options);
  o.strip = true;
  o.keep_color = IsAPNG(origpng);
  ChunkList chunks[3];
  CarriedChunks(origpng, o, chunks);
  std::vector<unsigned char> result = KeepImageData(origpng);
  lodepng::insertChunks(result, chunks);
  if (result.size() >= origpng.size()) return 1;
  return VerifyAndReplace(Infile, origpng, result, false);
}

int Zopflipng(const char* Infile, const ECTOptions& Options, const std::vector<int>& strategies, bool preselect, unsigned threads, std::vector<unsigned char>& filter_bank) {
  std::vector<unsigned char> origpng;
  if (lodepng::load_file(origpng, Infile)) {
    fprintf(stderr, "Could not load PNG %s\n", Infile);
    return -1;
  }
  if (origpng.size() < 33) {
    fprintf(stderr, "%s: not a PNG file\n", Infile);
    return -1;
  }
  /* APNG: fdAT frames are raw filtered scanlines in the original color mode and
     may composite over frame 0, so the color type, bit depth, palette and
     interlacing must not be converted, and fully transparent pixels of the
     default image must not be altered. This holds with -strip too, which keeps
     the animation. */
  const bool apng = IsAPNG(origpng);
  const bool genetic = strategies[0] == LFS_GENETIC;

  /* These are the same for every trial. */
  ZopfliPNGOptions base(Options);
  base.keep_color = apng;
  ChunkList chunks[3];
  CarriedChunks(origpng, base, chunks);
  base.color_family = ECTColorFamily(chunks, origpng[25]);

  std::vector<PNGTrial> trials;
  for (int filter : strategies) {
    ZopfliPNGOptions o(base);
    o.lossy_transparent = !Options.Strict && filter != LFS_PREDEFINED && !apng;
    /* The genetic search ranks candidates with a cut-down deflate, and which
       tuning of it ranks them best depends on the file: over 18 mixed files
       each of the three wins on some and none dominates. */
    for (o.ga_scorer_variant = 0; o.ga_scorer_variant < (genetic ? 3u : 1u); o.ga_scorer_variant++) {
      trials.push_back({o, filter, {}, {}, 1});
    }
  }

  std::vector<unsigned char> filters;
  if (genetic || std::count(strategies.begin(), strategies.end(), LFS_PREDEFINED)) {
    lodepng::getFilterTypes(filters, origpng);
    if (filters.empty()) {
      fprintf(stderr, "%s: Could not load PNG filters\n", Infile);
      return -1;
    }
  }
  if (genetic) {
    /* Start from the filters of the file, those of the earlier trials as far as
       there is room, and random ones. */
    const size_t h = filters.size();
    lodepng::State state;
    filters.resize(h * state.encoder.ga.population_size);
    const size_t used = h + std::min(filter_bank.size(), filters.size() - h);
    std::copy(filter_bank.begin(), filter_bank.begin() + (used - h), filters.begin() + h);
    if (used < filters.size()) lodepng::randomFilter(&filters[used], filters.size() - used);
  }

  if (preselect && trials.size() > 1) {
    /* A quick encode ranks the strategies well enough to drop those that lose
       clearly. Running both on 82 images saved 0.25% for 1.58 times the CPU
       time of one; dropping the ones that are 1% behind saves 0.22% for 1.19
       times. */
    std::vector<PNGTrial> quick(trials);
    RunJobs(quick.size(), threads, [&](size_t i) {
      PNGTrial& t = quick[i];
      t.options.Mode = 2;
      t.options.multithreading = 0;
      t.options.iterations = t.options.ultra = UINT_MAX;
      t.options.stagnations = t.options.extreme = 0;
      t.error = EncodeTrial(Infile, origpng, t.options, t.filter, filters, &t.result, &t.filters);
    });
    size_t best = SIZE_MAX;
    for (const PNGTrial& t : quick) {
      if (!t.error) best = std::min(best, t.result.size());
    }
    size_t kept = 0;
    for (size_t i = 0; i < quick.size(); i++) {
      if (!quick[i].error && quick[i].result.size() <= best + best / 100) trials[kept++] = trials[i];
    }
    if (!kept) return -1;
    trials.erase(trials.begin() + kept, trials.end());
  }

  /* Brute force takes the longest by far, so it goes first. */
  std::vector<PNGTrial*> order;
  for (PNGTrial& t : trials) order.push_back(&t);
  std::stable_partition(order.begin(), order.end(), [](PNGTrial* t) {return t->filter == LFS_BRUTE_FORCE;});
  /* The passes of the genetic search use all threads themselves. */
  const unsigned workers = genetic ? 1 : std::min(threads, (unsigned)trials.size());
  RunJobs(order.size(), workers, [&](size_t i) {
    PNGTrial& t = *order[i];
    t.options.threads = threads / workers;
    if (workers > 1) t.options.multithreading = 0;
    t.error = EncodeTrial(Infile, origpng, t.options, t.filter, filters, &t.result, &t.filters);
  });

  PNGTrial* best = 0;
  for (PNGTrial& t : trials) {
    if (t.error) continue;
    if (!genetic) filter_bank.insert(filter_bank.end(), t.filters.begin(), t.filters.end());
    if (!best || t.result.size() < best->result.size()) best = &t;
  }
  if (!best) return -1;

  bool ignore_hidden = best->options.lossy_transparent;
  std::vector<unsigned char> kept = KeepImageData(origpng);
  if (kept.size() < best->result.size()) {
    best->result.swap(kept);
    ignore_hidden = false;
  }
  lodepng::insertChunks(best->result, chunks);
  if (best->result.size() >= origpng.size()) return 1;
  return VerifyAndReplace(Infile, origpng, best->result, ignore_hidden);
}
