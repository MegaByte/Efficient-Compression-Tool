//
//  hidden.cpp
//  Efficient Compression Tool
//

#include "hidden.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "../unaligned.h"

namespace png {

namespace {

unsigned char Paeth(int a, int b, int c) {
  const int pa = abs(b - c), pb = abs(a - c), pc = abs(a + b - 2 * c);
  return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

/* Finds a color that no visible pixel has. Shades of gray come first, because they do not
   need a color image. Returns false if there is none. */
bool FindUnusedColor(const Bytes& pixels, unsigned char* color) {
  bool usedgray[256] = {false};
  for (size_t i = 0; i < pixels.size(); i += 4) {
    if (pixels[i + 3] && pixels[i] == pixels[i + 1] && pixels[i] == pixels[i + 2]) usedgray[pixels[i]] = true;
  }
  const bool* const unused = std::find(usedgray, usedgray + 256, false);
  if (unused != usedgray + 256) {
    memset(color, unused - usedgray, 3);
    return true;
  }
  std::vector<bool> used(1 << 24);
  for (size_t i = 0; i < pixels.size(); i += 4) {
    if (pixels[i + 3]) used[pixels[i] | pixels[i + 1] << 8 | pixels[i + 2] << 16] = true;
  }
  unsigned value = 0;
  while (value < 0xffffff && used[value]) value++;
  for (int k = 0; k < 3; k++) color[k] = value >> 8 * k;
  return !used[value];
}

/* The same for shades of gray with 16 bits. */
bool FindUnusedGray(const Bytes& pixels, unsigned char* color) {
  std::vector<bool> used(65536);
  for (size_t i = 0; i < pixels.size(); i += 8) {
    const unsigned char* p = &pixels[i];
    if ((p[6] || p[7]) && !memcmp(p, p + 2, 4)) used[p[0] << 8 | p[1]] = true;
  }
  /* Prefer values that also exist with 8 bits. */
  unsigned value = 0;
  while (value < 0xffff && used[value]) value += 0x0101;
  if (used[value]) {
    for (value = 0; value < 0xffff && used[value];) value++;
  }
  for (int k = 0; k < 6; k += 2) {
    color[k] = value >> 8;
    color[k + 1] = value & 255;
  }
  return !used[value];
}

inline bool IsGray(const unsigned char* color) { return color[0] == color[1] && color[0] == color[2]; }

/* Whether all visible pixels are shades of gray. */
bool IsGray(const Bytes& pixels) {
  for (size_t i = 0; i < pixels.size(); i += 4) {
    if (pixels[i + 3] && !IsGray(&pixels[i])) return false;
  }
  return true;
}

/* Returns the number of colors if all hidden pixels have the same, or 257 if there are more. */
size_t CountColors(const Bytes& pixels) {
  ColorTable table;
  int count = 0;
  uint32_t last = pixels[3] ? 0 : 1;
  for (size_t i = 0; i < pixels.size() && count <= 256; i += 4) {
    const uint32_t color = pixels[i + 3] ? ECTLoadU32(&pixels[i]) : 0;
    if (color != last) count += table.Add(color, count);
    last = color;
  }
  return count;
}

/* Copies colors from the nearest visible pixel on the right, or else on the left. */
void CleanForSub(unsigned char* row, size_t w) {
  unsigned char color[4] = {0, 0, 0, 0};
  for (size_t x = w; x-- && !color[3];) memcpy(color, row + x * 4, 4);
  if (!color[3]) memset(color, 0, 4);
  for (size_t x = w; x--;) {
    unsigned char* p = row + x * 4;
    if (p[3]) memcpy(color, p, 4);
    else memcpy(p, color, 3);
  }
}

/* Sets the colors to those of another row. */
void CopyColors(const unsigned char* from, unsigned char* row, size_t w) {
  for (size_t i = 0; i < w * 4; i += 4) {
    if (!row[i + 3]) memcpy(row + i, from + i, 3);
  }
}

void SetHiddenPixels(Bytes* pixels, unsigned depth, const unsigned char* color) {
  const size_t pixel = depth / 2, alpha = pixel / 4 * 3;
  if (depth == 8) {
    const unsigned char hidden[4] = {color[0], color[1], color[2], 0};
    const uint32_t value = ECTLoadU32(hidden);
    unsigned char* const p = pixels->data();
    for (size_t i = 0, size = pixels->size(); i < size; i += 4) ECTStoreU32(p + i, p[i + 3] ? ECTLoadU32(p + i) : value);
    return;
  }
  for (size_t i = 0; i < pixels->size(); i += pixel) {
    unsigned char* p = &(*pixels)[i];
    if (!p[alpha] && !p[pixel - 1]) memcpy(p, color, alpha);
  }
}

}  // namespace

bool HasHiddenPixels(const Bytes& pixels, unsigned depth) {
  const size_t pixel = depth / 2;
  if (depth == 8) {
    const unsigned char* const p = pixels.data();
    for (size_t i = 0; i < pixels.size();) {
      bool hidden = false;
      for (const size_t end = std::min(pixels.size(), i + 256); i < end; i += 4) hidden |= !p[i + 3];
      if (hidden) return true;
    }
    return false;
  }
  for (size_t i = 0; i < pixels.size(); i += pixel) {
    if (!pixels[i + pixel - 1] && !pixels[i + pixel / 4 * 3]) return true;
  }
  return false;
}

void ClearHiddenPixels(Bytes* pixels, unsigned depth) {
  const unsigned char black[6] = {0};
  SetHiddenPixels(pixels, depth, black);
}

void CleanHiddenPixels(Bytes* pixels, unsigned depth, size_t w, size_t h, unsigned type, size_t maxcolors, bool keep_gray) {
  const size_t pixel = depth / 2, alpha = pixel / 4 * 3;
  /* A color can only stand for transparency if nothing is partly transparent. */
  bool key_possible = true;
  for (size_t i = 0; i < pixels->size() && key_possible; i += pixel) {
    const unsigned char* p = &(*pixels)[i];
    key_possible = p[alpha] == p[pixel - 1] && (p[alpha] == 0 || p[alpha] == 255);
  }
  unsigned char color[6] = {0};
  bool key = key_possible && (depth == 16 ? FindUnusedGray(*pixels, color) : FindUnusedColor(*pixels, color));
  if (key && keep_gray && depth == 8 && !IsGray(color) && IsGray(*pixels)) key = false;
  if (!key) memset(color, 0, sizeof(color));
  /* In a palette, each different color would take space. */
  if (key || !type || depth == 16 || CountColors(*pixels) <= maxcolors) {
    SetHiddenPixels(pixels, depth, color);
    return;
  }

  const size_t rowbytes = w * 4;
  const Bytes zeros(rowbytes);
  unsigned char* first = pixels->data();
  unsigned char* last = first + (h - 1) * rowbytes;
  if (type == 1) {
    for (unsigned char* row = first; row <= last; row += rowbytes) CleanForSub(row, w);
  } else if (type == 2) {
    /* The nearest visible pixel below, or else above. */
    CopyColors(zeros.data(), first, w);
    for (unsigned char* row = first + rowbytes; row <= last; row += rowbytes) CopyColors(row - rowbytes, row, w);
    for (size_t y = h - 1; y--;) CopyColors(first + (y + 1) * rowbytes, first + y * rowbytes, w);
  } else {
    /* What the filter predicts. */
    for (unsigned char* row = first; row <= last; row += rowbytes) {
      const unsigned char* above = row == first ? zeros.data() : row - rowbytes;
      for (size_t i = 0; i < rowbytes; i++) {
        if (row[i | 3]) {
          i |= 3;
          continue;
        }
        const int left = i < 4 ? 0 : row[i - 4], corner = i < 4 ? 0 : above[i - 4];
        if (i % 4 != 3) row[i] = type == 3 ? (left + above[i]) / 2 : Paeth(left, above[i], corner);
      }
    }
  }
}

}  // namespace png
