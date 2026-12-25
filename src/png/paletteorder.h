//
//  paletteorder.h
//  Efficient Compression Tool
//
//  Finds good orders for the colors of a palette.
//

#ifndef ECT_PNG_PALETTEORDER_H_
#define ECT_PNG_PALETTEORDER_H_

#include <cstddef>
#include <cstdint>
#include <vector>

#include "color.h"

namespace png {

typedef std::vector<unsigned char> Order;  // the old index for each new one

/* What the methods need to know about an image. */
struct PaletteStats {
  /* indexes has one byte for each pixel. This keeps pointers to it and to mode. */
  PaletteStats(const ColorMode& mode, const unsigned char* indexes, size_t w, size_t h);

  size_t n;
  const unsigned char* palette;  // RGBA
  bool transparent;              // whether there is alpha
  const unsigned char* indexes;
  size_t w, h;
  std::vector<uint32_t> count;   // how often each color occurs
  /* How often two colors are adjacent, as a symmetric matrix. In the second one, diagonal
     neighbors count half as much as the others. */
  std::vector<uint32_t> adjacent, with_diagonal;

  const unsigned char* color(size_t i) const { return palette + i * 4; }
};

/* Returns up to count different orders, the ones that are the most likely to be good first. */
std::vector<Order> MakeOrders(const PaletteStats& stats, size_t count, bool gray);

/* Another list of orders, which combines each of several methods with different criteria. The ones
   in it are worse on average, but any of them can be the best one for an image. The last three are
   genetic searches, which take hundreds of times longer than the others. Some only make a
   difference if there is alpha. */
enum { kNumVariedOrders = 135 };
bool VariedOrderNeedsAlpha(unsigned number);
Order MakeVariedOrder(const PaletteStats& stats, unsigned number, unsigned threads);

}  // namespace png

#endif /* ECT_PNG_PALETTEORDER_H_ */
