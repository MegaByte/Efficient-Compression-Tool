//
//  imagescore.h
//  Efficient Compression Tool
//

#ifndef ECT_IMAGESCORE_H_
#define ECT_IMAGESCORE_H_

#include <cstdlib>
#include <vector>

#include "libdeflate/libdeflate.h"
#include "lodepng/lodepng.h"

/* Estimates how well images compress, to rank variants of one that would take too
   long to encode properly. Not safe to share between threads. */
class ImageScorer {
 public:
  explicit ImageScorer(int level) : compressor_(libdeflate_alloc_compressor(level)) {
    if (!compressor_) exit(1);
  }
  ~ImageScorer() { libdeflate_free_compressor(compressor_); }
  ImageScorer(const ImageScorer&) = delete;
  ImageScorer& operator=(const ImageScorer&) = delete;

  /* Returns a size in bytes. */
  size_t Score(const unsigned char* pixels, size_t linebytes, size_t h, size_t pixelbytes) {
    filtered_.resize((linebytes + 1) * h);
    lodepng_filter_minsum(filtered_.data(), pixels, linebytes, h, pixelbytes);
    const size_t bound = libdeflate_deflate_compress_bound(compressor_, filtered_.size());
    if (packed_.size() < bound) packed_.resize(bound);
    return libdeflate_deflate_compress(compressor_, filtered_.data(), filtered_.size(), packed_.data(), packed_.size());
  }

 private:
  struct libdeflate_compressor* compressor_;
  std::vector<unsigned char> filtered_;
  std::vector<unsigned char> packed_;
};

#endif /* ECT_IMAGESCORE_H_ */
