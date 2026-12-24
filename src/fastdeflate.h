//
//  fastdeflate.h
//  Efficient Compression Tool
//

#ifndef ECT_FASTDEFLATE_H_
#define ECT_FASTDEFLATE_H_

#include <cstdlib>
#include <vector>

#include "libdeflate/libdeflate.h"

/* Compresses to a raw deflate stream with libdeflate, which is much faster than the
   deflate code of ECT. level is 1 to 12. */
inline std::vector<unsigned char> FastDeflate(const unsigned char* in, size_t size, int level) {
  struct libdeflate_compressor* compressor = libdeflate_alloc_compressor(level);
  if (!compressor) exit(1);
  std::vector<unsigned char> out(libdeflate_deflate_compress_bound(compressor, size));
  out.resize(libdeflate_deflate_compress(compressor, in, size, out.data(), out.size()));
  libdeflate_free_compressor(compressor);
  return out;
}

#endif /* ECT_FASTDEFLATE_H_ */
