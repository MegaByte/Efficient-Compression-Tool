//
//  color.cpp
//  Efficient Compression Tool
//

#include "color.h"

#include <algorithm>
#include <cstring>
#include <memory>

#include "../unaligned.h"

namespace png {

namespace {

/* The color key as it is stored in pixels. */
struct KeyBytes {
  explicit KeyBytes(const ColorMode& mode) : size(mode.has_key ? mode.PixelBytes() : 0) {
    for (unsigned i = 0; i < size; i++) {
      bytes[i] = mode.depth == 16 ? mode.key[i / 2] >> (i % 2 ? 0 : 8) : mode.key[i];
    }
  }
  bool Matches(const unsigned char* pixel) const { return size && !memcmp(pixel, bytes, size); }

  unsigned size;
  unsigned char bytes[6];
};

/* Copies pixels of samples with kStep bytes as RGBA with 8 bits. This only needs the upper halves of
   16-bit samples. */
template <unsigned kChannels, unsigned kStep>
void ReadSamples(const unsigned char* in, unsigned char* out, size_t w) {
  const unsigned green = kChannels > 2 ? kStep : 0;
  for (size_t x = 0; x < w; x++, in += kChannels * kStep, out += 4) {
    out[0] = in[0];
    out[1] = in[green];
    out[2] = in[2 * green];
    out[3] = kChannels % 2 ? 255 : in[(kChannels - 1) * kStep];
  }
}

/* Copies the first kChannels of the samples of RGBA pixels, or gray and alpha if there are two. */
template <unsigned kChannels, class Sample>
void WriteSamples(const unsigned char* in, unsigned char* out, size_t w) {
  const unsigned size = sizeof(Sample);
  for (size_t x = 0; x < w; x++, in += 4 * size, out += kChannels * size) {
    for (unsigned c = 0; c < kChannels; c++) memcpy(out + c * size, in + (kChannels == 2 ? c * 3 : c) * size, size);
  }
}

/* Reads pixels as RGBA. */
class PixelReader {
 public:
  explicit PixelReader(const ColorMode& mode);
  void Read8(const unsigned char* in, unsigned char* out, size_t w) const;
  void Read16(const unsigned char* in, unsigned char* out, size_t w) const;

 private:
  bool HasTable() const { return channels_ == 1 && depth_ <= 8; }

