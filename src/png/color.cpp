//
//  color.cpp
//  Efficient Compression Tool
//

#include "color.h"

#include <algorithm>
#include <cstring>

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
    const unsigned mask = (1u << depth_) - 1;
    for (size_t x = 0; x < w; x++) {
      const size_t bit = x * depth_;
      memcpy(out + x * 4, table_[in[bit / 8] >> (8 - depth_ - bit % 8) & mask], 4);
    }
    return;
  }
  /* This only needs the upper halves of 16-bit samples. */
  const unsigned step = depth_ / 8;
  const unsigned green = channels_ > 2 ? step : 0;
  const unsigned alpha = channels_ % 2 ? 0 : (channels_ - 1) * step;
  for (size_t x = 0; x < w; x++, in += channels_ * step, out += 4) {
    out[0] = in[0];
    out[1] = in[green];
    out[2] = in[2 * green];
    out[3] = alpha ? in[alpha] : key_.Matches(in) ? 0 : 255;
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

/* Writes RGBA pixels in another color mode. */
class PixelWriter {
 public:
  PixelWriter(const ColorMode& mode, unsigned depth) : mode_(mode), step_(depth / 8) {
    for (size_t i = 0; mode.type == PALETTE && i < mode.NumColors(); i++) table_.Add(ECTLoadU32(&mode.palette[i * 4]), i);
  }
  void Write(const unsigned char* in, unsigned char* out, size_t w) const;

 private:
  template <class Value> void WriteValues(unsigned char* out, size_t w, const Value& value) const;

  const ColorMode& mode_;
  const unsigned step_;  // the bytes per channel of the input
  ColorTable table_;
};

/* Writes value(x) for one channel with up to 8 bits. */
template <class Value>
void PixelWriter::WriteValues(unsigned char* out, size_t w, const Value& value) const {
  const unsigned depth = mode_.depth;
  if (depth == 8) {
    for (size_t x = 0; x < w; x++) out[x] = value(x);
    return;
  }
  memset(out, 0, mode_.RowBytes(w));
  for (size_t x = 0; x < w; x++) {
    const size_t bit = x * depth;
    out[bit / 8] |= value(x) << (8 - depth - bit % 8);
  }
}

void PixelWriter::Write(const unsigned char* in, unsigned char* out, size_t w) const {
  const unsigned pixel = 4 * step_;
  if (mode_.type == PALETTE) {
    uint32_t last = 0;
    int number = -1;
    WriteValues(out, w, [&](size_t x) {
      const unsigned char* p = in + x * pixel;
      const unsigned char narrow[4] = {p[0], p[step_], p[2 * step_], p[3 * step_]};
      const uint32_t color = ECTLoadU32(narrow);
      if (number < 0 || color != last) {
        number = std::max(table_.Find(color), 0);
        last = color;
      }
      return (unsigned)number;
    });
  } else if (mode_.type == GRAY && mode_.depth <= 8) {
    const unsigned shift = 8 - mode_.depth;
    WriteValues(out, w, [&](size_t x) {return (unsigned)in[x * pixel] >> shift;});
  } else {
    const unsigned bytes = mode_.depth / 8;
    const unsigned colors = mode_.type == RGB || mode_.type == RGBA ? 3 : 1;
    const bool alpha = mode_.type == RGBA || mode_.type == GRAY_ALPHA;
    for (size_t x = 0; x < w; x++, in += pixel) {
      for (unsigned c = 0; c < colors; c++, out += bytes) memcpy(out, in + c * step_, bytes);
      if (!alpha) continue;
      memcpy(out, in + 3 * step_, bytes);
      out += bytes;
    }
  }
}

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

void Convert(const unsigned char* in, const ColorMode& from, unsigned char* out, const ColorMode& to, size_t w, size_t h) {
  const size_t inbytes = from.RowBytes(w), outbytes = to.RowBytes(w);
  if (from == to) {
    memcpy(out, in, h * inbytes);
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
  for (const PixelRange& image : images) {
    for (size_t i = 0; i < image.count; i++) {
      const unsigned char* p = image.pixels + i * pixel;
      if (i && !memcmp(p, p - pixel, pixel)) continue;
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

}  // namespace png
