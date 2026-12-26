//
//  png.cpp
//  Efficient Compression Tool
//
//  This is a heavily altered version of LodePNG, which has this license:
//
//  Copyright (c) 2005-2022 Lode Vandevenne
//
//  This software is provided 'as-is', without any express or implied
//  warranty. In no event will the authors be held liable for any damages
//  arising from the use of this software.
//
//  Permission is granted to anyone to use this software for any purpose,
//  including commercial applications, and to alter it and redistribute it
//  freely, subject to the following restrictions:
//
//      1. The origin of this software must not be misrepresented; you must not
//      claim that you wrote the original software. If you use this software
//      in a product, an acknowledgment in the product documentation would be
//      appreciated but is not required.
//
//      2. Altered source versions must be plainly marked as such, and must not be
//      misrepresented as being the original software.
//
//      3. This notice may not be removed or altered from any source
//      distribution.
//

#include "png.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>

#include "../libdeflate/libdeflate.h"
#include "deflatesize.h"

namespace png {

const unsigned char kSignature[8] = {137, 80, 78, 71, 13, 10, 26, 10};

namespace {

const size_t kMaxChunkSize = 0x7fffffff;

/* The images that an image is stored as. An interlaced one consists of up to 7 with some
   of the pixels, all others only of themselves. */
struct Pass {
  size_t x, y;    // the first pixel
  size_t dx, dy;  // the distance between pixels
  size_t w, h;
};

std::vector<Pass> GetPasses(const Header& header) {
  if (!header.interlaced) return {{0, 0, 1, 1, header.w, header.h}};
  static const unsigned char kAdam7[7][4] = {
    {0, 0, 8, 8}, {4, 0, 8, 8}, {0, 4, 4, 8}, {2, 0, 4, 4}, {0, 2, 2, 4}, {1, 0, 2, 2}, {0, 1, 1, 2}
  };
  std::vector<Pass> passes;
  for (const unsigned char* p : kAdam7) {
    if (header.w <= p[0] || header.h <= p[1]) continue;
    passes.push_back({p[0], p[1], p[2], p[3], (header.w - p[0] + p[2] - 1u) / p[2], (header.h - p[1] + p[3] - 1u) / p[3]});
  }
  return passes;
}

/* Copies w pixels between rows, from every instep-th position to every outstep-th one. The
   output has to be 0 before. */
void CopyPixels(const unsigned char* in, size_t inpos, size_t instep, unsigned char* out, size_t outpos, size_t outstep, size_t w, unsigned bits) {
  if (bits >= 8) {
    const unsigned bytes = bits / 8;
    for (size_t x = 0; x < w; x++) memcpy(out + (outpos + x * outstep) * bytes, in + (inpos + x * instep) * bytes, bytes);
    return;
  }
  const unsigned mask = (1u << bits) - 1;
  for (size_t x = 0; x < w; x++) {
    const size_t from = (inpos + x * instep) * bits, to = (outpos + x * outstep) * bits;
    const unsigned value = in[from / 8] >> (8 - bits - from % 8) & mask;
    out[to / 8] |= value << (8 - bits - to % 8);
  }
}

unsigned char Paeth(int a, int b, int c) {
  const int pa = abs(b - c), pb = abs(a - c), pc = abs(a + b - 2 * c);
  return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

/* Reverses the filter of a row whose pixels have this many bytes. above is the row above, or only zeros. */
template <unsigned bytewidth>
void Unfilter(unsigned type, const unsigned char* in, const unsigned char* above, unsigned char* out, size_t size) {
  unsigned char left[bytewidth] = {0}, corner[bytewidth] = {0};
  switch (type) {
    case 0:
      memcpy(out, in, size);
      break;
    case 1:
      for (size_t i = 0; i < size; i += bytewidth) {
        for (unsigned k = 0; k < bytewidth; k++) out[i + k] = left[k] = in[i + k] + left[k];
      }
      break;
    case 2:
      for (size_t i = 0; i < size; i++) out[i] = in[i] + above[i];
      break;
    case 3:
      for (size_t i = 0; i < size; i += bytewidth) {
        for (unsigned k = 0; k < bytewidth; k++) out[i + k] = left[k] = in[i + k] + (left[k] + above[i + k]) / 2;
      }
      break;
    default:
      for (size_t i = 0; i < size; i += bytewidth) {
        for (unsigned k = 0; k < bytewidth; k++) {
          out[i + k] = left[k] = in[i + k] + Paeth(left[k], above[i + k], corner[k]);
          corner[k] = above[i + k];
        }
      }
  }
}

void Unfilter(unsigned type, const unsigned char* in, const unsigned char* above, unsigned char* out, size_t size, size_t bytewidth) {
  switch (bytewidth) {
    case 1: return Unfilter<1>(type, in, above, out, size);
    case 2: return Unfilter<2>(type, in, above, out, size);
    case 3: return Unfilter<3>(type, in, above, out, size);
    case 4: return Unfilter<4>(type, in, above, out, size);
    case 6: return Unfilter<6>(type, in, above, out, size);
    default: return Unfilter<8>(type, in, above, out, size);
  }
}

bool IsValidMode(unsigned type, unsigned depth) {
  switch (type) {
    case GRAY: return depth == 1 || depth == 2 || depth == 4 || depth == 8 || depth == 16;
    case PALETTE: return depth == 1 || depth == 2 || depth == 4 || depth == 8;
    case RGB: case GRAY_ALPHA: case RGBA: return depth == 8 || depth == 16;
    default: return false;
  }
}

}  // namespace

unsigned Read32(const unsigned char* p) {
  return (unsigned)p[0] << 24 | (unsigned)p[1] << 16 | (unsigned)p[2] << 8 | p[3];
}

void Append32(Bytes* out, unsigned value) {
  for (int shift = 24; shift >= 0; shift -= 8) out->push_back(value >> shift & 255);
}

// ---------------------------------------------------------------------------
// Chunks
// ---------------------------------------------------------------------------

bool Chunk::IsValid() const { return Read32(data + size) == libdeflate_crc32(0, data - 4, size + 4); }

std::vector<Chunk> ReadChunks(const Bytes& png) {
  std::vector<Chunk> chunks;
  for (size_t pos = 8; pos <= png.size() && png.size() - pos >= 12;) {
    const Chunk chunk = {&png[pos + 8], Read32(&png[pos])};
    if (chunk.size > kMaxChunkSize || chunk.size > png.size() - pos - 12) break;
    chunks.push_back(chunk);
    if (chunk.Is("IEND")) break;
    pos += chunk.size + 12;
  }
  return chunks;
}

bool HasChunk(const Bytes& png, const char* type) {
  for (const Chunk& chunk : ReadChunks(png)) {
    if (chunk.Is(type)) return true;
  }
  return false;
}

void AppendChunk(Bytes* out, const char* type, const unsigned char* data, size_t size) {
  Append32(out, (unsigned)size);
  const size_t start = out->size();
  out->insert(out->end(), type, type + 4);
  out->insert(out->end(), data, data + size);
  Append32(out, libdeflate_crc32(0, &(*out)[start], size + 4));
}

void Metadata::Read(const Bytes& png) {
  int position = 0;
  for (const Chunk& chunk : ReadChunks(png)) {
    /* These depend on the color mode or, as Apple's iDOT, on the contents of IDAT. */
    static const char* const kEncoding[] = {"IHDR", "tRNS", "sBIT", "bKGD", "hIST", "iDOT", "IEND"};
    if (chunk.Is("PLTE")) position = 1;
    else if (chunk.Is("IDAT")) position = 2;
    else if (std::none_of(std::begin(kEncoding), std::end(kEncoding), [&](const char* type) {return chunk.Is(type);})) {
      lists[position].push_back(StoredChunk(chunk));
    }
  }
}

Bytes Metadata::AddTo(const Bytes& png) const {
  Bytes out(png.begin(), png.begin() + 8);
  int next = 0;
  /* Adds the lists up to this position that are still missing. */
  auto add = [&](int position) {
    for (; next <= position; next++) {
      for (const StoredChunk& chunk : lists[next]) out.insert(out.end(), chunk.bytes().begin(), chunk.bytes().end());
    }
  };
  for (const Chunk& chunk : ReadChunks(png)) {
    if (chunk.Is("PLTE")) add(0);
    else if (chunk.Is("IDAT")) add(1);
    else if (chunk.Is("IEND")) add(2);
    out.insert(out.end(), chunk.begin(), chunk.end());
  }
  return out;
}

const StoredChunk* Metadata::Find(const char* type) const {
  for (const List& list : lists) {
    for (const StoredChunk& chunk : list) {
      if (chunk.Is(type)) return &chunk;
    }
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Decoder
// ---------------------------------------------------------------------------

const char* Inflate(const unsigned char* data, size_t size, Bytes* out, size_t outsize) {
  /* Deflate can not make data smaller than this, so a file can not cause a large allocation
     without being large itself. */
  if (outsize / 1032 > size) return "not enough data";
  struct libdeflate_decompressor* decompressor = libdeflate_alloc_decompressor();
  if (!decompressor) exit(1);
  out->resize(outsize);
  const enum libdeflate_result result = libdeflate_zlib_decompress(decompressor, data, size, out->data(), outsize, 0);
  libdeflate_free_decompressor(decompressor);
  return result == LIBDEFLATE_SUCCESS ? 0 : result == LIBDEFLATE_SHORT_OUTPUT ? "not enough data" :
         result == LIBDEFLATE_INSUFFICIENT_SPACE ? "too much data" : "the compressed data is damaged";
}

const char* ReadHeader(const Bytes& png, Header* header) {
  if (png.size() < 33 || memcmp(png.data(), kSignature, 8)) return "not a PNG file";
  const Chunk chunk = {&png[16], Read32(&png[8])};
  if (!chunk.Is("IHDR") || chunk.size != 13) return "the header is missing";
  if (!chunk.IsValid()) return "the header is damaged";
  *header = Header();
  header->w = Read32(chunk.data);
  header->h = Read32(chunk.data + 4);
  if (!header->w || !header->h || header->w > kMaxChunkSize || header->h > kMaxChunkSize) return "invalid size";
  if (!IsValidMode(chunk.data[9], chunk.data[8])) return "invalid color type";
  header->mode = ColorMode((ColorType)chunk.data[9], chunk.data[8]);
  if (chunk.data[10] || chunk.data[11] || chunk.data[12] > 1) return "unknown format";
  header->interlaced = chunk.data[12];
  /* A row needs at most 8 bytes per pixel and 1 for each filter type. */
  if (header->w * 8ull + 8 > SIZE_MAX / 2 / header->h) return "the image is too large";
  return 0;
}

const char* ReadColors(const Chunk& chunk, ColorMode* mode) {
  const size_t size = chunk.size;
  if (chunk.Is("PLTE")) {
    /* Color images can have a palette too, as a suggestion for old displays. */
    if (mode->type != PALETTE) return 0;
    const size_t n = size / 3;
    if (!n || n > 256) return "invalid palette size";
    mode->palette.assign(n * 4, 255);
    for (size_t i = 0; i < n; i++) memcpy(&mode->palette[i * 4], chunk.data + i * 3, 3);
  } else if (mode->type == PALETTE) {
    if (size > mode->NumColors()) return "more transparent colors than the palette has";
    for (size_t i = 0; i < size; i++) mode->palette[i * 4 + 3] = chunk.data[i];
  } else {
    if (mode->type != GRAY && mode->type != RGB) return "tRNS chunk in an image with an alpha channel";
    if (size != mode->Channels() * 2) return "invalid size of the tRNS chunk";
    mode->has_key = true;
    for (unsigned k = 0; k < mode->Channels(); k++) {
      /* Only the lower bits count. */
      mode->key[k] = (chunk.data[k * 2] << 8 | chunk.data[k * 2 + 1]) & ((1u << mode->depth) - 1);
    }
  }
  return 0;
}

const char* DecodeImage(const Header& header, const Bytes& idat, Bytes* pixels, Bytes* filters) {
  const ColorMode& mode = header.mode;
  const std::vector<Pass> passes = GetPasses(header);
  size_t size = 0;
  for (const Pass& pass : passes) size += pass.h * (1 + mode.RowBytes(pass.w));
  Bytes data;
  if (const char* error = Inflate(idat.data(), idat.size(), &data, size)) return error;

  const size_t rowbytes = mode.RowBytes(header.w);
  pixels->assign(header.h * rowbytes, 0);
  if (filters) filters->resize(header.h);
  const unsigned char* in = data.data();
  const Bytes zeros(rowbytes);
  Bytes row(rowbytes), previous(rowbytes);
  for (const Pass& pass : passes) {
    const size_t bytes = mode.RowBytes(pass.w);
    const unsigned char* above = zeros.data();
    for (size_t y = 0; y < pass.h; y++, in += 1 + bytes) {
      if (in[0] > 4) return "invalid filter type";
      if (filters) (*filters)[pass.y + y * pass.dy] = in[0];
      unsigned char* out = &(*pixels)[(pass.y + y * pass.dy) * rowbytes];
      if (header.interlaced) {
        Unfilter(in[0], in + 1, above, row.data(), bytes, mode.PixelBytes());
        CopyPixels(row.data(), 0, 1, out, pass.x, pass.dx, pass.w, mode.PixelBits());
        row.swap(previous);
        above = previous.data();
      } else {
        Unfilter(in[0], in + 1, above, out, bytes, mode.PixelBytes());
        above = out;
      }
    }
  }
  /* The bits after the last pixel of a row have no meaning. */
  const unsigned unused = rowbytes * 8 - header.w * (size_t)mode.PixelBits();
  for (size_t y = 0; y < header.h && unused; y++) (*pixels)[(y + 1) * rowbytes - 1] &= 255u << unused;
  return 0;
}

const char* Decode(const Bytes& png, Header* header, Bytes* pixels, Bytes* filters) {
  if (const char* error = ReadHeader(png, header)) return error;
  ColorMode& mode = header->mode;
  const std::vector<Chunk> chunks = ReadChunks(png);
  if (!chunks.back().Is("IEND")) return "the end of the file is missing";
  Bytes idat;
  for (const Chunk& chunk : chunks) {
    const char* error = 0;
    if (chunk.Is("IDAT")) idat.insert(idat.end(), chunk.data, chunk.data + chunk.size);
    else if (chunk.Is("PLTE") || chunk.Is("tRNS")) error = ReadColors(chunk, &mode);
    else if (chunk.Is("IHDR") || chunk.Is("IEND")) {}
    else if (chunk.data[-4] & 32) continue;  // A lowercase letter means that this can be ignored.
    else error = "unknown critical chunk";
    if (!error && !chunk.IsValid()) error = "wrong checksum";
    if (error) return error;
  }
  if (mode.type == PALETTE && mode.palette.empty()) return "the palette is missing";
  return DecodeImage(*header, idat, pixels, filters);
}

const char* DecodeRGBA(const Bytes& png, unsigned depth, Header* header, Bytes* pixels) {
  Bytes stored;
  if (const char* error = Decode(png, header, &stored)) return error;
  const ColorMode mode(RGBA, depth);
  if (header->mode == mode) {
    pixels->swap(stored);
  } else {
    pixels->resize(header->h * mode.RowBytes(header->w));
    Convert(stored.data(), header->mode, pixels->data(), mode, header->w, header->h);
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Encoder
// ---------------------------------------------------------------------------

Bytes MakeZlib(const Bytes& deflated, const unsigned char* data, size_t size) {
  /* A window of 32 KB and the highest compression level */
  Bytes out = {0x78, 0xda};
  out.reserve(deflated.size() + 6);
  out.insert(out.end(), deflated.begin(), deflated.end());
  Append32(&out, libdeflate_adler32(1, data, size));
  return out;
}

Bytes FilterPixels(const unsigned char* pixels, const ColorMode& from, const Header& header, const FilterSettings& settings, bool clean) {
  const ColorMode& mode = header.mode;
  const size_t rowbytes = mode.RowBytes(header.w);
  clean = clean && mode.type == RGBA && mode.depth == 8;
  const std::vector<Pass> passes = GetPasses(header);
  size_t size = 0;
  for (const Pass& pass : passes) size += pass.h * (1 + mode.RowBytes(pass.w));
  Bytes filtered;
  filtered.reserve(size + DeflateSize::kPadding);
  if (settings.strategy == FILTER_NONE && !header.interlaced && !clean) {
    filtered.resize(size);
    Convert(pixels, from, &filtered[1], mode, header.w, header.h, 1);
    return filtered;
  }

  Bytes converted;
  if (from != mode) {
    converted.resize(header.h * rowbytes);
    Convert(pixels, from, converted.data(), mode, header.w, header.h);
    pixels = converted.data();
  }

  for (const Pass& pass : passes) {
    ImageRows rows = {pixels, pass.h, mode.RowBytes(pass.w), mode.PixelBytes(), clean};
    FilterSettings filter(settings);
    Bytes part, types;
    if (header.interlaced) {
      part.resize(pass.h * rows.linebytes);
      for (size_t y = 0; y < pass.h; y++) {
        const size_t row = pass.y + y * pass.dy;
        CopyPixels(pixels + row * rowbytes, pass.x, pass.dx, &part[y * rows.linebytes], 0, 1, pass.w, mode.PixelBits());
        if (filter.strategy == FILTER_GIVEN) types.push_back(filter.types[row]);
      }
      rows.in = part.data();
      if (!types.empty()) filter.types = types.data();
    }
    const size_t start = filtered.size();
    filtered.resize(start + pass.h * (1 + rows.linebytes));
    FilterImage(rows, filter, &filtered[start]);
  }
  return filtered;
}

Bytes EncodeImage(const unsigned char* pixels, const ColorMode& from, const Header& header, const EncoderSettings& settings) {
  Bytes filtered = FilterPixels(pixels, from, header, settings.filter, settings.clean);
  const Bytes deflated = settings.deflate(&filtered);
  return MakeZlib(deflated, filtered.data(), filtered.size());
}

void AppendColors(Bytes* out, const ColorMode& mode) {
  Bytes colors, transparency;
  if (mode.type == PALETTE) {
    for (size_t i = 0; i < mode.palette.size(); i++) (i % 4 == 3 ? transparency : colors).push_back(mode.palette[i]);
    /* Missing values stand for opaque colors. */
    while (!transparency.empty() && transparency.back() == 255) transparency.pop_back();
    AppendChunk(out, "PLTE", colors);
  }
  for (unsigned k = 0; mode.has_key && k < mode.Channels(); k++) {
    transparency.push_back(mode.key[k] >> 8);
    transparency.push_back(mode.key[k] & 255);
  }
  if (!transparency.empty()) AppendChunk(out, "tRNS", transparency);
}

Bytes MakeFile(const Header& header, const Bytes& idat) {
  Bytes out(kSignature, kSignature + 8), ihdr;
  Append32(&ihdr, header.w);
  Append32(&ihdr, header.h);
  for (unsigned value : {header.mode.depth, (unsigned)header.mode.type, 0u, 0u, (unsigned)header.interlaced}) ihdr.push_back(value);
  AppendChunk(&out, "IHDR", ihdr);
  AppendColors(&out, header.mode);
  size_t pos = 0;
  do {
    const size_t size = std::min(idat.size() - pos, kMaxChunkSize);
    AppendChunk(&out, "IDAT", idat.data() + pos, size);
    pos += size;
  } while (pos < idat.size());
  AppendChunk(&out, "IEND", 0, 0);
  return out;
}

}  // namespace png
