//
//  modesearch.h
//  Efficient Compression Tool
//
//  Finds the best color mode for an image.
//

#ifndef ECT_PNG_MODESEARCH_H_
#define ECT_PNG_MODESEARCH_H_

#include <cstddef>
#include <cstdint>
#include <vector>

#include "color.h"

namespace png {

/* An ICC profile only applies to either gray or color images. */
enum ColorFamily { ANY_COLORS, ONLY_GRAY, NOT_GRAY };

struct ModeSearch {
  ColorFamily family = ANY_COLORS;
  /* Only compare whether filters help for this color mode, if there is one. */
  const ColorMode* fixed = 0;
  /* The number of palette orders to compare. */
  unsigned orders = 8;
  /* For images with more pixels, only some of the rows are compressed to compare the modes. */
  size_t maxpixels = SIZE_MAX;
  unsigned threads = 1;
};

struct RankedMode {
  ColorMode mode;
  bool filtered;
  size_t size;  // an estimate, with PLTE and tRNS
};

/* Whether a palette is possible for the image. */
bool CanUsePalette(const ColorStats& stats, ColorFamily family);
/* The palette with all colors in the order in which they first occur. */
ColorMode GetPaletteMode(const ColorStats& stats);
/* The smallest color mode without a palette. use_key allows ColorMode::key. */
ColorMode GetDirectMode(const ColorStats& stats, ColorFamily family, bool use_key);

/* Chooses a color mode by simple rules. A palette is used if the image has at least factor pixels
   for each byte of it. */
ColorMode GetSimpleMode(const ColorStats& stats, size_t w, size_t h, unsigned factor, ColorFamily family);

/* Compares ways to store an image: color types, bit depths and orders of the palette, each
   with and without filters. Returns them with the most promising ones first. The pixels are
   RGBA with 8 or 16 bits per channel. */
std::vector<RankedMode> RankColorModes(const unsigned char* pixels, unsigned w, unsigned h, unsigned depth, const ModeSearch& search);

}  // namespace png

#endif /* ECT_PNG_MODESEARCH_H_ */
