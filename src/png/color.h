//
//  color.h
//  Efficient Compression Tool
//
//  The ways to store pixels in PNG images, and conversion between them.
//

#ifndef ECT_PNG_COLOR_H_
#define ECT_PNG_COLOR_H_

#include <cstddef>
#include <cstdint>
#include <vector>

namespace png {

typedef std::vector<unsigned char> Bytes;

/* The values are those in PNG files. */
enum ColorType { GRAY = 0, RGB = 2, PALETTE = 3, GRAY_ALPHA = 4, RGBA = 6 };

struct ColorMode {
  ColorType type = RGBA;
  unsigned depth = 8;  // bits per channel
  Bytes palette;       // 4 bytes for each color: RGBA
  /* For GRAY and RGB: whether pixels with the color in key are transparent. GRAY only
     uses the first value. */
  bool has_key = false;
  unsigned short key[3] = {0, 0, 0};

  ColorMode() {}
  ColorMode(ColorType t, unsigned d) : type(t), depth(d) {}

  unsigned Channels() const { return type == RGB ? 3 : type == RGBA ? 4 : type == GRAY_ALPHA ? 2 : 1; }
  unsigned PixelBits() const { return Channels() * depth; }
  /* At least 1, like the distance to the pixel on the left that filters use. */
  unsigned PixelBytes() const { return (PixelBits() + 7) / 8; }
  /* Rows of pixels always end at a full byte. */
  size_t RowBytes(size_t w) const { return (w * PixelBits() + 7) / 8; }
  size_t NumColors() const { return palette.size() / 4; }

  bool operator==(const ColorMode& other) const;
  bool operator!=(const ColorMode& other) const { return !(*this == other); }
};

/* A small hash table for the colors of a palette. */
class ColorTable {
 public:
  /* The number that a color was added with, or -1. */
  int Find(uint32_t color) const { return entries_[Slot(color)].number; }
  /* Adds a color with this number, if it does not exist yet. There can be up to 257. */
  bool Add(uint32_t color, int number);

 private:
  enum { SIZE = 1024 };
  struct Entry { uint32_t color = 0; int number = -1; };
  unsigned Slot(uint32_t color) const {
    unsigned slot = color * 0x9E3779B1u >> 22;
    while (entries_[slot].number >= 0 && entries_[slot].color != color) slot = (slot + 1) % SIZE;
    return slot;
  }
  Entry entries_[SIZE];
};

/* Converts an image. Either to is RGBA, or from is RGBA with at least the depth of to. Colors
   that are not in the palette of to become the first one. */
void Convert(const unsigned char* in, const ColorMode& from, unsigned char* out, const ColorMode& to, size_t w, size_t h);

/* Pixels in RGBA. */
struct PixelRange {
  const unsigned char* pixels;
  size_t count;
};

/* What a color mode has to support. */
struct ColorStats {
  unsigned depth = 1;        // less than 8 is only possible if there are no colors
  bool colored = false;      // not only shades of gray
  bool transparent = false;  // not all pixels are opaque
  /* Whether ColorMode::key can stand for all of the transparency, for any depth. */
  bool has_key = false;
  unsigned short key[3] = {0, 0, 0};
  /* Up to 257, or 0 if the depth is 16. */
  size_t numcolors = 0;
  Bytes palette;             // the first 256 colors
};

/* depth is that of the pixels, 8 or 16. */
ColorStats GetColorStats(const std::vector<PixelRange>& images, unsigned depth);

}  // namespace png

#endif /* ECT_PNG_COLOR_H_ */
