#ifndef FORMATS_ZIP_H_
#define FORMATS_ZIP_H_

#include "../main.h"

class Zip {
 public:
  explicit Zip(void* p, size_t s) : fp_(static_cast<uint8_t*>(p)), size_(s) {}

  // On unrecoverable container errors (EOCD/central directory unusable) sets
  // *hard_error to nonzero and returns the unchanged size. |depth| is the
  // current zip nesting level (see ECT_MAX_ZIP_DEPTH).
  size_t Leanify(const ECTOptions& Options, size_t* files, int* hard_error, unsigned depth);
  uint32_t RecompressFile(unsigned char* data, uint32_t size, uint32_t size_leanified, std::string filename, const ECTOptions& Options, unsigned depth);

  static const uint8_t header_magic[4];

protected:
  // pointer to the file content
  uint8_t* fp_;
  // size of the file
  size_t size_;
};

#endif  // FORMATS_ZIP_H_
