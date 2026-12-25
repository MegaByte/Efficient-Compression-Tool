//
//  orientation.cpp
//  Efficient Compression Tool
//

#include "orientation.h"

#include <algorithm>
#include <cstring>
#include <numeric>

#include "../fastdeflate.h"
#include "../parallel.h"
#include "imagescore.h"
#include "metadata.h"
#include "modesearch.h"

namespace png {

namespace {

/* Exif data has a list of entries with 12 bytes. Finds the one for the orientation, and
   returns the position of its value, or 0 if there is none. */
size_t FindOrientation(const Bytes& exif, unsigned* orientation) {
  if (exif.size() < 8 || (memcmp(exif.data(), "II", 2) && memcmp(exif.data(), "MM", 2))) return 0;
  const bool big_endian = exif[0] == 'M';
  const auto read = [&](size_t position, int bytes) {
    size_t value = 0;
    for (int i = 0; i < bytes; i++) value |= (size_t)exif[position + i] << 8 * (big_endian ? bytes - 1 - i : i);
    return value;
  };
  const size_t start = read(4, 4);
  if (read(2, 2) != 42 || start > exif.size() - 2 || read(start, 2) > (exif.size() - start - 2) / 12) return 0;
  for (size_t i = 0; i < read(start, 2); i++) {
    const size_t entry = start + 2 + i * 12;
    if (read(entry, 2) != 0x112) continue;
    /* It has to be a single 16-bit value. */
    const size_t value = read(entry + 8, 2);
    if (read(entry + 2, 2) != 3 || read(entry + 4, 4) != 1 || value < 1 || value > 8) return 0;
    *orientation = value;
    return entry + 8;
  }
  return 0;
}

Bytes GetData(const StoredChunk& chunk) { return Bytes(chunk.data(), chunk.data() + chunk.size()); }

/* Changes the orientation, or adds it if there is no Exif data. Returns false if there is
   some without a valid orientation, because there must not be a second eXIf chunk, and it
   would need a new list. */
bool SetOrientation(Metadata* metadata, unsigned orientation) {
  for (Metadata::List& list : metadata->lists) {
    for (StoredChunk& chunk : list) {
      if (!chunk.Is("eXIf")) continue;
      Bytes exif = GetData(chunk);
      unsigned old;
      const size_t position = FindOrientation(exif, &old);
      if (!position) return orientation == 1;
      exif[position + (exif[0] == 'M')] = orientation;
      exif[position + (exif[0] != 'M')] = 0;
      chunk = StoredChunk("eXIf", exif);
      return true;
    }
  }
  if (orientation != 1) {
    metadata->lists[0].push_back(StoredChunk("eXIf", {
      'I','I', 42,0, 8,0,0,0, 1,0, 0x12,0x01, 3,0, 1,0,0,0, (unsigned char)orientation,0, 0,0, 0,0,0,0
    }));
  }
  return true;
}

unsigned ReadOrientation(const Metadata& metadata) {
  const StoredChunk* chunk = metadata.Find("eXIf");
  unsigned orientation = 1;
  if (chunk) FindOrientation(GetData(*chunk), &orientation);
  return orientation;
}

/* An orientation is a combination of these, with the swap of the axes at the end. */
struct Turning {
  explicit Turning(unsigned orientation)
      : mirror(orientation == 2 || orientation == 3 || orientation == 7 || orientation == 8),
        flip(orientation == 3 || orientation == 4 || orientation == 6 || orientation == 7),
        swap(orientation > 4) {}