  const unsigned depth_;
  const unsigned channels_;
  const KeyBytes key_;
  unsigned char table_[256][4];  // the colors for the values, if there is one channel
};

PixelReader::PixelReader(const ColorMode& mode) : depth_(mode.depth), channels_(mode.Channels()), key_(mode) {
  if (!HasTable()) return;
  const unsigned highest = (1u << depth_) - 1;
  for (unsigned i = 0; i < 256; i++) {
    unsigned char* color = table_[i];
    if (mode.type == PALETTE) {
      /* Most decoders show invalid values as black. */
      static const unsigned char kBlack[4] = {0, 0, 0, 255};
      memcpy(color, i < mode.NumColors() ? &mode.palette[i * 4] : kBlack, 4);
    } else {
      color[0] = color[1] = color[2] = std::min(i, highest) * 255 / highest;
      color[3] = mode.has_key && i == (mode.key[0] & highest) ? 0 : 255;
    }
  }
}

void PixelReader::Read8(const unsigned char* in, unsigned char* out, size_t w) const {
  if (HasTable()) {
    if (depth_ == 8) {
      for (size_t x = 0; x < w; x++) memcpy(out + x * 4, table_[in[x]], 4);
      return;
    }
    const unsigned mask = (1u << depth_) - 1;
    for (size_t x = 0; x < w; x++) {
      const size_t bit = x * depth_;
      memcpy(out + x * 4, table_[in[bit / 8] >> (8 - depth_ - bit % 8) & mask], 4);
    }
    return;
  }
  const bool wide = depth_ == 16;
  switch (channels_) {
    case 1: ReadSamples<1, 2>(in, out, w); break;
    case 2: (wide ? ReadSamples<2, 2> : ReadSamples<2, 1>)(in, out, w); break;
    case 3: (wide ? ReadSamples<3, 2> : ReadSamples<3, 1>)(in, out, w); break;
    default: (wide ? ReadSamples<4, 2> : ReadSamples<4, 1>)(in, out, w);
  }
  if (!key_.size) return;
  for (size_t x = 0; x < w; x++) {
    if (key_.Matches(in + x * key_.size)) out[x * 4 + 3] = 0;
  }
}

void PixelReader::Read16(const unsigned char* in, unsigned char* out, size_t w) const {
  if (depth_ < 16) {
    Bytes narrow(w * 4);
    Read8(in, narrow.data(), w);
    for (size_t i = 0; i < narrow.size(); i++) out[i * 2] = out[i * 2 + 1] = narrow[i];
    return;
  }
  const unsigned green = channels_ > 2 ? 2 : 0;
  const unsigned alpha = channels_ % 2 ? 0 : (channels_ - 1) * 2;
  for (size_t x = 0; x < w; x++, in += channels_ * 2, out += 8) {
    memcpy(out, in, 2);
    memcpy(out + 2, in + green, 2);
    memcpy(out + 4, in + 2 * green, 2);
    if (alpha) memcpy(out + 6, in + alpha, 2);
    else out[6] = out[7] = key_.Matches(in) ? 0 : 255;
  }
}

/* Finds the numbers of the colors of a palette. */
class PaletteIndex {
 public:
  explicit PaletteIndex(const Bytes& palette) : numbers_(1 << kBits) {
    size_t n = palette.size() / 4;
    for (size_t i = 0; i < n; i++) {
      colors_[i] = ECTLoadU32(&palette[i * 4]);
      table_.Add(colors_[i], i);
    }
    /* Collisions take time later, but only if there are many. */
    size_t fewest = SIZE_MAX;
    uint32_t best = 0, factor = 0x9E3779B1u;
    for (int attempt = 0; attempt < 16 && fewest > n / 64; attempt++, factor = factor * 0x2545F491u + 2) {
      const size_t collisions = Fill(factor, n);
      if (collisions >= fewest) continue;
      fewest = collisions;
      best = factor;
    }
    if (factor_ != best) Fill(best, n);
  }
  /* The first number of a color, or 0 if the palette does not have it. */
  unsigned Find(uint32_t color) const {
    const unsigned number = numbers_[color * factor_ >> (32 - kBits)];
    return colors_[number] == color ? number : std::max(table_.Find(color), 0);
  }

 private:
  enum { kBits = 14 };
  /* Returns the number of collisions. */
  size_t Fill(uint32_t factor, size_t n) {
    factor_ = factor;
    std::fill(numbers_.begin(), numbers_.end(), 0);
    size_t collisions = 0;
    for (size_t i = n; i--;) {
      unsigned char& number = numbers_[colors_[i] * factor >> (32 - kBits)];
      collisions += number && colors_[number] != colors_[i];
      number = (unsigned char)i;
    }
    return collisions;
  }

  uint32_t factor_ = 0;
  uint32_t colors_[256] = {0};
  Bytes numbers_;
  ColorTable table_;
};

/* Writes RGBA pixels in another color mode. */
/* Writes a row of value(x) with several pixels in each byte. */
template <unsigned kDepth, class Value>
void WritePacked(unsigned char* out, size_t w, const Value& value) {
  const size_t n = 8 / kDepth;
  size_t x = 0;
  for (; w - x >= n; x += n) {
    unsigned byte = 0;
    for (size_t i = 0; i < n; i++) byte = byte << kDepth | value(x + i);
    *out++ = (unsigned char)byte;
  }
  if (x == w) return;
  unsigned byte = 0;
  for (size_t i = 0; i < n; i++) byte = byte << kDepth | (x + i < w ? value(x + i) : 0);
  *out = (unsigned char)byte;
}

/* Writes a row of value(x) for one channel with up to 8 bits. */
template <class Value>
void WriteValues(unsigned char* out, size_t w, unsigned depth, const Value& value) {
  switch (depth) {
    case 1: return WritePacked<1>(out, w, value);
    case 2: return WritePacked<2>(out, w, value);
    case 4: return WritePacked<4>(out, w, value);
    default: for (size_t x = 0; x < w; x++) out[x] = (unsigned char)value(x);
  }
}

class PixelWriter {
 public:
  PixelWriter(const ColorMode& mode, unsigned depth) : mode_(mode), step_(depth / 8) {
    if (mode.type == PALETTE) index_.reset(new PaletteIndex(mode.palette));
  }
  void Write(const unsigned char* in, unsigned char* out, size_t w) const;

