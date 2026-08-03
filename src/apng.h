//
//  apng.h
//  Efficient Compression Tool
//
//  Full APNG optimization. See apng.cpp for what the system actually does.
//

#ifndef ECT_APNG_H
#define ECT_APNG_H

#include <vector>
#include "lodepng/lodepng.h"

/* Effort knobs for one frame encode, mirrored from ECTOptions at the call site
   so the APNG system does not have to know about ECTOptions. */
struct ECTFrameParams {
  unsigned Mode;
  unsigned multithreading;
  unsigned quiet;
  unsigned iterations;
  unsigned stagnations;
  unsigned ultra;
  /* Thread budget for the genetic filter finder, as in ZopfliPNGOptions. */
  unsigned threads;
  unsigned extreme;
  /* Let the filter search pick the hidden RGB of fully transparent pixels.
     lodepng ignores it unless the encoding colour mode is 8-bit RGBA. */
  unsigned clean_alpha;
  /* Replace an embedded ICC profile with the sRGB chunk when it is sRGB. */
  unsigned srgb_substitution;
  /* Keep the gAMA/cHRM an sRGB chunk makes redundant. */
  unsigned keep_srgb_hints;
};

/* Encode one frame's raw pixels as a standalone PNG with the colour mode
   pinned on both sides: no auto_convert and no palette search, because the
   APNG system has already picked a single mode for the whole animation and
   every frame's data stream has to be in it. Everything below the colour
   choice -- filter strategy, the genetic filter finder, zopfli, extreme
   racing -- is the same code the still-PNG encoder runs.
   `predefined_filters` is only read when filter == LFS_PREDEFINED/LFS_GENETIC.
   Returns a lodepng error code. */
unsigned ECTEncodeAPNGFrame(const unsigned char* raw, size_t rawsize, unsigned w, unsigned h,
                            const LodePNGColorMode* raw_mode, const LodePNGColorMode* png_mode,
                            const ECTFrameParams& p, int filter,
                            const unsigned char* predefined_filters,
                            std::vector<unsigned char>* out);

/* Rewrite the zlib-bearing ancillary chunks (iCCP, zTXt, iTXt) with zopfli and
   convert large tEXt to zTXt, whenever that makes them smaller. Same pass the
   still-PNG path runs over the chunks it carries across. */
void ECTRecompressChunks(std::vector<std::vector<unsigned char> > chunks[3], const ECTFrameParams& p);

/* Palette-order trials in measured-worth order. The table lives in
   zopflipng.cpp next to the still-PNG trial loop that motivated its ordering;
   the APNG system walks the same list to order a palette shared by every
   frame. k receives {order, priority, transparency, direction}. */
unsigned ECTPaletteTrialCount(void);
void ECTPaletteTrial(unsigned i, int k[4]);

struct APNGOptions {
  unsigned Mode;
  unsigned palette_sort;
  bool strip;
  bool strict;
  bool srgb_compat;
  bool allfilters;
  bool allfiltersbrute;
  bool allfilterscheap;
  bool genetic;
  /* --reuse: keep each frame's colour mode and per-row filters, so only the
     deflate stream is redone. Rules out re-deriving the frame layout. */
  bool reuse;
  unsigned multithreading;
  unsigned quiet;
  unsigned iterations;
  unsigned stagnations;
  unsigned ultra;
  /* Threads this file may use, already divided by any outer --mt-file pool. */
  unsigned threads;
  unsigned extreme;
};

enum {
  ECT_APNG_REPLACED = 0,  /* the file was rewritten, smaller */
  ECT_APNG_NOGAIN = 1,    /* nothing beat the input; the file is untouched */
  ECT_APNG_ERROR = -1,    /* the file could not be processed */
  ECT_APNG_NOT_APNG = 2   /* not an animation; the caller should fall back */
};

/* Cheap routing test: true if an acTL chunk precedes IDAT, which is what makes
   a PNG an animation. Reads only chunk headers, not the image data. */
bool ECTIsAnimatedPNG(const char* Infile);

int OptimizeAPNG(const char* Infile, const APNGOptions& opt);

#endif /*ECT_APNG_H*/
