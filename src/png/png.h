//
//  png.h
//  Efficient Compression Tool
//
//  Reads and writes PNG files. Based on LodePNG by Lode Vandevenne, see png.cpp.
//

#ifndef ECT_PNG_PNG_H_
#define ECT_PNG_PNG_H_

#include <cstddef>
#include <cstring>
#include <functional>
#include <vector>

#include "color.h"
#include "filter.h"

namespace png {

/* The functions that return a const char* return 0 if everything is fine, and a message
   if not. */

extern const unsigned char kSignature[8];

/* --- Chunks --- */

/* Points to a chunk of a file. */
struct Chunk {
  const unsigned char* data;
  size_t size;  // of the data

  bool Is(const char* type) const { return !memcmp(data - 4, type, 4); }
  /* The whole chunk. */
  const unsigned char* begin() const { return data - 8; }
  const unsigned char* end() const { return data + size + 4; }
  /* Whether the checksum is right. */
  bool IsValid() const;
};

/* The chunks up to IEND, or up to the first one that is not complete. */
std::vector<Chunk> ReadChunks(const Bytes& png);
bool HasChunk(const Bytes& png, const char* type);

void AppendChunk(Bytes* out, const char* type, const unsigned char* data, size_t size);
inline void AppendChunk(Bytes* out, const char* type, const Bytes& data) { AppendChunk(out, type, data.data(), data.size()); }

unsigned Read32(const unsigned char* p);
void Append32(Bytes* out, unsigned value);

/* A complete chunk that is not part of a file. */
class StoredChunk {
 public:
  explicit StoredChunk(const Chunk& chunk) : bytes_(chunk.begin(), chunk.end()) {}
  StoredChunk(const char* type, const Bytes& data) { AppendChunk(&bytes_, type, data); }

  bool Is(const char* type) const { return !memcmp(&bytes_[4], type, 4); }
  const unsigned char* data() const { return &bytes_[8]; }
  size_t size() const { return bytes_.size() - 12; }
  const Bytes& bytes() const { return bytes_; }

 private:
  Bytes bytes_;
};

/* The chunks that do not depend on how an image is encoded. */
struct Metadata {
  typedef std::vector<StoredChunk> List;
  /* By position: before PLTE, between PLTE and IDAT, and after IDAT. */
  List lists[3];

  void Read(const Bytes& png);
  /* Returns the file with these chunks added. */
  Bytes AddTo(const Bytes& png) const;
  const StoredChunk* Find(const char* type) const;
};

/* --- Images --- */

struct Header {
  unsigned w = 0, h = 0;
  ColorMode mode;
  bool interlaced = false;
};

/* Reads only the IHDR chunk, so the mode has no palette and no key. */
const char* ReadHeader(const Bytes& png, Header* header);

/* Decodes an image to pixels in the color mode of the file. If filters is given, it receives
   the filter type of each row. For interlaced images, that is the type of the last pass with
   pixels in the row. */
const char* Decode(const Bytes& png, Header* header, Bytes* pixels, Bytes* filters = 0);

/* Decodes to RGBA, with 8 or 16 bits per channel. */
const char* DecodeRGBA(const Bytes& png, unsigned depth, Header* header, Bytes* pixels);

/* Decodes the contents of the IDAT chunks. */
const char* DecodeImage(const Header& header, const Bytes& idat, Bytes* pixels, Bytes* filters = 0);

struct EncoderSettings {
  FilterSettings filter;
  /* Whether the color of fully transparent pixels does not matter. Only has an effect for
     RGBA with 8 bits. */
  bool clean = false;
  /* Compresses to a raw deflate stream. It can append to the data, but has to remove that again. */
  std::function<Bytes(Bytes*)> deflate;
};

/* Converts pixels from one mode to that of the header, and filters them. The result is what an
   IDAT chunk contains before the compression. */
Bytes FilterPixels(const unsigned char* pixels, const ColorMode& from, const Header& header, const FilterSettings& settings, bool clean);

/* Encodes pixels in the mode from to the contents of an IDAT chunk. */
Bytes EncodeImage(const unsigned char* pixels, const ColorMode& from, const Header& header, const EncoderSettings& settings);

/* Adds the colors in a PLTE or tRNS chunk to a mode with the type and depth of the file. */
const char* ReadColors(const Chunk& chunk, ColorMode* mode);

/* Appends the PLTE and tRNS chunks that this mode needs. */
void AppendColors(Bytes* out, const ColorMode& mode);

/* Makes a file from the result of EncodeImage(). */
Bytes MakeFile(const Header& header, const Bytes& idat);

/* Decompresses a zlib stream. The size of the result has to be the given one. */
const char* Inflate(const unsigned char* data, size_t size, Bytes* out, size_t outsize);

/* Makes a zlib stream from a deflate stream and the data in it. */
Bytes MakeZlib(const Bytes& deflated, const unsigned char* data, size_t size);

}  // namespace png

#endif /* ECT_PNG_PNG_H_ */