 private:
  const ColorMode& mode_;
  const unsigned step_;  // the bytes per channel of the input
  std::unique_ptr<PaletteIndex> index_;
};

void PixelWriter::Write(const unsigned char* in, unsigned char* out, size_t w) const {
  const unsigned pixel = 4 * step_;
  if (mode_.type == PALETTE) {
    const PaletteIndex& index = *index_;
    if (step_ == 1) return WriteValues(out, w, mode_.depth, [&](size_t x) {return index.Find(ECTLoadU32(in + x * 4));});
    WriteValues(out, w, mode_.depth, [&](size_t x) {
      const unsigned char* p = in + x * pixel;
      const unsigned char narrow[4] = {p[0], p[step_], p[2 * step_], p[3 * step_]};
      return index.Find(ECTLoadU32(narrow));
    });
  } else if (mode_.type == GRAY && mode_.depth <= 8) {
    const unsigned shift = 8 - mode_.depth;
    WriteValues(out, w, mode_.depth, [&](size_t x) {return (unsigned)in[x * pixel] >> shift;});
  } else {
    const unsigned channels = mode_.Channels();
    if (mode_.depth == 16) {
      switch (channels) {
        case 1: return WriteSamples<1, uint16_t>(in, out, w);
        case 2: return WriteSamples<2, uint16_t>(in, out, w);
        case 3: return WriteSamples<3, uint16_t>(in, out, w);
        default: return WriteSamples<4, uint16_t>(in, out, w);
      }
    }
    if (step_ == 1) {
      switch (channels) {
        case 2: return WriteSamples<2, unsigned char>(in, out, w);
        case 3: return WriteSamples<3, unsigned char>(in, out, w);
        default: return WriteSamples<4, unsigned char>(in, out, w);
      }
    }
    /* 16 bits, of which only the upper ones are left. */
    for (size_t x = 0; x < w; x++, in += pixel) {
      for (unsigned c = 0; c < channels; c++) *out++ = in[(channels == 2 ? c * 3 : c) * step_];
    }
  }
}

/* Converts numbers of colors to the pixels for these colors. */
class IndexConverter {
 public:
  IndexConverter(const ColorMode& from, const ColorMode& to) : depth_(to.depth), size_(to.PixelBytes()) {
    const size_t n = from.NumColors();
    if (to.type == PALETTE) {
      ColorTable table;
      for (size_t i = 0; i < to.NumColors(); i++) table.Add(ECTLoadU32(&to.palette[i * 4]), i);
      for (size_t i = 0; i < n; i++) pixels_[i][0] = std::max(table.Find(ECTLoadU32(&from.palette[i * 4])), 0);
      return;
    }
    const PixelWriter writer(to, 8);
    for (size_t i = 0; i < n; i++) {
      writer.Write(&from.palette[i * 4], pixels_[i], 1);
      if (depth_ < 8) pixels_[i][0] >>= 8 - depth_;
    }
  }

  void Write(const unsigned char* in, unsigned char* out, size_t w) const {
    switch (size_) {
      case 1: return WriteValues(out, w, depth_, [&](size_t x) {return (unsigned)pixels_[in[x]][0];});
      case 2: return WritePixels<2>(in, out, w);
      default: return WritePixels<3>(in, out, w);
    }
  }

 private:
  template <unsigned kSize> void WritePixels(const unsigned char* in, unsigned char* out, size_t w) const {
    for (size_t x = 0; x < w; x++) memcpy(out + x * kSize, pixels_[in[x]], kSize);
  }

