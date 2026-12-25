//
//  imagescore.h
//  Efficient Compression Tool
//

#ifndef ECT_PNG_IMAGESCORE_H_
#define ECT_PNG_IMAGESCORE_H_

#include <algorithm>
#include <vector>

#include "deflatesize.h"
#include "filter.h"

namespace png {

/* Estimates how well images compress, to rank variants of one that would take too long to encode
   properly. Not safe to share between threads. */
class ImageScorer {
 public:
  /* The size in bytes with this filter strategy. The rows of the image are linebytes long and pixels
     have pixelbytes. */
  size_t Score(const unsigned char* pixels, size_t linebytes, size_t h, size_t pixelbytes, FilterStrategy strategy = FILTER_SUM) {
    FilterSettings settings;
    settings.strategy = strategy;
    const size_t size = (linebytes + 1) * h;
    filtered_.resize(size + DeflateSize::kPadding);
    FilterImage({pixels, h, linebytes, pixelbytes, false}, settings, filtered_.data());
    estimate_.Start(filtered_.data());
    return estimate_.Finish(std::min<size_t>(size, DeflateSize::kMaxSize)) / 2048;
  }

 private:
  std::vector<unsigned char> filtered_;
  DeflateSize estimate_{{true, 4, 258, 32, 8}, 0};
};

}  // namespace png

#endif /* ECT_PNG_IMAGESCORE_H_ */