  bool mirror, flip, swap;
};

/* The orientation that is left for the viewer after a part of the turning is done. */
unsigned GetRest(unsigned orientation, unsigned done) {
  /* Turn the corner pixels of an image to find out. */
  struct Point { bool x, y; };
  const auto source = [](unsigned o, Point p) {
    const Turning t(o);
    if (t.swap) std::swap(p.x, p.y);
    return Point{p.x != t.mirror, p.y != t.flip};
  };
  for (unsigned rest = 1; rest < 8; rest++) {
    bool same = true;
    for (const Point p : {Point{false, false}, Point{true, false}, Point{false, true}}) {
      const Point expected = source(orientation, p), actual = source(done, source(rest, p));
      same &= expected.x == actual.x && expected.y == actual.y;
    }
    if (same) return rest;
  }
  return 8;
}

}  // namespace

bool OrientedImage::Read(const Bytes& png) {
  if (HasChunk(png, "acTL") || HasChunk(png, "fcTL") || HasChunk(png, "fdAT") || ReadHeader(png, &header_)) return false;
  metadata_.Read(png);
  orientation_ = ReadOrientation(metadata_);
  depth_ = header_.mode.depth == 16 ? 16 : 8;
  return !DecodeRGBA(png, depth_, &header_, &pixels_);
}

/* Returns the turned pixels, and their size in header. */
Bytes OrientedImage::GetPixels(unsigned turn, Header* header) const {
  const Turning t(turn);
  const size_t pixel = depth_ / 2, w = header_.w, h = header_.h;
  header->w = t.swap ? h : w;
  header->h = t.swap ? w : h;
  /* The steps between pixels of the input that are next to each other in the output. */
  const ptrdiff_t dx = t.mirror ? -(ptrdiff_t)pixel : pixel;
  const ptrdiff_t dy = t.flip ? -(ptrdiff_t)(w * pixel) : w * pixel;
  const ptrdiff_t step = t.swap ? dy : dx, rowstep = t.swap ? dx : dy;
  const unsigned char* start = &pixels_[((t.flip ? (h - 1) * w : 0) + (t.mirror ? w - 1 : 0)) * pixel];
  Bytes turned(pixels_.size());
  unsigned char* out = turned.data();
  for (size_t y = 0; y < header->h; y++) {
    const unsigned char* in = start + (ptrdiff_t)y * rowstep;
    for (size_t x = 0; x < header->w; x++, out += pixel) memcpy(out, in + (ptrdiff_t)x * step, pixel);
  }
  return turned;
}

std::vector<unsigned> OrientedImage::Rank(unsigned threads) const {
  std::vector<unsigned> order(8);
  std::iota(order.begin(), order.end(), 1);
  size_t sizes[9];
  RunJobs(8, threads, [&](size_t i) {
    Header header;
    const Bytes turned = GetPixels(order[i], &header);
    const size_t pixel = depth_ / 2;
    sizes[order[i]] = ImageEncoder(9).GetSize(turned.data(), header.w * pixel, header.h, pixel, FILTER_SUM_SIGNED);
  });
  std::stable_sort(order.begin(), order.end(), [&](unsigned a, unsigned b) {return sizes[a] < sizes[b];});
  return order;
}

Bytes OrientedImage::Turn(unsigned turn) const {
  Metadata metadata(metadata_);
  if (!SetOrientation(&metadata, GetRest(orientation_, turn))) return {};
  if (turn > 4) {
    /* The horizontal and vertical resolution change places too. */
    for (Metadata::List& list : metadata.lists) {
      for (StoredChunk& chunk : list) {
        if (!chunk.Is("pHYs") || chunk.size() != 9) continue;
        Bytes data = GetData(chunk);
        std::swap_ranges(data.begin(), data.begin() + 4, data.begin() + 4);
        chunk = StoredChunk("pHYs", data);
      }
    }
  }

  Header header;
  const Bytes turned = GetPixels(turn, &header);
  const ColorStats stats = GetColorStats({{turned.data(), (size_t)header.w * header.h}}, depth_);
  header.mode = GetSimpleMode(stats, header.w, header.h, 3, GetColorFamily(metadata_, header_.mode.type));
  EncoderSettings settings;
  settings.filter.strategy = FILTER_ENTROPY;  // also used later for --reuse and --allfilters
  settings.deflate = [](const unsigned char* in, size_t size) {return FastDeflate(in, size, 9);};
  const Bytes png = MakeFile(header, EncodeImage(turned.data(), ColorMode(RGBA, depth_), header, settings));
  Bytes check;
  if (DecodeRGBA(png, depth_, &header, &check) || check != turned) return {};
  return metadata.AddTo(png);
}

Bytes AddOrientation(const Bytes& png, unsigned orientation) {
  Metadata metadata;
  metadata.Read(png);
  if (metadata.Find("eXIf") || png.size() < 33) return {};
  Metadata added;
  SetOrientation(&added, orientation);
  const Bytes& chunk = added.lists[0].at(0).bytes();
  Bytes out(png);
  out.insert(out.begin() + 33, chunk.begin(), chunk.end());
  return out;
}

unsigned GetOrientation(const Bytes& png) {
  Metadata metadata;
  metadata.Read(png);
  return ReadOrientation(metadata);
}

}  // namespace png