  const unsigned depth_, size_;
  unsigned char pixels_[256][4] = {{0}};
};

/* How many bits a value with 8 bits needs. Values with less than that are scaled, so that
   the highest one becomes 255. */
unsigned NeededBits(unsigned char value) {
  return value % 17 ? 8 : value % 85 ? 4 : value % 255 ? 2 : 1;
}

}  // namespace

bool ColorMode::operator==(const ColorMode& other) const {
  return type == other.type && depth == other.depth && palette == other.palette && has_key == other.has_key &&
         (!has_key || std::equal(key, key + (type == GRAY ? 1 : 3), other.key));
}

bool ColorTable::Add(uint32_t color, int number) {
  Entry& entry = entries_[Slot(color)];
  if (entry.number >= 0) return false;
  entry.color = color;
  entry.number = number;
  return true;
}

void Convert(const unsigned char* in, const ColorMode& from, unsigned char* out, const ColorMode& to, size_t w, size_t h, size_t gap) {
  const size_t inbytes = from.RowBytes(w), outbytes = to.RowBytes(w) + gap;
  if (from == to) {
    if (!gap) memcpy(out, in, h * inbytes);
    for (size_t y = 0; y < h && gap; y++, in += inbytes, out += outbytes) memcpy(out, in, inbytes);
  } else if (from.type == PALETTE && to.type != RGBA) {
    const IndexConverter converter(from, to);
    for (size_t y = 0; y < h; y++, in += inbytes, out += outbytes) converter.Write(in, out, w);
  } else if (to.type == RGBA) {
    const PixelReader reader(from);
    for (size_t y = 0; y < h; y++, in += inbytes, out += outbytes) {
      if (to.depth == 16) reader.Read16(in, out, w);
      else reader.Read8(in, out, w);
    }
  } else {
    const PixelWriter writer(to, from.depth);
    for (size_t y = 0; y < h; y++, in += inbytes, out += outbytes) writer.Write(in, out, w);
  }
}

/* Returns the index of the first pixel from start on that is not opaque, or the number of pixels.
   These have 8 bits per sample. */
static size_t FindTransparent(const PixelRange& image, size_t start) {
  const size_t kStep = 64;
  for (size_t i = start; i < image.count; i += kStep) {
    const size_t end = std::min(i + kStep, image.count);
    unsigned all = 255;
    for (size_t k = i; k < end; k++) all &= image.pixels[k * 4 + 3];
    if (all == 255) continue;
    for (size_t k = i;; k++) {
      if (image.pixels[k * 4 + 3] != 255) return k;
    }
  }
  return image.count;
}

/* step is the number of bytes per sample. */
template <size_t step>
static ColorStats GetStats(const std::vector<PixelRange>& images) {
  ColorStats stats;
  const size_t pixel = 4 * step;
  if (step == 2) {
    for (const PixelRange& image : images) {
      for (size_t i = 0; i < image.count * pixel && stats.depth < 16; i += 2) {
        if (image.pixels[i] != image.pixels[i + 1]) stats.depth = 16;
      }
    }
  }

  static const unsigned char kZero[2] = {0, 0}, kOpaque[2] = {255, 255};
  ColorTable table;
  bool hidden = false;    // whether there are fully transparent pixels
  bool one_color = true;  // whether these have the same color, and all others are opaque
  unsigned char key[6] = {0};
  /* Some of the colors that already occurred, by their hash. Seeing them again changes nothing. No entry
     starts with a color that belongs there. */
  enum { kBits = 12 };
  const auto hash = [](uint32_t color) {return color * 0x9E3779B1u >> (32 - kBits);};
  std::vector<uint32_t> seen(1 << kBits);
  seen[0] = 1;
  for (const PixelRange& image : images) {
    for (size_t i = 0; i < image.count; i++) {
      const unsigned char* p = image.pixels + i * pixel;
      if (step == 1) {
        const uint32_t color = ECTLoadU32(p);
        uint32_t& last = seen[hash(color)];
        if (last == color) continue;
        last = color;
      } else if (i && !memcmp(p, p - pixel, pixel)) {
        continue;
      }
      if (step == 1 && stats.colored && !stats.transparent && stats.numcolors > 256) {
        /* Only transparent pixels still matter. */
        i = FindTransparent(image, i);
        if (i == image.count) break;
        p = image.pixels + i * pixel;
      }
      const unsigned char* alpha = p + 3 * step;
      if (memcmp(p, p + step, step) || memcmp(p, p + 2 * step, step)) stats.colored = true;
      if (memcmp(alpha, kOpaque, step)) {
        stats.transparent = true;
        if (memcmp(alpha, kZero, step)) one_color = false;
        else if (!hidden) memcpy(key, p, 3 * step);
        else if (memcmp(key, p, 3 * step)) one_color = false;
        hidden |= !memcmp(alpha, kZero, step);
      }
      if (stats.depth < 16) {
        if (stats.depth < 8) stats.depth = std::max(stats.depth, stats.colored ? 8 : NeededBits(p[0]));
        const unsigned char color[4] = {p[0], p[step], p[2 * step], p[3 * step]};
        if (stats.numcolors <= 256 && table.Add(ECTLoadU32(color), stats.numcolors) && ++stats.numcolors <= 256) {
          stats.palette.insert(stats.palette.end(), color, color + 4);
        }
      }
      /* The rest can not change anything. */
      if (stats.colored && stats.transparent && !one_color && (stats.depth == 16 || stats.numcolors > 256)) return stats;
    }
  }

  stats.has_key = hidden && one_color;
  for (const PixelRange& image : images) {
    for (size_t i = 0; i < image.count && stats.has_key; i++) {
      const unsigned char* p = image.pixels + i * pixel;
      stats.has_key = memcmp(p, key, 3 * step) || !memcmp(p + 3 * step, kZero, step);
    }
  }
  for (int k = 0; k < 3; k++) stats.key[k] = key[k * step] << 8 | key[k * step + step - 1];
  return stats;
}

ColorStats GetColorStats(const std::vector<PixelRange>& images, unsigned depth) {
  return depth == 16 ? GetStats<2>(images) : GetStats<1>(images);
}

ColorStats GetColorStats(const Pixels& pixels, size_t count) {
  if (pixels.mode.type != PALETTE) return GetColorStats({{pixels.data, count}}, pixels.mode.depth);
  /* Only the first occurrence of each color matters. */
  return GetColorStats({{pixels.mode.palette.data(), pixels.mode.NumColors()}}, 8);
}

void ReadIndexed(const unsigned char* in, const ColorMode& mode, size_t w, size_t h, Bytes* indexes, ColorMode* colors) {
  unsigned char values[256], rgba[256][4];
  for (unsigned i = 0; i < 256; i++) values[i] = (unsigned char)i;
  ColorMode wide(PALETTE, 8);
  wide.palette = mode.palette;
  Convert(values, wide, rgba[0], ColorMode(RGBA, 8), 256, 1);

  *colors = ColorMode(PALETTE, 8);
  indexes->resize(w * h);
  ColorTable table;
  int numbers[256];
  std::fill(numbers, numbers + 256, -1);
  const unsigned depth = mode.depth, mask = (1u << depth) - 1;
  const size_t rowbytes = mode.RowBytes(w);
  for (size_t y = 0; y < h; y++, in += rowbytes) {
    unsigned char* const out = &(*indexes)[y * w];
    for (size_t x = 0; x < w; x++) {
      const unsigned value = depth == 8 ? in[x] : in[x * depth / 8] >> (8 - depth - x * depth % 8) & mask;
      if (numbers[value] < 0) {
        const uint32_t color = ECTLoadU32(rgba[value]);
        if (table.Add(color, colors->NumColors())) colors->palette.insert(colors->palette.end(), rgba[value], rgba[value] + 4);
        numbers[value] = table.Find(color);
      }
      out[x] = (unsigned char)numbers[value];
    }
  }
}

}  // namespace png
