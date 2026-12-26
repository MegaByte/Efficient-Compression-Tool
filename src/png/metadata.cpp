//
//  metadata.cpp
//  Efficient Compression Tool
//

#include "metadata.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "../libdeflate/libdeflate.h"
#include "../main.h"
#include "../zopfli/deflate.h"
#include "encode.h"

namespace png {

namespace {

// ---------------------------------------------------------------------------
// ICC profiles
//
// An sRGB chunk is much smaller than an ICC profile for sRGB. A profile is replaced
// if it has the primaries and the transfer function of sRGB; its name proves
// nothing, and profiles with the same primaries but another curve (ITU-709, gamma
// 2.2) must stay. The white point is not checked, because version 2 profiles store
// D65 and version 4 profiles D50.
// ---------------------------------------------------------------------------

unsigned Read16(const unsigned char* p) { return p[0] << 8 | p[1]; }

/* A number with 16 bits after the point. */
double ReadFixed(const unsigned char* p) { return (int)Read32(p) / 65536.0; }

/* A part of a profile. */
struct ProfileTag {
  const unsigned char* data = 0;
  size_t size = 0;
};

/* Finds a tag. Returns one without data if it does not exist. */
ProfileTag FindTag(const Bytes& profile, const char* name) {
  const size_t count = Read32(&profile[128]);
  if (count > (profile.size() - 132) / 12) return {};
  for (size_t i = 0; i < count; i++) {
    const unsigned char* entry = &profile[132 + i * 12];
    if (memcmp(entry, name, 4)) continue;
    const size_t start = Read32(entry + 4), size = Read32(entry + 8);
    if (start > profile.size() || size > profile.size() - start) return {};
    return {profile.data() + start, size};
  }
  return {};
}

/* Evaluates a tone curve for 0 <= x <= 1. Returns a negative number for unknown types. */
double EvaluateCurve(const ProfileTag& tag, double x) {
  const unsigned char* p = tag.data;
  if (tag.size < 12) return -1;
  if (!memcmp(p, "curv", 4)) {
    const size_t count = Read32(p + 8);
    if (!count) return x;
    if (count > (tag.size - 12) / 2) return -1;
    if (count == 1) return pow(x, Read16(p + 12) / 256.0);
    const double position = x * (count - 1);
    const size_t i = std::min((size_t)position, count - 2);
    const double a = Read16(p + 12 + i * 2) / 65535.0, b = Read16(p + 14 + i * 2) / 65535.0;
    return a + (b - a) * (position - i);
  }
  if (!memcmp(p, "para", 4)) {
    static const unsigned char kCounts[5] = {1, 3, 4, 5, 7};
    const unsigned type = Read16(p + 8);
    if (type > 4 || tag.size < 12 + kCounts[type] * 4u) return -1;
    double v[7] = {0};
    for (unsigned i = 0; i < kCounts[type]; i++) v[i] = ReadFixed(p + 12 + i * 4);
    if (type == 0) return pow(x, v[0]);
    const double power = pow(std::max(v[1] * x + v[2], 0.0), v[0]);
    switch (type) {
      case 1: return power;
      case 2: return power + v[3];
      case 3: return x >= v[4] ? power : v[3] * x;
      default: return x >= v[4] ? power + v[5] : v[3] * x + v[6];
    }
  }
  return -1;
}

bool IsSRGB(const Bytes& profile) {
  if (profile.size() < 132 || memcmp(&profile[16], "RGB XYZ ", 8)) return false;
  /* The primaries of sRGB, adapted to D50 */
  static const struct {const char* color; const char* curve; double xyz[3];} kChannels[3] = {
    {"rXYZ", "rTRC", {0.4360747, 0.2225045, 0.0139322}},
    {"gXYZ", "gTRC", {0.3850649, 0.7168786, 0.0971045}},
    {"bXYZ", "bTRC", {0.1430804, 0.0606169, 0.7141733}},
  };
  for (const auto& channel : kChannels) {
    const ProfileTag color = FindTag(profile, channel.color), curve = FindTag(profile, channel.curve);
    if (color.size < 20 || memcmp(color.data, "XYZ ", 4)) return false;
    for (int i = 0; i < 3; i++) {
      if (fabs(ReadFixed(color.data + 8 + i * 4) - channel.xyz[i]) > 0.001) return false;
    }
    for (int i = 0; i <= 32; i++) {
      const double x = i / 32.0, linear = x <= 0.04045 ? x / 12.92 : pow((x + 0.055) / 1.055, 2.4);
      if (!(fabs(EvaluateCurve(curve, x) - linear) <= 0.002)) return false;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// Compressed data
// ---------------------------------------------------------------------------

/* Limit for the uncompressed size of one chunk, as files are not trusted. */
const size_t kMaxSize = 64 << 20;

/* Decompresses a zlib stream. Returns false if it is damaged or too large. */
bool InflateAll(const unsigned char* data, size_t size, Bytes* out) {
  struct libdeflate_decompressor* decompressor = libdeflate_alloc_decompressor();
  if (!decompressor) exit(1);
  enum libdeflate_result result = LIBDEFLATE_INSUFFICIENT_SPACE;
  for (size_t guess = size * 8 + 4096; result == LIBDEFLATE_INSUFFICIENT_SPACE; guess *= 4) {
    size_t actual = 0;
    out->resize(std::min(guess, kMaxSize));
    result = libdeflate_zlib_decompress(decompressor, data, size, out->data(), out->size(), &actual);
    if (result == LIBDEFLATE_SUCCESS) out->resize(actual);
    else if (guess >= kMaxSize) break;
  }
  libdeflate_free_decompressor(decompressor);
  return result == LIBDEFLATE_SUCCESS;
}

/* Returns a zlib stream, or nothing if it does not decompress to the same. */
Bytes Compress(const unsigned char* data, size_t size, const ECTOptions& options) {
  ZopfliOptions zopfli;
  ZopfliInitOptions(&zopfli, options.Mode, 0, 0, options.Iterations, options.Stagnations, options.Ultra);
  if (IsExhaustive(options)) zopfli.fast = 0;
  const Bytes out = MakeZlib(ZopfliDeflate(zopfli, data, size), data, size);
  Bytes check;
  if (Inflate(out.data(), out.size(), &check, size) || !std::equal(check.begin(), check.end(), data)) return {};
  return out;
}

/* Compresses the stream again that starts at this position of the data. */
void Recompress(StoredChunk* chunk, const char* type, size_t start, const ECTOptions& options) {
  Bytes text;
  if (start > chunk->size() || !InflateAll(chunk->data() + start, chunk->size() - start, &text)) return;
  const Bytes stream = Compress(text.data(), text.size(), options);
  if (stream.empty() || start + stream.size() >= chunk->size()) return;
  Bytes data(chunk->data(), chunk->data() + start);
  data.insert(data.end(), stream.begin(), stream.end());
  *chunk = StoredChunk(type, data);
}

/* Returns the position after the next zero from this one on, or size if there is none. */
size_t SkipString(const StoredChunk& chunk, size_t start) {
  while (start < chunk.size() && chunk.data()[start]) start++;
  return std::min(start + 1, chunk.size());
}

}  // namespace

void OptimizeMetadata(Metadata* metadata, const ECTOptions& options) {
  bool srgb = metadata->Find("sRGB") != 0;
  for (Metadata::List& list : metadata->lists) {
    Metadata::List kept;
    for (StoredChunk& chunk : list) {
      const unsigned char* data = chunk.data();
      /* All of these begin with a keyword of 1 to 79 bytes and a zero. */
      const size_t start = SkipString(chunk, 0);
      const bool valid = start > 1 && start <= 80 && start < chunk.size();
      if (valid && chunk.Is("iCCP") && !data[start]) {
        Bytes profile;
        if (!options.Strict && InflateAll(data + start + 1, chunk.size() - start - 1, &profile) && IsSRGB(profile)) {
          /* There must not be two. The rendering intent has the same values in both. */
          if (!srgb) kept.push_back(StoredChunk("sRGB", {(unsigned char)(profile[67] > 3 ? 0 : profile[67])}));
          srgb = true;
          continue;
        }
        Recompress(&chunk, "iCCP", start + 1, options);
      } else if (valid && chunk.Is("zTXt") && !data[start]) {
        Recompress(&chunk, "zTXt", start + 1, options);
      } else if (valid && chunk.Is("iTXt") && chunk.size() > start + 2 && data[start] == 1 && !data[start + 1]) {
        /* The language and the translated keyword come before the text. */
        Recompress(&chunk, "iTXt", SkipString(chunk, SkipString(chunk, start + 2)), options);
      } else if (valid && chunk.Is("tEXt") && chunk.size() - start > 100) {
        const Bytes stream = Compress(data + start, chunk.size() - start, options);
        if (!stream.empty() && start + 1 + stream.size() < chunk.size()) {
          Bytes compressed(data, data + start);
          compressed.push_back(0);
          compressed.insert(compressed.end(), stream.begin(), stream.end());
          chunk = StoredChunk("zTXt", compressed);
        }
      }
      kept.push_back(chunk);
    }
    list.swap(kept);
  }

  /* Decoders that support sRGB chunks ignore gAMA and cHRM. The other ones need them, which
     is what --srgb-compat is for. If the values are not those of sRGB, they stay, as
     removing them would change what the other decoders show. */
  if (!srgb || options.Strict || options.SRGBCompat) return;
  Bytes gamma, primaries;
  Append32(&gamma, 45455);
  for (unsigned value : {31270, 32900, 64000, 33000, 30000, 60000, 15000, 6000}) Append32(&primaries, value);
  const Bytes gama = StoredChunk("gAMA", gamma).bytes(), chrm = StoredChunk("cHRM", primaries).bytes();
  for (Metadata::List& list : metadata->lists) {
    list.erase(std::remove_if(list.begin(), list.end(), [&](const StoredChunk& chunk) {return chunk.bytes() == gama || chunk.bytes() == chrm;}), list.end());
  }
}

ColorFamily GetColorFamily(const Metadata& metadata, ColorType type) {
  return !metadata.Find("iCCP") ? ANY_COLORS : type == GRAY || type == GRAY_ALPHA ? ONLY_GRAY : NOT_GRAY;
}

}  // namespace png
